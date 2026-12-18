/* SPDX-License-Identifier: GPL-2.0 */
/*
 * bpf.c — the cgroup device filter: enough eBPF to enforce DeviceAllow=.
 * (GPLv2)
 *
 * WHY THIS SLICE
 * --------------
 * bpf(2) on Linux is a dozen subsystems wearing one syscall number.  GNOS
 * needs exactly one of them to stop systemd from degrading units: a service
 * with DeviceAllow= gets a BPF_PROG_TYPE_CGROUP_DEVICE program attached to
 * its cgroup, and every later open of a device node is checked against it.
 * That is the whole contract this file implements.  Everything else the
 * syscall can do returns -ENOSYS rather than a plausible lie:
 *
 *   - maps (BPF_MAP_CREATE): no.  systemd's device programs are map-free;
 *     runc's eBPF device filter uses a map, so runc stays on its legacy
 *     (devices cgroup) path.  A map implementation without a use case
 *     would be pure surface area.
 *   - helper calls (BPF_CALL): rejected at load time, so no program can
 *     reach a kernel object through a helper ID.
 *   - other program types / attach points: rejected at load time.
 *
 * WHAT THE INTERPRETER PROVES
 * ---------------------------
 * The verifier here is deliberately small, and it buys safety by
 * construction instead of by analysis:
 *
 *   - all register and stack bytes start zeroed, so an uninitialised read
 *     yields a deterministic 0 rather than kernel residue;
 *   - only two base registers can be dereferenced: the context pointer
 *     (regs[1], a 12-byte read-only struct bpf_cgroup_dev_ctx) and the
 *     512-byte frame (regs[10], downward); every access is bounds-checked
 *     at run time against those two, not against a symbolic model;
 *   - jumps must go strictly forward, so programs terminate; a 65536
 *     instruction budget backstops the arithmetic;
 *   - no maps, no helpers, no atomics, no endian ops: rejected at load.
 *
 * That is weaker than Linux's verifier (no value tracking, no pointer
 * provenance beyond the two bases) and it is enough for this program type,
 * because this program type's only inputs are three integers and its only
 * output is one integer.
 *
 * ATTACHMENT AND ENFORCEMENT
 * --------------------------
 * attach stores `prog_id + 1` in cgroup_t.bpf_dev_prog (0 = none, so a
 * zeroed static cgroup table is correct without an init pass).  The cgroup
 * pool never reuses a slot within a boot (see cgroup.h), which is what lets
 * the enforcement path walk the parent chain without taking the scheduler
 * lock: the walk reads ints that only ever change to another int.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/bpf.h>
#include <gnos/cgroup_internal.h>
#include <gnos/heap.h>
#include <gnos/debugcon.h>
#include <gnos/kstring.h>
#include <gnos/proc.h>
#include <gnos/syscall.h>
#include <gnos/syscall_impl.h>
#include <gnos/vfs.h>
#include <gnos/vmm.h>

/* ---- instruction encoding (include/uapi/linux/bpf_common.h) ------------- */
struct bpf_insn {
    uint8_t code;
    uint8_t regs; /* dst in the low nibble, src in the high nibble */
    int16_t off;
    int32_t imm;
};

#define I_DST(i) ((i)->regs & 0x0f)
#define I_SRC(i) ((i)->regs >> 4)

#define BPF_CLASS(c) ((c) & 0x07)
#define BPF_SIZE(c)  ((c) & 0x18)
#define BPF_MODE(c)  ((c) & 0xe0)
#define BPF_OP(c)    ((c) & 0xf0)
#define BPF_SRCBIT   0x08

#define CLS_LD   0x00
#define CLS_LDX  0x01
#define CLS_ST   0x02
#define CLS_STX  0x03
#define CLS_ALU  0x04
#define CLS_JMP  0x05
#define CLS_JMP32 0x06
#define CLS_ALU64 0x07

#define SZ_W  0x00
#define SZ_H  0x08
#define SZ_B  0x10
#define SZ_DW 0x18

#define MODE_IMM 0x00
#define MODE_ABS 0x20
#define MODE_IND 0x40
#define MODE_MEM 0x60
#define MODE_MSH 0xa0
#define MODE_XADD 0xc0

#define OP_ADD  0x00
#define OP_SUB  0x10
#define OP_MUL  0x20
#define OP_DIV  0x30
#define OP_OR   0x40
#define OP_AND  0x50
#define OP_LSH  0x60
#define OP_RSH  0x70
#define OP_NEG  0x80
#define OP_MOD  0x90
#define OP_XOR  0xa0
#define OP_MOV  0xb0
#define OP_ARSH 0xc0
#define OP_END  0xd0

#define JMP_JA   0x00
#define JMP_JEQ  0x10
#define JMP_JGT  0x20
#define JMP_JGE  0x30
#define JMP_JSET 0x40
#define JMP_JNE  0x50
#define JMP_JSGT 0x60
#define JMP_JSGE 0x70
#define JMP_CALL 0x80
#define JMP_EXIT 0x90
#define JMP_JLT  0xa0
#define JMP_JLE  0xb0
#define JMP_JSLT 0xc0
#define JMP_JSLE 0xd0
/* BPF_JLT/JLE/JSLT/JSLE and the signed forms above need the newer encoding
 * bits; the constants Linux ships are 0xa0..0xd0 as written, which is what
 * the compiler emits for `if (a < b)`. */

#define BPF_REG_CTX 1
#define BPF_REG_FP  10
#define BPF_NREGS   11

#define CTX_SIZE   12 /* struct bpf_cgroup_dev_ctx: access_type, major, minor */
#define STACK_SIZE 512
#define EXEC_BUDGET 65536u

#define PROG_MAX     32
#define PROG_MAX_INS 4096

typedef struct {
    int             live;
    int             id;
    int             refs;   /* open fds + attachments */
    int             cg;     /* attached cgroup slot, -1 = unattached */
    uint32_t        cnt;
    struct bpf_insn *insns;
} bpf_prog_t;

static bpf_prog_t g_progs[PROG_MAX];
static int        g_next_id   = 1;
static int        g_nattached; /* fast path: nothing attached, nothing to do */
static int        g_prog_count;

/* ---- load-time checks --------------------------------------------------- */

static int32_t prog_verify(const struct bpf_insn *ins, uint32_t cnt)
{
    if (!cnt || cnt > PROG_MAX_INS)
        return -E_2BIG;
    if ((ins[cnt - 1].code & 0xff) != (CLS_JMP | JMP_EXIT))
        return -E_INVAL; /* a program must end in EXIT */

    for (uint32_t pc = 0; pc < cnt; pc++) {
        const struct bpf_insn *i = &ins[pc];
        uint8_t                cls = BPF_CLASS(i->code);

        if (I_DST(i) >= BPF_NREGS || I_SRC(i) >= BPF_NREGS)
            return -E_INVAL;

        switch (cls) {
        case CLS_ALU:
        case CLS_ALU64:
            if (BPF_OP(i->code) == OP_END)
                return -E_NOSYS; /* byteswap: not needed by a device filter */
            break;

        case CLS_JMP:
        case CLS_JMP32: {
            uint8_t op = BPF_OP(i->code);
            if (op == JMP_EXIT)
                break;
            if (op == JMP_CALL)
                return -E_NOSYS; /* no helpers, by design */
            /* Forward-only: no loops, therefore termination, therefore no
             * need for a real control-flow analysis. */
            if (i->off <= 0)
                return -E_INVAL;
            if ((uint32_t)(pc + 1 + (int32_t)i->off) >= cnt)
                return -E_INVAL;
            break;
        }

        case CLS_LD:
            if (i->code == (CLS_LD | SZ_DW | MODE_IMM)) {
                /* 64-bit immediate: two slots.  src_reg != 0 is the map-fd
                 * pseudo, which we do not implement. */
                if (I_SRC(i) != 0)
                    return -E_NOSYS;
                if (pc + 1 >= cnt || ins[pc + 1].code != 0)
                    return -E_INVAL;
                pc++;
                break;
            }
            if (BPF_MODE(i->code) == MODE_ABS || BPF_MODE(i->code) == MODE_IND)
                return -E_NOSYS; /* classic packet access */
            return -E_INVAL;

        case CLS_LDX:
            if (BPF_MODE(i->code) != MODE_MEM)
                return -E_INVAL;
            break;

        case CLS_ST:
        case CLS_STX:
            if (BPF_MODE(i->code) == MODE_XADD)
                return -E_NOSYS;
            if (BPF_MODE(i->code) != MODE_MEM)
                return -E_INVAL;
            break;

        default:
            return -E_INVAL;
        }
    }
    return 0;
}

/* ---- the interpreter ---------------------------------------------------- */

typedef struct {
    uint32_t access_type;
    uint32_t major;
    uint32_t minor;
} dev_ctx_t;

/* Resolve a load/store address: only the context (read-only, 12 bytes) and
 * the 512-byte frame are addressable.  Returns NULL when the access is out
 * of bounds, which the caller turns into a deny. */
static uint8_t *mem_of(uint64_t base, int32_t off, uint32_t size, dev_ctx_t *ctx,
                       uint8_t *stack, int write)
{
    if (base == (uint64_t)(uintptr_t)ctx) {
        if (write)
            return NULL; /* the context is input only */
        if (off < 0 || (uint32_t)off + size > CTX_SIZE)
            return NULL;
        return (uint8_t *)ctx + off;
    }
    if (base == (uint64_t)(uintptr_t)(stack + STACK_SIZE)) {
        if (off >= 0 || off < -STACK_SIZE || off + (int32_t)size > 0)
            return NULL;
        return stack + STACK_SIZE + off;
    }
    return NULL;
}

/* BPF_SIZE encodes the width, not a shift: W=0x00 is 4 bytes, H=0x08 is 2,
 * B=0x10 is 1 and DW=0x18 is 8. */
static uint32_t width_bytes(uint8_t sz)
{
    switch (sz) {
    case SZ_B: return 1;
    case SZ_H: return 2;
    case SZ_W: return 4;
    default: return 8;
    }
}

static uint64_t load_sized(const uint8_t *p, uint8_t size)
{
    switch (size) {
    case SZ_B: {
        uint8_t v;
        memcpy(&v, p, 1);
        return v;
    }
    case SZ_H: {
        uint16_t v;
        memcpy(&v, p, 2);
        return v;
    }
    case SZ_W: {
        uint32_t v;
        memcpy(&v, p, 4);
        return v;
    }
    default: {
        uint64_t v;
        memcpy(&v, p, 8);
        return v;
    }
    }
}

static void store_sized(uint8_t *p, uint8_t size, uint64_t v)
{
    switch (size) {
    case SZ_B: {
        uint8_t b = (uint8_t)v;
        memcpy(p, &b, 1);
        break;
    }
    case SZ_H: {
        uint16_t h = (uint16_t)v;
        memcpy(p, &h, 2);
        break;
    }
    case SZ_W: {
        uint32_t w = (uint32_t)v;
        memcpy(p, &w, 4);
        break;
    }
    default:
        memcpy(p, &v, 8);
        break;
    }
}

/* 1 = allow, 0 = deny, negative = the program is malformed at run time. */
static int prog_run(const bpf_prog_t *p, uint32_t access_type, uint32_t major, uint32_t minor)
{
    dev_ctx_t ctx = {access_type, major, minor};
    uint64_t  regs[BPF_NREGS];
    uint8_t   stack[STACK_SIZE];
    uint32_t  pc     = 0;
    uint32_t  budget = EXEC_BUDGET;

    memset(regs, 0, sizeof regs);
    memset(stack, 0, sizeof stack);
    regs[BPF_REG_CTX] = (uint64_t)(uintptr_t)&ctx;
    regs[BPF_REG_FP]  = (uint64_t)(uintptr_t)(stack + STACK_SIZE);

    while (pc < p->cnt) {
        const struct bpf_insn *i   = &p->insns[pc];
        uint8_t                cls = BPF_CLASS(i->code);

        if (!budget--)
            return -E_INVAL;

        switch (cls) {
        case CLS_ALU:
        case CLS_ALU64: {
            int      wide = (cls == CLS_ALU64);
            uint64_t dst  = regs[I_DST(i)];
            uint64_t src  = (i->code & BPF_SRCBIT) ? regs[I_SRC(i)]
                                                   : (uint64_t)(int64_t)i->imm;
            uint64_t r;
            uint32_t shift = wide ? 63 : 31;

            if (!wide) { /* 32-bit ALU zero-extends its result */
                dst = (uint32_t)dst;
                src = (uint32_t)src;
            }

            switch (BPF_OP(i->code)) {
            case OP_ADD: r = dst + src; break;
            case OP_SUB: r = dst - src; break;
            case OP_MUL: r = dst * src; break;
            case OP_DIV:
                if (!src)
                    return 0; /* division by zero: refuse rather than trap */
                r = wide ? dst / src : (uint32_t)dst / (uint32_t)src;
                break;
            case OP_MOD:
                if (!src)
                    return 0;
                r = wide ? dst % src : (uint32_t)dst % (uint32_t)src;
                break;
            case OP_OR: r = dst | src; break;
            case OP_AND: r = dst & src; break;
            case OP_XOR: r = dst ^ src; break;
            case OP_LSH: r = dst << (src & shift); break;
            case OP_RSH: r = dst >> (src & shift); break;
            case OP_ARSH:
                r = wide ? (uint64_t)((int64_t)dst >> (src & shift))
                         : (uint64_t)(uint32_t)((int32_t)dst >> (src & shift));
                break;
            case OP_NEG: r = wide ? (uint64_t)(-(int64_t)dst) : (uint64_t)(uint32_t)(-(int32_t)dst); break;
            case OP_MOV: r = src; break;
            default: return -E_INVAL;
            }

            regs[I_DST(i)] = wide ? r : (uint32_t)r;
            break;
        }

        case CLS_LDX: {
            uint8_t *m = mem_of(regs[I_SRC(i)], i->off, width_bytes(BPF_SIZE(i->code)), &ctx,
                                stack, 0);
            if (!m)
                return 0;
            regs[I_DST(i)] = load_sized(m, BPF_SIZE(i->code));
            break;
        }

        case CLS_ST:
        case CLS_STX: {
            uint8_t  size = BPF_SIZE(i->code);
            uint32_t n    = width_bytes(size);
            uint8_t *m    = mem_of(regs[I_DST(i)], i->off, n, &ctx, stack, 1);
            uint64_t v    = (cls == CLS_STX) ? regs[I_SRC(i)] : (uint64_t)(int64_t)i->imm;
            if (!m)
                return 0;
            store_sized(m, size, v);
            break;
        }

        case CLS_LD:
            if (i->code == (CLS_LD | SZ_DW | MODE_IMM) && pc + 1 < p->cnt) {
                uint64_t lo = (uint32_t)i->imm;
                uint64_t hi = (uint32_t)p->insns[pc + 1].imm;
                regs[I_DST(i)] = lo | (hi << 32);
                pc += 2;
                continue;
            }
            return -E_INVAL;

        case CLS_JMP:
        case CLS_JMP32: {
            uint8_t  op   = BPF_OP(i->code);
            int      wide = (cls == CLS_JMP);
            uint64_t a    = regs[I_DST(i)];
            uint64_t b    = (i->code & BPF_SRCBIT) ? regs[I_SRC(i)]
                                                   : (uint64_t)(int64_t)i->imm;
            int      take = 0;

            if (op == JMP_EXIT)
                return regs[0] != 0 ? 1 : 0;
            if (op == JMP_JA) {
                pc += 1 + (int32_t)i->off;
                continue;
            }
            if (!wide) {
                a = (uint32_t)a;
                b = (uint32_t)b;
            }

            switch (op) {
            case JMP_JEQ: take = (a == b); break;
            case JMP_JNE: take = (a != b); break;
            case JMP_JGT: take = (a > b); break;
            case JMP_JGE: take = (a >= b); break;
            case JMP_JLT: take = (a < b); break;
            case JMP_JLE: take = (a <= b); break;
            case JMP_JSET: take = ((a & b) != 0); break;
            case JMP_JSGT: take = ((int64_t)a > (int64_t)b); break;
            case JMP_JSGE: take = ((int64_t)a >= (int64_t)b); break;
            case JMP_JSLT: take = ((int64_t)a < (int64_t)b); break;
            case JMP_JSLE: take = ((int64_t)a <= (int64_t)b); break;
            default: return -E_INVAL;
            }
            if (take)
                pc += 1 + (int32_t)i->off;
            else
                pc += 1;
            continue;
        }

        default:
            return -E_INVAL;
        }
        pc++;
    }
    return -E_INVAL; /* fell off the end: the verifier should have stopped it */
}

/* ---- program objects and their descriptors ------------------------------ */

static void prog_put(bpf_prog_t *p)
{
    if (!p || !p->live)
        return;
    if (--p->refs > 0)
        return;
    kfree(p->insns);
    p->insns = NULL;
    p->live  = 0;
    p->cnt   = 0;
    p->cg    = -1;
    g_prog_count--;
}

static void bpf_prog_release(vfs_node_t *n)
{
    prog_put((bpf_prog_t *)n->priv);
    n->priv = NULL;
}

static const vfs_ops_t g_bpf_prog_ops = {.release = bpf_prog_release};

static bpf_prog_t *prog_by_id(int id)
{
    for (int i = 0; i < PROG_MAX; i++)
        if (g_progs[i].live && g_progs[i].id == id)
            return &g_progs[i];
    return NULL;
}

/* ---- cgroup attach plumbing -------------------------------------------- */

/* "/sys/fs/cgroup/foo/bar" -> cgroup slot.  Walks the live hierarchy by
 * name; the pool never reuses a slot, so the answer stays valid. */
static int cg_slot_from_path(const char *path)
{
    static const char kPrefix[] = "/sys/fs/cgroup";
    if (!path || strncmp(path, kPrefix, sizeof kPrefix - 1) != 0)
        return -E_NOENT;

    const char *rel = path + (sizeof kPrefix - 1);
    int         cg  = CG_ROOT;

    while (*rel == '/') {
        rel++;
        char comp[CG_NAME_MAX + 1];
        int  n = 0;
        while (*rel && *rel != '/' && n < CG_NAME_MAX)
            comp[n++] = *rel++;
        comp[n] = 0;
        if (!n)
            break;

        int found = -1;
        for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling) {
            if (!g_cgs[c].live)
                continue;
            if (!strcmp(g_cgs[c].name, comp)) {
                found = c;
                break;
            }
        }
        if (found < 0)
            return -E_NOENT;
        cg = found;
    }
    return cg;
}

/* prog fd -> object.  The descriptor is validated by its ops pointer, not by
 * trusting the fd number. */
static bpf_prog_t *prog_from_fd(int fd)
{
    int h = fd_handle(fd);
    if (h < 0)
        return NULL;
    const vfs_node_t *n = vfs_file_node(h);
    if (!n || n->kind != VFS_ANON || n->ops != &g_bpf_prog_ops)
        return NULL;
    return (bpf_prog_t *)n->priv;
}

static void bpf_cg_detach(int cg)
{
    int v = g_cgs[cg].bpf_dev_prog;
    if (v <= 0)
        return;
    bpf_prog_t *p = prog_by_id(v - 1);
    g_cgs[cg].bpf_dev_prog = 0;
    g_nattached--;
    if (p) {
        p->cg = -1;
        prog_put(p); /* drop the attachment's reference */
    }
}

static int bpf_cg_attach(int cg, bpf_prog_t *p)
{
    bpf_cg_detach(cg); /* Linux replaces an existing program on re-attach */
    p->refs++;
    p->cg                  = cg;
    g_cgs[cg].bpf_dev_prog = p->id + 1;
    g_nattached++;
    return 0;
}

/* ---- the gate ----------------------------------------------------------- */

/* The walk itself, split out so the boot self-test can exercise it without
 * a task (and so the enforcement path stays one branch deep when nothing is
 * attached). */
static int guard_cg(int cg0, const vfs_node_t *node, int open_flags)
{
    if (!g_nattached || !node || !node->rdev)
        return 0;

    uint32_t kind = (node->kind == VFS_BLOCKDEV) ? BPF_DEVCG_DEV_BLOCK : BPF_DEVCG_DEV_CHAR;
    uint32_t acc  = BPF_DEVCG_ACC_READ;
    if ((open_flags & O_ACCMODE) != O_RDONLY)
        acc |= BPF_DEVCG_ACC_WRITE;

    /* Linux's new_encode_dev(): major in bits 8..19, minor split across
     * bits 0..7 and 20..31. */
    uint32_t rdev  = node->rdev;
    uint32_t major = (rdev >> 8) & 0xfff;
    uint32_t minor = (rdev & 0xff) | ((rdev >> 12) & 0xfff00);

    for (int cg = cg0; cg >= 0; cg = g_cgs[cg].parent) {
        int v = g_cgs[cg].bpf_dev_prog;
        if (v <= 0)
            continue;
        bpf_prog_t *pr = prog_by_id(v - 1);
        if (!pr)
            continue;
        int allow = prog_run(pr, (acc << 16) | kind, major, minor);
        if (allow != 1)
            return -E_PERM;
    }
    return 0;
}

int bpf_device_guard(const vfs_node_t *node, const char *path, int open_flags)
{
    (void)path;
    if (!g_nattached)
        return 0;
    proc_t *p = proc_current();
    if (!p || p->cg < 0)
        return 0; /* the kernel and unattached tasks are not filtered */
    return guard_cg(p->cg, node, open_flags);
}

/* ---- boot self-test ---------------------------------------------------- */

/* Deny character device 1:3 (/dev/null on Linux numbering), allow the rest:
 * the smallest program that still has both a deny path and an allow path. */
static const struct bpf_insn kDevTest[] = {
    {0x61, 0x12, 4, 0}, /* r2 = *(u32 *)(r1 + 4)   ; ctx->major */
    {0x55, 0x02, 4, 1}, /* if r2 != 1 goto allow */
    {0x61, 0x12, 8, 0}, /* r2 = *(u32 *)(r1 + 8)   ; ctx->minor */
    {0x55, 0x02, 2, 3}, /* if r2 != 3 goto allow */
    {0xb7, 0x00, 0, 0}, /* r0 = 0 (deny) */
    {0x95, 0x00, 0, 0}, /* exit */
    {0xb7, 0x00, 0, 1}, /* allow: r0 = 1 */
    {0x95, 0x00, 0, 0}, /* exit */
};

static uint32_t dev_encode(uint32_t major, uint32_t minor)
{
    return (minor & 0xff) | (major << 8) | ((minor & ~0xffu) << 12);
}

int bpf_selftest(void)
{
    int ok = 1;

    if (prog_verify(kDevTest, 8) != 0)
        ok = 0;

    /* The attach path looks a program up by id in the table, so the test
     * program has to occupy a real slot -- with refs=2 so the slot outlives
     * the detach and the test's own static instruction array is never handed
     * to kfree(). */
    bpf_prog_t *t = NULL;
    for (int i = 0; i < PROG_MAX; i++)
        if (!g_progs[i].live) {
            t = &g_progs[i];
            break;
        }
    if (!t) {
        ok = 0;
    } else {
        memset(t, 0, sizeof *t);
        t->live  = 1;
        t->id    = 0x7fff;
        t->refs  = 2;
        t->cg    = -1;
        t->cnt   = 8;
        t->insns = (struct bpf_insn *)kDevTest;
        g_prog_count++;

        /* Interpreter: the three decisions the program makes. */
        if (prog_run(t, (BPF_DEVCG_ACC_READ << 16) | BPF_DEVCG_DEV_CHAR, 1, 3) != 0)
            ok = 0;
        if (prog_run(t, (BPF_DEVCG_ACC_READ << 16) | BPF_DEVCG_DEV_CHAR, 1, 5) != 1)
            ok = 0;
        if (prog_run(t, (BPF_DEVCG_ACC_READ << 16) | BPF_DEVCG_DEV_CHAR, 4, 3) != 1)
            ok = 0;

        /* Attach, enforce, detach: the path the device-open gate takes. */
        vfs_node_t dev;
        memset(&dev, 0, sizeof dev);
        dev.kind = VFS_CHARDEV;
        dev.rdev = dev_encode(1, 3);
        bpf_cg_attach(CG_ROOT, t);
        if (guard_cg(CG_ROOT, &dev, O_RDONLY) != -E_PERM)
            ok = 0;
        dev.rdev = dev_encode(1, 5);
        if (guard_cg(CG_ROOT, &dev, O_RDONLY) != 0)
            ok = 0;
        bpf_cg_detach(CG_ROOT);
        if (g_cgs[CG_ROOT].bpf_dev_prog != 0 || g_nattached != 0)
            ok = 0;

        t->live  = 0;
        t->insns = NULL;
        t->cnt   = 0;
        t->refs  = 0;
        g_prog_count--;
    }

    dbg_puts("BPF: cgroup device filter self-test ");
    dbg_puts(ok ? "PASS (interp/attach/enforce/detach)\r\n" : "FAIL\r\n");
    return ok ? 0 : -E_INVAL;
}

/* ---- bpf(2) ------------------------------------------------------------ */

static uint32_t u32_at(const uint8_t *a, uint32_t size, uint32_t off)
{
    if (off + 4 > size)
        return 0;
    uint32_t v;
    memcpy(&v, a + off, 4);
    return v;
}

static uint64_t u64_at(const uint8_t *a, uint32_t size, uint32_t off)
{
    if (off + 8 > size)
        return 0;
    uint64_t v;
    memcpy(&v, a + off, 8);
    return v;
}

int bpf_init(void)
{
    for (int i = 0; i < PROG_MAX; i++)
        g_progs[i].cg = -1;
    return 0;
}

int64_t __x64_sys_bpf(regs_t *r)
{
    uint32_t cmd  = (uint32_t)r->rdi;
    uint64_t ua   = r->rsi;
    uint32_t size = (uint32_t)r->rdx;

    if (!ua || size < 4)
        return -E_INVAL;
    if (!user_ptr_ok(ua, size))
        return -E_FAULT;

    const uint8_t *a = (const uint8_t *)(uintptr_t)ua;

    switch (cmd) {
    case 5: { /* BPF_PROG_LOAD */
        uint32_t type = u32_at(a, size, 0);
        uint32_t cnt  = u32_at(a, size, 4);
        uint64_t ins  = u64_at(a, size, 8);

        if (type != BPF_PROG_TYPE_CGROUP_DEVICE)
            return -E_NOSYS; /* only the device filter is implemented */
        if (!cnt || cnt > PROG_MAX_INS)
            return -E_2BIG;
        if (!ins || !user_ptr_ok(ins, (uint64_t)cnt * sizeof(struct bpf_insn)))
            return -E_FAULT;

        struct bpf_insn *copy = kmalloc(cnt * sizeof(struct bpf_insn));
        if (!copy)
            return -E_NOMEM;
        memcpy(copy, (const void *)(uintptr_t)ins, cnt * sizeof(struct bpf_insn));

        int32_t v = prog_verify(copy, cnt);
        if (v < 0) {
            kfree(copy);
            return v;
        }

        int slot = -1;
        for (int i = 0; i < PROG_MAX; i++)
            if (!g_progs[i].live) {
                slot = i;
                break;
            }
        if (slot < 0) {
            kfree(copy);
            return -E_NFILE;
        }

        bpf_prog_t *p = &g_progs[slot];
        memset(p, 0, sizeof *p);
        p->live  = 1;
        p->id    = g_next_id++;
        p->cnt   = cnt;
        p->insns = copy;
        p->cg    = -1;
        p->refs  = 1;
        g_prog_count++;

        int h = vfs_anon_open(VFS_ANON, &g_bpf_prog_ops, p, O_RDWR);
        if (h < 0) {
            prog_put(p);
            return h;
        }
        proc_t *me = proc_current();
        int     fd = me ? fd_alloc(me, h) : -E_MFILE;
        if (fd < 0)
            prog_put(p);
        return fd;
    }

    case 8:    /* BPF_PROG_ATTACH */
    case 9: {  /* BPF_PROG_DETACH */
        int      tfd   = (int)u32_at(a, size, 0);
        int      pfd   = (int)u32_at(a, size, 4);
        uint32_t where = u32_at(a, size, 8);

        if (where != BPF_CGROUP_DEVICE)
            return -E_NOSYS;

        int h = fd_handle(tfd);
        if (h < 0)
            return -E_BADF;
        const char *path = vfs_file_path(h);
        int         cg   = cg_slot_from_path(path);
        if (cg < 0)
            return cg; /* target must be a cgroup directory */

        if (cmd == 9) {
            bpf_cg_detach(cg);
            return 0;
        }
        bpf_prog_t *p = prog_from_fd(pfd);
        if (!p)
            return -E_BADF;
        return bpf_cg_attach(cg, p);
    }

    case 16: { /* BPF_PROG_QUERY */
        int      tfd   = (int)u32_at(a, size, 0);
        uint32_t where = u32_at(a, size, 4);
        uint64_t ids   = u64_at(a, size, 16);
        uint32_t cap   = u32_at(a, size, 24);

        if (where != BPF_CGROUP_DEVICE)
            return -E_NOSYS;

        int h = fd_handle(tfd);
        if (h < 0)
            return -E_BADF;
        int cg = cg_slot_from_path(vfs_file_path(h));
        if (cg < 0)
            return cg;
        if (!cap || !ids)
            return -E_INVAL;

        int v = g_cgs[cg].bpf_dev_prog;
        if (v <= 0)
            return 0;
        if (!user_ptr_ok(ids, 4))
            return -E_FAULT;
        uint32_t id = (uint32_t)(v - 1);
        memcpy((void *)(uintptr_t)ids, &id, 4);
        return 1;
    }

    case 15: { /* BPF_OBJ_GET_INFO_BY_FD */
        int      fd    = (int)u32_at(a, size, 0);
        uint32_t ilen  = u32_at(a, size, 4);
        uint64_t uinfo = u64_at(a, size, 8);

        bpf_prog_t *p = prog_from_fd(fd);
        if (!p)
            return -E_BADF;
        if (!uinfo || ilen < 4 || !user_ptr_ok(uinfo, ilen))
            return -E_FAULT;
        /* bpf_prog_info starts with type, id, then tag[]; only the first
         * two fields are meaningful here. */
        memset((void *)(uintptr_t)uinfo, 0, ilen);
        uint32_t type = BPF_PROG_TYPE_CGROUP_DEVICE;
        uint32_t id   = (uint32_t)p->id;
        memcpy((void *)(uintptr_t)uinfo, &type, 4);
        if (ilen >= 8)
            memcpy((void *)(uintptr_t)(uinfo + 4), &id, 4);
        return 0;
    }

    case 0:
        /* BPF_MAP_CREATE: no maps.  The device filter this kernel
         * implements is map-free (systemd's is too); a map without a
         * consumer would be untested surface. */
        return -E_NOSYS;

    default:
        return -E_NOSYS;
    }
}
