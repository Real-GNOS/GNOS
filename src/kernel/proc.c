/* SPDX-License-Identifier: GPL-2.0 */
/*
 * proc.c — processes, fork/exec/wait and signals. (GPLv2)
 *
 * The whole thing is deliberately small: a fixed process table and a fixed
 * kernel stack per slot.  Scheduling lives in kernel/scheduler/: sched_rr.c
 * holds the generic core (run queues, locks, context switch, block/wake) and
 * sched_eevdf.c holds the EEVDF policy.  Cross-file declarations are in
 * <gnos/proc.h>.
 *
 * Kernel stacks live in the kernel's BSS.  That matters more than it looks:
 * the BSS is in the upper half, which every address space shares, so a task
 * can be interrupted, switched away from and resumed no matter whose page
 * tables happen to be loaded.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/proc.h>
#include <gnos/capabilities.h>
#include <gnos/namespace.h>
#include <gnos/cgroup.h>
#include <gnos/sysvipc.h>
#include <gnos/syscall.h> /* posix_timers_sweep */
#include <gnos/seccomp.h>
#include <gnos/signal.h>
#include <gnos/ptrace.h>
#include <gnos/vmm.h>
#include <gnos/pmm.h>
#include <gnos/vfs.h>
#include <gnos/loader.h>
#include <gnos/gdt.h>
#include <gnos/timer.h>
#include <gnos/panic.h>
#include <gnos/heap.h>
#include <gnos/kstring.h>
#include <gnos/debugcon.h>
#include <gnos/printk.h>
#include <gnos/smp.h>

/* switch.asm */
extern void switch_context(uint64_t *save_rsp, uint64_t load_rsp);
extern void ret_to_user_fresh(void);
extern void ret_to_user(void);
extern void kthread_trampoline(void);

/*
 * Argument-vector limits.  These are the real ceiling on what a shell can
 * pass to a program, and BusyBox routinely receives more than sixteen words
 * (a glob expanding to a directory's worth of names is the usual way).
 *
 * The arena has to hold argv *and* envp now, and an interactive bash exports
 * a few kilobytes of environment before it has run a single command, so 4 KiB
 * no longer covers a plain `ls`.  16 KiB does -- but it can no longer live on
 * the 16 KiB kernel stack, so the arena and the two pointer vectors moved to
 * BSS below.  Sharing one static arena between callers is safe because the
 * kernel is never preempted: timer.c only calls sched_tick() when the trap
 * came from ring 3, so an execve runs to completion once it starts.
 */
#define MAX_ARGS  128

/* 用户栈的 per-exec 随机化窗口，页对齐。用户态镜像基址是固定的
 * (DYN_PROG_BASE / LDSO_BASE)，栈是第一个按进程随机的区域；8 MiB 的内核
 * 栈顶下方是到 mmap 区之间的空洞，滑这么多不可能撞到别的东西。 */
#define STACK_ASLR_SPAN (8ULL * 1024 * 1024)
#define MAX_ENVS  128
#define ARG_BYTES 16384
/* Whole-image exec buffer.  The statically-linked GTK3 desktop binaries
 * (xfce4-panel, thunar, ...) are 18-20 MB each; 16 MB made every one of
 * them fail to exec with a confusing "not found" from the shell. */
#define IMAGE_MAX (64 * 1024 * 1024)

/* How many `#!` lines deep execve will chase an interpreter before giving up
 * with ELOOP.  Linux uses 4; a script whose interpreter is a script whose
 * interpreter is a script is already pathological. */
#define EXEC_INTERP_MAX 4

static proc_t  g_procs[MAX_PROCS];
static uint8_t g_kstacks[MAX_PROCS][KSTACK_SIZE] __attribute__((aligned(16)));

/* Slot-claim bitmap.  During the whole fork path a slot reads PROC_UNUSED
 * (invisible by design), so the state cannot tell two cores apart: on SMP
 * both could claim the same 16 KiB kernel stack and overwrite each other's
 * saved frames -- the ppoll frame corruption behind the Xorg/openrc hangs.
 * The busy bit is the slot's true ownership flag.  MAX_PROCS is 256, so a
 * single 64-bit word cannot hold it; index by slot/64. */
#define SLOT_BUSY_WORDS ((MAX_PROCS + 63) / 64)
static volatile uint64_t g_slot_busy[SLOT_BUSY_WORDS];

static inline uint64_t slot_bit(int idx)
{
    return 1ull << (idx & 63);
}
static inline int slot_word(int idx)
{
    return idx >> 6;
}

/* ---- shared descriptor tables (CLONE_FILES) ----------------------------
 * A thread group shares one files_struct: open/close/dup in one thread is
 * immediately visible to the others, and its fd table must not be snapshotted
 * at clone time.  fork() copies the table, keeping the per-open-file handles
 * shared via the VFS reference count. */
static files_struct_t *files_alloc(void)
{
    files_struct_t *f = kmalloc(sizeof(*f));
    if (!f)
        return NULL;
    f->refs       = 1;
    f->fd_cloexec = 0;
    for (int i = 0; i < PROC_MAX_FD; i++)
        f->fds[i] = -1;
    return f;
}

static void files_get(files_struct_t *f)
{
    if (f)
        __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
}

static void files_put(files_struct_t *f)
{
    if (!f)
        return;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) > 0)
        return;
    for (int i = 0; i < PROC_MAX_FD; i++) {
        if (f->fds[i] >= 0) {
            vfs_file_unref(f->fds[i]);
            f->fds[i] = -1;
        }
    }
    kfree(f);
}

/* Copy src's descriptors into a freshly allocated dst table. */
static void files_copy(files_struct_t *dst, const files_struct_t *src)
{
    dst->fd_cloexec = src->fd_cloexec;
    for (int i = 0; i < PROC_MAX_FD; i++) {
        dst->fds[i] = src->fds[i];
        if (dst->fds[i] >= 0)
            vfs_file_ref(dst->fds[i]);
    }
}

/* close_range(CLOSE_RANGE_UNSHARE): give p its own descriptor table before
 * closing or marking descriptors close-on-exec, so siblings still sharing a
 * CLONE_FILES table are unaffected. */
int proc_files_unshare(proc_t *p)
{
    if (!p || !p->files)
        return -1;
    if (p->files->refs <= 1)
        return 0;
    files_struct_t *f = files_alloc();
    if (!f)
        return -1;
    files_copy(f, p->files);
    files_put(p->files);
    p->files = f;
    return 0;
}

/* Hand a kernel-stack slot back to proc_alloc.  Clears the busy bit with
 * release ordering so anyone who sees the bit clear also sees the slot's
 * state store. */
static void slot_release(proc_t *p)
{
    /* Defensive: a live task must never hand its 16 KiB stack to the next
     * fork -- that is the ppoll-frame corruption behind the Xorg crash
     * (two pids logged with the same slot/ks).  Refuse and say so: the
     * slot stays owned and the caller's bug is visible on the debug
     * console instead of corrupting silently. */
    if (p->state == PROC_READY || p->state == PROC_RUNNING || p->state == PROC_BLOCKED) {
        dbg_puts("SLOT_RELEASE REFUSED pid=");
        dbg_puts_dec((uint32_t)p->pid);
        dbg_puts(" state=");
        dbg_puts_dec((uint32_t)p->state);
        dbg_puts(" on_cpu=");
        dbg_puts_dec((uint32_t)(p->on_cpu + 1));
        dbg_puts("\r\n");
        return;
    }
    if (p->files) {
        files_put(p->files);
        p->files = NULL;
    }
    int idx = (int)(p - g_procs);
    __atomic_fetch_and(&g_slot_busy[slot_word(idx)], ~slot_bit(idx), __ATOMIC_RELEASE);
    p->state = PROC_UNUSED;
}

/* execve's string arena and pointer vectors.  See the comment above for why
 * these are static rather than automatic. */
static char     g_argbuf[ARG_BYTES];
static uint32_t g_argused;
static char    *g_args[MAX_ARGS + 1];
static char    *g_envs[MAX_ENVS + 1];

/* The current process, one per core: schedule() parks the outgoing task's
 * context in its own saved_rsp and stores the incoming one here. */
#define g_current (cpu_self()->current)

static int g_next_pid = 1;


/* ---- kthreadd work queue -----------------------------------------------
 * kthread_create() appends work items here; kthreadd (PID 2) drains the
 * queue and creates the actual kernel threads.  Protected by the same
 * g_proc_lock used for the run queue -- the critical section is tiny. */
static kthread_work_t *g_kthread_work_head;
static kthread_work_t *g_kthread_work_tail;

/* Effective scheduling weight: the cgroup weight, or the PI-boosted floor
 * when futex waiters demand more (see the FUTEX_LOCK_PI path). */
uint32_t proc_eff_weight(proc_t *p)
{
    return p->pi_boost > p->sched_weight ? p->pi_boost : p->sched_weight;
}

/* ---- CPU affinity (sched_setaffinity/getaffinity) -----------------------
 * Kept beside the process table rather than inside proc_t: growing the
 * struct again would threaten the 16-byte alignment its embedded FPU save
 * area depends on.  A zero mask means "every core". */
static uint32_t g_cpu_allowed[MAX_PROCS]; /* 0 = unrestricted */

uint32_t proc_cpu_mask_all(void)
{
    uint32_t m = 0;
    for (int i = 0; i < NR_RQ; i++)
        m |= 1u << i;
    return m;
}

uint32_t proc_cpu_mask_of(proc_t *p)
{
    int idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS || !g_cpu_allowed[idx])
        return proc_cpu_mask_all();
    return g_cpu_allowed[idx];
}

void proc_set_cpu_mask(proc_t *p, uint32_t mask)
{
    int idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS)
        return;
    g_cpu_allowed[idx] = mask & proc_cpu_mask_all();
}

/* ---- rseq (386) registration state --------------------------------------
 * Kept beside the process table for the same alignment reason as the
 * affinity mask.  Registration writes the per-task cpu words once; the
 * preemption-abort delivery is not implemented (userspace falls back). */
static struct {
    uint64_t ptr, len, sig;
} g_rseq_tab[MAX_PROCS];

int proc_rseq_register(uint64_t urseq, uint64_t sig)
{
    proc_t *p   = proc_current();
    int     idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS)
        return -E_INVAL;
    if (g_rseq_tab[idx].ptr)
        return -E_BUSY;

    uint32_t cpu_words[2] = {(uint32_t)proc_pick_cpu(p), (uint32_t)proc_pick_cpu(p)};
    if (!user_ptr_ok(urseq, 8))
        return -E_FAULT;
    memcpy((void *)(uintptr_t)urseq, cpu_words, 8);

    g_rseq_tab[idx].ptr = urseq;
    g_rseq_tab[idx].len = 32;
    g_rseq_tab[idx].sig = sig;
    return 0;
}

int proc_rseq_unregister(uint64_t urseq, uint64_t sig)
{
    proc_t *p   = proc_current();
    int     idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS)
        return -E_INVAL;
    if (g_rseq_tab[idx].ptr != urseq || g_rseq_tab[idx].sig != sig)
        return -E_INVAL;
    g_rseq_tab[idx].ptr = 0;
    g_rseq_tab[idx].len = 0;
    g_rseq_tab[idx].sig = 0;
    return 0;
}

/* The lowest allowed core -- enqueue_fresh uses it to keep an affinity-
 * restricted task on a core it may actually run on. */
int proc_pick_cpu(proc_t *p)
{
    uint32_t m = proc_cpu_mask_of(p);
    for (int i = 0; i < NR_RQ; i++)
        if (m & (1u << i))
            return i;
    return 0;
}

/* Scratch buffer for reading executables.  One at a time, in kernel BSS. */
static uint8_t g_image[IMAGE_MAX];

proc_t *proc_current(void)
{
    return g_current;
}

/* TEMPORARY Xorg debugging: every kernel entry (syscall, interrupt) must run
 * on the *current* task's own kernel-stack slot.  If the stack pointer sits
 * inside some other task's slot, print an alarm -- that is the signature of
 * one task's frames being overwritten by another context, which is what the
 * epoll saved-register corruption looks like. */
void proc_kstack_audit(const char *tag)
{
    proc_t  *cur = g_current;
    uint64_t rsp, base;

    if (!cur)
        return;
    asm volatile("mov %%rsp, %0" : "=r"(rsp));

    base = (uint64_t)(uintptr_t)g_kstacks;
    if (rsp < base || rsp >= base + (uint64_t)MAX_PROCS * KSTACK_SIZE)
        return; /* scheduler / per-CPU stack: fine */

    unsigned mine = (unsigned)(cur - g_procs);
    unsigned slot = (unsigned)((rsp - base) / KSTACK_SIZE);
    if (slot == mine)
        return;

    dbg_puts("STK ");
    dbg_puts(tag);
    dbg_puts(" pid=");
    dbg_puts_dec((uint32_t)cur->pid);
    dbg_puts(" rsp=");
    dbg_puts_hex(rsp);
    dbg_puts(" slot=");
    dbg_puts_dec((uint32_t)slot);
    dbg_puts(" mine=");
    dbg_puts_dec((uint32_t)mine);
    dbg_puts("\r\n");
}

proc_t *proc_by_pid(int pid)
{
    for (int i = 0; i < MAX_PROCS; i++)
        if (g_procs[i].state != PROC_UNUSED && g_procs[i].pid == pid)
            return &g_procs[i];
    return NULL;
}

int proc_capacity(void)
{
    return MAX_PROCS;
}

proc_t *proc_at(int i)
{
    return (i >= 0 && i < MAX_PROCS) ? &g_procs[i] : NULL;
}

/* One clean FPU/SSE state, captured once at boot (see fpu_init_once) and
 * copied into every new process during proc_alloc, so each starts with the
 * default MXCSR and zeroed XMM registers.  Declared here, ahead of proc_alloc
 * which seeds it, and defined/initialised below. */
static uint8_t g_fpu_init[512] __attribute__((aligned(16)));

static proc_t *proc_alloc(void)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        uint64_t bit = slot_bit(i);
        if (g_procs[i].state != PROC_UNUSED)
            continue;
        /* Atomic claim: two cores can fork at once, and between the scan
         * and fork setting a real state the slot reads PROC_UNUSED (the
         * invisible-by-design window) -- the busy bit is what keeps both
         * cores out of one 16 KiB stack. */
        if (__atomic_fetch_or(&g_slot_busy[slot_word(i)], bit, __ATOMIC_ACQ_REL) & bit)
            continue;

        proc_t *p = &g_procs[i];
        memset(p, 0, sizeof(*p));
        p->pid        = g_next_pid++;
        p->tgid       = p->pid; /* a fresh process is its own group leader */
        p->nsproxy    = &init_nsproxy;
        p->start_tick = timer_ticks();
        p->kstack_top = (uint64_t)(uintptr_t)g_kstacks[i] + KSTACK_SIZE;
        /* EEVDF: the slice is fixed; vruntime/deadline are set when the
         * process joins the run queue.  Fresh processes own no BKL and
         * run nowhere yet. */
        p->vlag       = 0;
        p->rq_cpu     = -1;
        p->tprio      = 0;
        p->pi_boost   = 0;
        p->pi_waiters = NULL;
        p->pi_wnext   = NULL;
        p->pi_owner   = NULL;
        p->tl = p->tr = NULL;
        p->bkl_held   = 0;
        p->bkl_pending = 0;
        p->on_cpu     = -1;
        p->ever_saved = 0;
        p->slice      = EEVDF_SLICE_TICKS * VIRT_UNIT;
        p->files = files_alloc();
    p->dumpable = 1;
        if (!p->files) {
            slot_release(p);
            return NULL;
        }
        /* Per-process memory bookkeeping musl expects the kernel to keep.
         * brk starts at the base of the user heap region; TLS and the futex
         * clear-word are zero until a program sets them. */
        p->sig_mask        = 0;
        p->syscall_nr      = -1;
        p->brk             = USER_BRK_BASE;
        p->fs_base         = 0;
        p->clear_child_tid = 0;
        /* Defaults for a process with no parent to inherit from; fork()
         * overwrites both from the parent a moment later. */
        strncpy(p->cwd, "/", GNUOS_PATH_MAX - 1);
        p->umask = 022;
        /* No controlling terminal until something claims one with TIOCSCTTY;
         * PID 1 is given terminal 1 explicitly in proc_spawn_init(). */
        p->ctty = -1;
        /* Credentials default to root.  Everything on the system descends
         * from PID 1, which is root, and fork() overwrites these from the
         * parent immediately -- so the default only ever applies to init. */
        p->uid = p->euid = p->suid = 0;
        p->gid = p->egid = p->sgid = 0;
        p->cap_effective = p->cap_permitted = p->cap_inheritable = CAP_FULL;
        p->ngroups                                               = 0;
        /* Hand the new process the one clean FPU/SSE state captured at boot,
         * so it starts with the default MXCSR and zeroed XMM registers. */
        memcpy(p->fpu, g_fpu_init, sizeof(p->fpu));
        /* Unattached until fork/clone/init/kthread enter it somewhere: the
         * cgroup counters only count tasks that have been entered.  The
         * state is still PROC_UNUSED, so no membership scan can see it
         * before the enter happens. */
        p->cg           = -1;
        p->sched_weight = CG_NICE0;
        p->cg_park_next = -1;
        return p;
    }
    dbg_puts("PROC: proc_alloc: all slots busy\r\n");
    return NULL;
}

/* One clean FPU/SSE state, captured once at boot, copied into every new
 * process so it starts with the default MXCSR and zeroed XMM registers. */
static void fpu_init_once(void)
{
    asm volatile("fninit");
    asm volatile("fxsave (%0)" ::"r"(g_fpu_init) : "memory");
}

void proc_init(void)
{
    memset(g_procs, 0, sizeof(g_procs));
    uint32_t gl, gh;
    asm volatile("rdmsr" : "=a"(gl), "=d"(gh) : "c"((uint32_t)0xC0000101));
    dbg_puts("PROC: gsbase=");
    dbg_puts_hex(((uint64_t)gh << 32) | gl);
    dbg_puts("\r\n");
    g_current = NULL;
    fpu_init_once();
}

/* Write the current process's TLS base into the FS base MSR.  Called by
 * schedule() on every context switch, and again from arch_prctl's handler, so
 * a process always runs with the %fs base it last asked for -- whether that
 * change happened between switches or mid-syscall.
 *
 * The user-mode FS segment base lives in IA32_FS_BASE (0xC0000100).  Do not
 * confuse it with IA32_KERNEL_GS_BASE (0xC0000102): writing the TLS there
 * swaps the *kernel* GS base and leaves user %fs pointing at 0, which makes
 * every %fs-relative TLS access by libc land in low memory and corrupts the
 * stack -- exactly the failure that crashed musl's hello at a builtin_tls
 * address. */
#define MSR_IA32_FS_BASE 0xC0000100ULL

static void wrmsr(uint32_t msr, uint64_t val)
{
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

void proc_set_fs(proc_t *p)
{
    if (!p)
        return;
    wrmsr((uint32_t)MSR_IA32_FS_BASE, p->fs_base);
}

/* ---- building a startable stack --------------------------------------- */
/*
 * Fabricate the kernel stack of a task that has "just been switched away
 * from" while sitting in ret_to_user with a full trap frame ready to go.
 * Returns the value to put in p->saved_rsp.
 */
static uint64_t build_startup_stack(proc_t *p, const regs_t *frame)
{
    uint64_t sp = p->kstack_top;

    /* 1. the trap frame ret_to_user will pop */
    sp -= sizeof(regs_t);
    regs_t *f = (regs_t *)(uintptr_t)sp;
    *f        = *frame;

    /* 2. the return address switch_context will "return" to */
    sp -= 8;
    *(uint64_t *)(uintptr_t)sp = (uint64_t)(uintptr_t)ret_to_user_fresh;

    /* 3. the six callee-saved registers switch_context restores */
    sp -= 6 * 8;
    memset((void *)(uintptr_t)sp, 0, 6 * 8);

    return sp;
}

static void make_user_frame(regs_t *f, uint64_t entry, uint64_t stack)
{
    memset(f, 0, sizeof(*f));
    f->rip    = entry;
    f->cs     = SEL_UCODE;
    f->rflags = 0x202; /* IF set, nothing else */
    f->rsp    = stack;
    f->ss     = SEL_UDATA;
}

/* ---- argv / envp ------------------------------------------------------ */
/*
 * Lay out the initial process stack the way a SysV _start expects to find it:
 *
 *   [argc][argv0..argvN][NULL][envp0..envpM][NULL][auxv pairs][AT_NULL]
 *   ... then the string bodies themselves, higher up ...
 *
 * Returns the new stack pointer, or 0 on failure.
 *
 * The environment used to be hardcoded to an empty vector here, which is a
 * subtle way to break every program that is not a toy: bash with no PATH
 * cannot find a single external command, and with no TERM readline falls back
 * to a dumb terminal.  envp is now carried end to end from the execve caller.
 */
/* Push one auxv (type, value) pair.  The vector is built downwards, so the
 * value word lands above its type word and a bottom-up reader sees the pair
 * in the right order. */
static int push_aux(addrspace_t *as, uint64_t *sp, uint64_t type, uint64_t val)
{
    *sp -= 8;
    if (!vmm_copy_to_user(as, *sp, &val, 8))
        return 0;
    *sp -= 8;
    if (!vmm_copy_to_user(as, *sp, &type, 8))
        return 0;
    return 1;
}

/* Pointer slots for the strings we push, filled top-down.  Static for the
 * same reason the arena is: MAX_ARGS + MAX_ENVS words is 2 KiB and the kernel
 * stack is only 16 KiB. */
static uint64_t g_strptr[MAX_ARGS + MAX_ENVS];

static uint64_t push_args(addrspace_t *as, uint64_t stack_top, char *const argv[], int argc,
                          char *const envp[], int envc, uint64_t phdr, uint16_t phnum,
                          uint64_t entry, uint64_t ldso_base, const char *execfn,
                          uint64_t *env_lo, uint64_t *env_hi)
{
    uint64_t *arg_ptr = g_strptr;
    uint64_t *env_ptr = g_strptr + MAX_ARGS;
    uint64_t  sp      = stack_top;

    /* Strings first, from the very top downwards: environment, then argv.
     * No per-string alignment: these are char arrays, not words, and padding
     * between them would show up as empty entries in /proc/<pid>/environ
     * (which hands the block to userland verbatim, NUL-separated). */
    if (env_lo)
        *env_lo = 0;
    if (env_hi)
        *env_hi = 0;
    uint64_t env_top = sp;
    for (int i = envc - 1; i >= 0; i--) {
        uint32_t len = (uint32_t)strlen(envp[i]) + 1;
        sp -= len;
        if (!vmm_copy_to_user(as, sp, envp[i], len))
            return 0;
        env_ptr[i] = sp;
    }
    /* The block is contiguous: every string was copied back to back, so
     * [sp, env_top) is exactly "K=V\0K=V\0..." with nothing between. */
    if (env_hi)
        *env_hi = env_top;
    if (env_lo)
        *env_lo = sp;
    for (int i = argc - 1; i >= 0; i--) {
        uint32_t len = (uint32_t)strlen(argv[i]) + 1;
        sp -= len;
        if (!vmm_copy_to_user(as, sp, argv[i], len))
            return 0;
        arg_ptr[i] = sp;
    }

    /*
     * AT_RANDOM points at sixteen bytes the libc uses to seed its stack
     * guard.  musl copes with the entry being absent, but it then leaves the
     * canary zero; supplying real bytes costs one push and makes the
     * -fstack-protector builds of third-party userland meaningful.
     */
    uint64_t at_random = 0;
    {
        uint64_t seed[2];
        uint64_t t = timer_ticks() * 6364136223846793005ULL + 1442695040888963407ULL;
        seed[0]    = t ^ (uint64_t)(uintptr_t)as;
        t          = t * 6364136223846793005ULL + 1442695040888963407ULL;
        seed[1]    = t ^ entry;
        sp -= 16;
        sp &= ~15ULL;
        if (!vmm_copy_to_user(as, sp, seed, 16))
            return 0;
        at_random = sp;
    }

    /*
     * AT_EXECFN: the pathname execve() was called with, NUL-terminated.  musl's
     * __libc_start_main and glibc's program_invocation_name both read it; the
     * kernel already has the string here, so not publishing it only forces
     * userland to re-derive argv[0] (which sh and busybox applets rewrite).
     */
    uint64_t execfn_va = 0;
    if (execfn && *execfn) {
        uint32_t len = (uint32_t)strlen(execfn) + 1;
        sp -= len;
        if (!vmm_copy_to_user(as, sp, execfn, len))
            return 0;
        execfn_va = sp;
    }

    /* auxv, written high-to-low like everything else, so a bottom-up reader
     * sees AT_PHDR first and AT_NULL last.
     *
     * AT_PHDR/AT_PHENT/AT_PHNUM are published only when the loader actually
     * located the program header table inside a mapped segment.  Advertising
     * AT_PHNUM with a NULL AT_PHDR is worse than saying nothing at all: musl's
     * __init_tls walks that many entries unconditionally and faults on the
     * first one.  With the triple absent it falls back to its builtin TLS. */
    /*
     * Align the WHOLE vector block in one shot: everything from here down
     * to argc is (auxv pairs) + (argc+envc+3) words, and SysV wants %rsp
     * 16-byte aligned at process entry.  The pad -- when needed -- goes
     * HERE, above AT_NULL, where no libc auxv scan can ever reach it.
     *
     * It used to sit between envp's NULL and the first auxv pair as an
     * UNWRITTEN (hence zero) stack word: musl stops its auxv walk at the
     * first zero type, saw no auxv at all, computed its load base as 0
     * and died in _dlstart_c self-relocation -- killing exactly those
     * dynamically-linked binaries whose argument lengths happened to
     * require the pad, while others booted fine.
     */
    {
        uint64_t vec = 8ULL * (uint64_t)(argc + envc + 3);
        uint64_t top = sp & ~15ULL;
        if (((top - vec) & 15) != 0)
            top -= 8;
        sp = top;
    }
    if (!push_aux(as, &sp, AT_NULL, 0))
        return 0;
    if (execfn_va && !push_aux(as, &sp, AT_EXECFN, execfn_va))
        return 0;
    if (!push_aux(as, &sp, AT_ENTRY, entry))
        return 0;
    if (!push_aux(as, &sp, AT_PAGESZ, 4096))
        return 0;
    if (!push_aux(as, &sp, AT_CLKTCK, SCHED_HZ))
        return 0;
    if (!push_aux(as, &sp, AT_SECURE, 0))
        return 0;
    /* musl computes libc.secure as "(aux[0]&0x7800)!=0x7800 || uid!=euid ||
     * gid!=egid || AT_SECURE": the 0x7800 mask covers exactly these four
     * entries, so leaving any of them out marks EVERY process as running
     * setuid and musl's secure_getenv() then returns NULL unconditionally --
     * which is how libxkbcommon ended up blind to XKB_CONFIG_ROOT. */
    if (!push_aux(as, &sp, AT_UID, 0))
        return 0;
    if (!push_aux(as, &sp, AT_EUID, 0))
        return 0;
    if (!push_aux(as, &sp, AT_GID, 0))
        return 0;
    if (!push_aux(as, &sp, AT_EGID, 0))
        return 0;
    if (!push_aux(as, &sp, AT_RANDOM, at_random))
        return 0;
    /* AT_BASE: the load address of the dynamic linker, if there is one.
     * musl's dynlink derives its own base from this (falling back to
     * AT_PHDR & -4096 when absent); a statically linked process has no
     * linker and gets no entry, which is exactly the Linux behaviour. */
    if (ldso_base) {
        if (!push_aux(as, &sp, AT_BASE, ldso_base))
            return 0;
    }
    if (phnum) {
        if (!push_aux(as, &sp, AT_PHNUM, phnum))
            return 0;
        if (!push_aux(as, &sp, AT_PHENT, ELF64_PHDR_SIZE))
            return 0;
        if (!push_aux(as, &sp, AT_PHDR, phdr))
            return 0;
    }

    /* The envp array, then the argv array, then argc.
     *
     * argc, argv[0..argc-1], argv[argc]==NULL, envp[0..envc-1] and
     * envp[envc]==NULL are one contiguous block of argc+envc+3 words, so any
     * alignment padding has to go *above* it -- a pad inserted anywhere
     * inside would punch a hole in one of the two arrays.  The SysV ABI wants
     * %rsp 16-byte aligned at process entry (pointing at argc); that is
     * Linux's STACK_ROUND in create_elf_tables, and it is not the same as the
     * call-site convention where %rsp%16==8 because a return address has been
     * pushed.  The alignment itself is done above, before AT_NULL is pushed,
     * so no hole exists inside the vector. */

    sp -= 8;
    uint64_t nul = 0;
    if (!vmm_copy_to_user(as, sp, &nul, 8))
        return 0; /* envp[envc] == NULL */

    for (int i = envc - 1; i >= 0; i--) {
        sp -= 8;
        if (!vmm_copy_to_user(as, sp, &env_ptr[i], 8))
            return 0;
    }

    sp -= 8;
    if (!vmm_copy_to_user(as, sp, &nul, 8))
        return 0; /* argv[argc] == NULL */

    for (int i = argc - 1; i >= 0; i--) {
        sp -= 8;
        if (!vmm_copy_to_user(as, sp, &arg_ptr[i], 8))
            return 0;
    }

    sp -= 8;
    uint64_t n = (uint64_t)argc;
    if (!vmm_copy_to_user(as, sp, &n, 8))
        return 0;

    return sp;
}

/* ---- image loading ---------------------------------------------------- */
/*
 * Read `path`, build a fresh address space around it and work out where its
 * stack pointer and instruction pointer should start.  Nothing about the
 * caller is touched, so a failure here is always recoverable.
 */
static int build_image(const char *path, char *const argv[], int argc, char *const envp[], int envc,
                       addrspace_t **out_as, uint64_t *out_entry, uint64_t *out_sp,
                       uint64_t *out_env_lo, uint64_t *out_env_hi)
{
    uint32_t size = 0;
    if (!vfs_read_all(path, g_image, sizeof(g_image), &size)) {
        /* Transient deep-path ENOENT trap.  Only interesting when the file
         * really is there (a re-probe finds it): that means the failure was
         * a one-off (fd-table pressure, race), not a genuine miss -- the
         * latter is a normal error the caller already handles. */
        uint32_t ru, rg, rm;
        int      rd2;
        if (vfs_owner(path, &ru, &rg, &rm, &rd2, 1) == 0) {
            dbg_puts("EXEC-READ-FAIL(transient) path=");
            dbg_puts(path);
            dbg_puts("\r\n");
        }
        return -E_NOENT;
    }

    addrspace_t *as = vmm_create();
    if (!as)
        return -E_NOMEM;

    uint64_t entry = 0;
    uint64_t phdr  = 0;
    uint16_t phnum = 0;
    char     interp[64];
    /* ENOEXEC, not EINVAL: "I read the file and it is not something I can
     * run" is a distinct answer from "your arguments were wrong", and bash
     * keys its fallback-to-shell-script behaviour off exactly this errno. */
    if (load_executable(as, g_image, size, DYN_PROG_BASE, &entry, &phdr, &phnum, interp,
                        sizeof interp, 0) <= 0) {
        vmm_destroy(as);
        return -E_NOEXEC;
    }

    /* A PT_INTERP in the image means this is a dynamically linked program:
     * the interpreter (ld-musl) is a second ELF, loaded at LDSO_BASE, and it
     * -- not the main program -- receives the entry point.  The main
     * program's own entry travels to it via AT_ENTRY; AT_BASE tells it where
     * it lives.  Load the interpreter into the same fresh address space. */
    uint64_t ldso_base = 0;
    /* Linux semantics: AT_ENTRY always names the MAIN program's e_entry,
     * even though the kernel starts the process at the interpreter's entry.
     * musl's __dls3 ends with CRTJMP(aux[AT_ENTRY], argv-1) -- handing off
     * to whatever AT_ENTRY names.  Pushing the interpreter's own entry made
     * every dynamically linked program re-run ld.so from _start after the
     * link completed: the second __dls3 pass re-ran with mallocng already
     * initialised and died in calloc's allzero fast path (rc=139), and any
     * binary that survived a couple of passes only did so by luck. */
    uint64_t app_entry = entry;
    if (interp[0]) {
        uint32_t isize = 0;
        if (!vfs_read_all(interp, g_image, sizeof(g_image), &isize)) {
            vmm_destroy(as);
            return -E_NOENT;
        }
        uint64_t ientry = 0;
        uint64_t iphdr  = 0;
        uint16_t iphnum = 0;
        if (load_executable(as, g_image, isize, LDSO_BASE, &ientry, &iphdr, &iphnum, NULL, 0,
                            1) <= 0) {
            vmm_destroy(as);
            return -E_NOEXEC;
        }
        ldso_base = LDSO_BASE;
        entry     = ientry; /* the process starts in the linker */
    }

    /* Stack top, slid per exec.  Drawn from the same CSPRNG-backed stream
     * getrandom(2) uses, so the slide is unpredictable even to a process that
     * can read /dev/urandom -- and a fixed stack top is exactly what a
     * stack-smashing payload needs to know. */
    uint64_t srnd = 0;
    krandom_bytes(&srnd, sizeof srnd);
    uint64_t stack_top = USER_STACK_TOP - (srnd % (STACK_ASLR_SPAN / 4096ULL)) * 4096ULL;
    as->stack_top      = stack_top;

    if (!vmm_alloc_range(as, stack_top - USER_STACK_SIZE, USER_STACK_SIZE,
                         VM_USER | VM_WRITE)) {
        vmm_destroy(as);
        return -E_NOMEM;
    }

    uint64_t sp = push_args(as, stack_top - 16, argv, argc, envp, envc, phdr, phnum, app_entry,
                            ldso_base, path, out_env_lo, out_env_hi);
    if (!sp) {
        vmm_destroy(as);
        return -E_NOMEM;
    }

    *out_as    = as;
    *out_entry = entry;
    *out_sp    = sp;
    return 0;
}

/*
 * Record argv in the NUL-separated form /proc/<pid>/cmdline is defined to
 * have.  Truncation is silent and safe: the buffer always ends on a complete
 * NUL-terminated word, so a reader parsing it can never run off the end.
 */
static void proc_set_cmdline(proc_t *p, char *const argv[], int argc)
{
    uint32_t n = 0;
    for (int i = 0; i < argc && argv[i]; i++) {
        uint32_t len = (uint32_t)strlen(argv[i]) + 1;
        if (n + len > sizeof(p->cmdline))
            break;
        memcpy(p->cmdline + n, argv[i], len);
        n += len;
    }
    p->cmdline_len = n;
}

/*
 * The environment PID 1 is born with, and therefore -- since every other
 * process descends from it through fork -- the default environment of the
 * whole system.  Setting it here rather than in init.c means it is already in
 * place for /etc/rc, which runs before anything has a chance to export
 * anything.  PATH is what lets a shell find a command by name at all; TERM is
 * what stops readline from falling back to its dumb-terminal line editor.
 */
static char *const g_init_env[] = {
    (char *)"PATH=/bin:/usr/bin:/sbin:/usr/sbin",
    (char *)"HOME=/root",
    (char *)"TERM=linux",
    (char *)"SHELL=/bin/bash",
    (char *)"USER=root",
    (char *)"LOGNAME=root",
    (char *)"TMPDIR=/tmp",
    (char *)"PWD=/",
    NULL,
};
#define INIT_ENVC ((int)(sizeof(g_init_env) / sizeof(g_init_env[0])) - 1)

/* Kernel-consumed options must not leak into init's argv: a shell used as
 * `init=/bin/bash` would try to open `console=ttyS0` as a script file.  Only
 * genuine init arguments (e.g. `single`, or a program's own flags) go through. */
static int init_arg_is_kernel_opt(const char *tok)
{
    static const char *const prefixes[] = {
        "init=", "console=", "root=", "desktop=", "rootfstype=",
        "mem=", "quiet", "splash", "ro", "rw",
    };
    for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++)
        if (!strncmp(tok, prefixes[i], strlen(prefixes[i])))
            return 1;
    return 0;
}

int proc_spawn_init(const char *path)
{
    /* Splice the boot command line into init's argv[1..], Linux style.
     * The carrier is an initrd-root /cmdline file (written by make from
     * KCMD=...): this Limine build does not deliver its conf `cmdline:` to
     * direct-protocol kernels, and reading the file here -- the same VFS
     * the /init.elf read below uses, moments later -- is guaranteed to see
     * the mounted root.  `single` in that file selects single-user mode. */
    char *argv[16];
    int   argc   = 0;
    argv[argc++] = (char *)path;

    extern char g_boot_cmdline[256];
    /* The Limine command line (g_boot_cmdline, filled by main.c from
     * cmdline_request) wins.  Only if it is empty do we fall back to the
     * initrd /cmdline file written by make from KCMD=... */
    if (g_boot_cmdline[0] == 0) {
        uint32_t clen = 0;
        if (vfs_read_all("/cmdline", g_boot_cmdline, (uint32_t)sizeof(g_boot_cmdline) - 1, &clen)) {
            g_boot_cmdline[clen] = 0;
            while (clen > 0 &&
                   (g_boot_cmdline[clen - 1] == '\n' || g_boot_cmdline[clen - 1] == '\r' ||
                    g_boot_cmdline[clen - 1] == ' '))
                g_boot_cmdline[--clen] = 0;
        }
    }
    if (g_boot_cmdline[0]) {
        char *p = g_boot_cmdline;
        while (p && *p && argc < 15) {
            while (*p == ' ' || *p == '\t')
                p++;
            if (!*p)
                break;
            if (!init_arg_is_kernel_opt(p))
                argv[argc++] = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            if (*p)
                *p++ = 0;
        }
    }
    argv[argc] = NULL;

    addrspace_t *as;
    uint64_t     entry, sp;
    uint64_t     env_lo = 0, env_hi = 0;
    int          r = build_image(path, argv, argc, g_init_env, INIT_ENVC, &as, &entry, &sp,
                                 &env_lo, &env_hi);
    if (r < 0)
        return r;

    proc_t *p = proc_alloc();
    if (!p) {
        vmm_destroy(as);
        return -E_NOMEM;
    }

    p->ppid = 0;
    p->pgid = p->pid;
    /* PID 1 is the session leader of the one session that exists at boot, and
     * every process inherits that sid until something calls setsid(). */
    p->sid = p->pid;
    p->as  = as;
    strncpy(p->name, "init", sizeof(p->name) - 1);
    strncpy(p->exe_path, path, sizeof(p->exe_path) - 1);
    p->exe_path[sizeof(p->exe_path) - 1] = '\0';
    proc_set_cmdline(p, argv, argc);
    p->env_start = env_lo;
    p->env_end   = env_hi;

    /* PID 1's controlling terminal is the first one, the same console the
     * kernel has been logging to.  It has to be set before the open below:
     * /dev/tty resolves against exactly this field. */
    p->ctty = 0;

    /* PID 1 is handed the console on fds 0/1/2; everything descended from it
     * inherits them through fork(), which is how a child shell ends up
     * talking to the same terminal without opening anything itself. */
    int h = vfs_file_open("/dev/tty", O_RDWR);
    if (h >= 0) {
        p->files->fds[0] = h;
        p->files->fds[1] = h;
        vfs_file_ref(h);
        p->files->fds[2] = h;
        vfs_file_ref(h);
    } else {
        pr_warn("init: /dev/tty open failed (%d); PID 1 starts with no stdio\n", h);
    }

    regs_t f;
    make_user_frame(&f, entry, sp);
    p->saved_rsp = build_startup_stack(p, &f);
    /* PID 1 lives in the root cgroup. */
    if (cg_attach_new(p, CG_ROOT) < 0) {
        vmm_destroy(p->as);
        p->as = NULL;
        slot_release(p);
        return -E_AGAIN;
    }
    proc_make_runnable(p);

    dbg_puts("PROC: init is pid ");
    dbg_puts_dec((uint32_t)p->pid);
    dbg_puts(", entry ");
    dbg_puts_hex(entry);
    dbg_puts("\r\n");
    return p->pid;
}

/* ---- kernel threads ----------------------------------------------------
 * A kthread is a task whose entry is a kernel function, not a user program:
 * it runs on the shared kernel page tables (vmm_kernel_as), owns no user
 * memory, and its first scheduling returns into kthread_trampoline instead
 * of ret_to_user.  The fabricated switch_context frame plants the bootstrap
 * block in R12; the trampoline hands it to kthread_bootstrap() which runs
 * entry(arg) and then exits the thread. */

void kthread_bootstrap(kthread_bootstrap_t *b)
{
    void (*entry)(void *) = b->entry;
    void   *arg           = b->arg;
    proc_t *me            = proc_current();
#ifdef SYSTRACE
    {
        extern void dbg_puts(const char *);
        dbg_puts("KBOOT\n");
    }
#endif

    kfree(b); /* entry may need the heap */

    entry(arg);

    /* The thread is done.  It ran on the shared kernel page tables; drop
     * the address-space reference before proc_exit tears the task down,
     * or proc_teardown would destroy the kernel PML4 under our feet. */
    if (me)
        me->as = NULL;
    proc_exit(0);
    __builtin_unreachable();
}

/* ---- kthreadd (PID 2) --------------------------------------------------
 * Linux requires a PID 2 "kthreadd" that owns all kernel threads.  When a
 * kernel subsystem calls kthread_create(), it queues a work item here and
 * kthreadd wakes, allocates a proc_t from the kernel page tables, sets up
 * the trampoline frame, and makes the new thread runnable.  This keeps the
 * process tree tidy (ps shows [kthreadd] as parent of every [foo] thread)
 * and satisfies the tgid/ppid invariants musl pthreads relies on. */
static proc_t *g_kthreadd;

void kthread_wakeup(void)
{
    if (g_kthreadd && g_kthreadd->state == PROC_BLOCKED) {
        proc_make_runnable(g_kthreadd);
        schedule();
    }
}

/* The work-queue consumer: sleep when empty, finish one thread per item.
 * kthread_create() has already allocated the proc_t and set its name;
 * kthreadd fills in the remaining fields (ppid, kernel as, trampoline)
 * and makes it runnable. */
static void kthreadd_main(void *arg)
{
    (void)arg;

    for (;;) {
        spin_lock(&g_proc_lock);
        if (!g_kthread_work_head) {
            g_kthreadd->state = PROC_BLOCKED;
            spin_unlock(&g_proc_lock);
            schedule();
            continue;
        }
        /* Dequeue the oldest request. */
        kthread_work_t *w   = g_kthread_work_head;
        g_kthread_work_head = w->next;
        if (!g_kthread_work_head)
            g_kthread_work_tail = NULL;
        spin_unlock(&g_proc_lock);

        proc_t *p = w->proc;
        if (!p) {
            kfree(w);
            continue;
        }

        kthread_bootstrap_t *b = kmalloc(sizeof(*b));
        if (!b) {
            slot_release(p);
            kfree(w);
            continue;
        }
        b->entry = w->entry;
        b->arg   = w->arg;
        kfree(w);

        p->as      = vmm_kernel_as();
        p->fs_base = 0;
        p->uid = p->euid = p->suid = 0;
        p->cap_effective = p->cap_permitted = p->cap_inheritable = CAP_FULL;
        p->ppid                                                  = g_kthreadd->pid;
        p->pgid                                                  = p->pid;
        p->sid                                                   = g_kthreadd->sid;

        /* Fabricate a switch_context frame: six callee-saved registers and
         * a return address of kthread_trampoline. */
        uint64_t sp = p->kstack_top;
        sp -= 8;
        *(uint64_t *)(uintptr_t)sp = (uint64_t)(uintptr_t)kthread_trampoline;
        sp -= 6 * 8;
        uint64_t *regs = (uint64_t *)(uintptr_t)sp;
        regs[0]        = 0;                      /* r15 */
        regs[1]        = 0;                      /* r14 */
        regs[2]        = 0;                      /* r13 */
        regs[3]        = (uint64_t)(uintptr_t)b; /* r12 */
        regs[4]        = 0;                      /* rbx */
        regs[5]        = 0;                      /* rbp */
        p->saved_rsp   = sp;

        if (cg_attach_new(p, CG_ROOT) < 0) {
            kfree(b);
            slot_release(p);
            continue;
        }
        proc_make_runnable(p);
    }
    __builtin_unreachable();
}

/* Spawn kthreadd as PID 2.  Must be called *after* proc_spawn_init() so
 * that proc_alloc() hands it the second pid. */
int proc_spawn_kthreadd(void)
{
    proc_t *p = proc_alloc();
    if (!p) {
        extern void dbg_puts(const char *);
        dbg_puts("KTHRD: proc_alloc failed\r\n");
        return -1;
    }

    p->as      = vmm_kernel_as();
    p->fs_base = 0;
    p->uid = p->euid = p->suid = 0;
    p->cap_effective = p->cap_permitted = p->cap_inheritable = CAP_FULL;
    p->ppid                                                  = 0;
    p->pgid                                                  = p->pid;
    p->sid                                                   = p->pid;
    strncpy(p->name, "kthreadd", sizeof(p->name) - 1);

    /* Fabricate a switch_context frame pointing at kthreadd_main(NULL). */
    kthread_bootstrap_t *b = kmalloc(sizeof(*b));
    if (!b) {
        slot_release(p);
        return -1;
    }
    b->entry = kthreadd_main;
    b->arg   = NULL;

    uint64_t sp = p->kstack_top;
    sp -= 8;
    *(uint64_t *)(uintptr_t)sp = (uint64_t)(uintptr_t)kthread_trampoline;
    sp -= 6 * 8;
    uint64_t *regs = (uint64_t *)(uintptr_t)sp;
    regs[0]        = 0;                      /* r15 */
    regs[1]        = 0;                      /* r14 */
    regs[2]        = 0;                      /* r13 */
    regs[3]        = (uint64_t)(uintptr_t)b; /* r12 */
    regs[4]        = 0;                      /* rbx */
    regs[5]        = 0;                      /* rbp */
    p->saved_rsp   = sp;

    if (cg_attach_new(p, CG_ROOT) < 0) {
        extern void dbg_puts(const char *);
        extern int  cg_live(int);
        dbg_puts("KTHRD: cg_attach_new failed cg=");
        dbg_puts_dec((uint32_t)p->cg);
        dbg_puts(" live=");
        dbg_puts_dec((uint32_t)cg_live(0));
        dbg_puts("\r\n");
        kfree(b);
        slot_release(p);
        return -1;
    }

    g_kthreadd = p;
    proc_make_runnable(p);
    return p->pid;
}

/* ---- swapper (PID 0) ---------------------------------------------------
 * The per-CPU idle task, Linux's [swapper/0].  It is the only process with
 * pid 0 and it really runs: whenever no other task is runnable the idle
 * loop re-enables interrupts (or the tick would never fire again -- hlt
 * with IF=0 sleeps until an NMI and the scheduler dies in its sleep),
 * drops the CPU into hlt, and wakes on the next interrupt, exactly like
 * Linux's arch_cpu_idle(). */
static void idle_main(void *arg)
{
    (void)arg;
    for (;;) {
        __asm__ volatile("sti; hlt");
    }
}

int proc_spawn_swapper(void)
{
    proc_t *p = proc_alloc();
    if (!p) {
        extern void dbg_puts(const char *);
        dbg_puts("SWAP: proc_alloc failed\r\n");
        return -1;
    }

    p->as      = vmm_kernel_as();
    p->fs_base = 0;
    p->uid = p->euid = p->suid = 0;
    p->cap_effective = p->cap_permitted = p->cap_inheritable = CAP_FULL;
    p->ppid                                                  = 0;
    p->pgid                                                  = p->pid;
    p->sid                                                   = p->pid;
    strncpy(p->name, "swapper/0", sizeof(p->name) - 1);

    /* The pid-0 reservation runs only when nothing else is runnable, so it
     * never needs a fabricated trampoline frame: mark it runnable and let
     * the scheduler pick it from the queue like any other kernel thread.
     * The bootstrap block rides in R12 like every kthreadd child. */
    kthread_bootstrap_t *b = kmalloc(sizeof(*b));
    if (!b) {
        slot_release(p);
        return -1;
    }
    b->entry = idle_main;
    b->arg   = NULL;

    uint64_t sp = p->kstack_top;
    sp -= 8;
    *(uint64_t *)(uintptr_t)sp = (uint64_t)(uintptr_t)kthread_trampoline;
    sp -= 6 * 8;
    uint64_t *regs = (uint64_t *)(uintptr_t)sp;
    regs[0]        = 0;                      /* r15 */
    regs[1]        = 0;                      /* r14 */
    regs[2]        = 0;                      /* r13 */
    regs[3]        = (uint64_t)(uintptr_t)b; /* r12 */
    regs[4]        = 0;                      /* rbx */
    regs[5]        = 0;                      /* rbp */
    p->saved_rsp   = sp;

    if (cg_attach_new(p, CG_ROOT) < 0) {
        kfree(b);
        slot_release(p);
        return -1;
    }

    proc_make_runnable(p);
    return p->pid;
}

proc_t *kthread_create(const char *name, void (*entry)(void *), void *arg)
{
    if (!entry)
        return NULL;

#ifdef SYSTRACE
    { /* Name the creator: "KBOOT KBOOT" then silence used to be anonymous. */
        extern void dbg_puts(const char *);
        extern void dbg_puts_hex(uint64_t);
        dbg_puts("KTHREAD-CREATE name=");
        dbg_puts(name ? name : "?");
        dbg_puts(" entry=");
        dbg_puts_hex((uint64_t)(uintptr_t)entry);
        dbg_puts(" caller=");
        dbg_puts_hex((uint64_t)__builtin_return_address(0));
        dbg_puts("\r\n");
    }
#endif

    proc_t *p = proc_alloc();
    if (!p)
        return NULL;

    p->as = vmm_kernel_as();
    if (name)
        strncpy(p->name, name, sizeof(p->name) - 1);

    kthread_work_t *w = kmalloc(sizeof(*w));
    if (!w) {
        slot_release(p);
        return NULL;
    }
    w->proc  = p;
    w->name  = name;
    w->entry = entry;
    w->arg   = arg;
    w->next  = NULL;

    spin_lock(&g_proc_lock);
    if (!g_kthread_work_tail)
        g_kthread_work_head = w;
    else
        g_kthread_work_tail->next = w;
    g_kthread_work_tail = w;
    spin_unlock(&g_proc_lock);

    kthread_wakeup();
    return p;
}

/* ---- credentials ------------------------------------------------------- */
/*
 * Who you are is inherited, never derived: a child of a process running as
 * uid 1000 is uid 1000, and the only things that ever change that are the
 * set*id syscalls and a set-user-ID exec.  Same for the controlling terminal,
 * which is why a command typed at a shell on tty4 opens tty4 when it opens
 * /dev/tty.
 */
static void inherit_creds(proc_t *child, const proc_t *parent)
{
    child->uid             = parent->uid;
    child->euid            = parent->euid;
    child->suid            = parent->suid;
    child->gid             = parent->gid;
    child->egid            = parent->egid;
    child->sgid            = parent->sgid;
    child->cap_effective   = parent->cap_effective;
    child->cap_permitted   = parent->cap_permitted;
    child->cap_inheritable = parent->cap_inheritable;
    child->no_new_privs    = parent->no_new_privs;
    child->ngroups         = parent->ngroups;
    for (uint32_t i = 0; i < parent->ngroups; i++)
        child->groups[i] = parent->groups[i];
    child->ctty = parent->ctty;
    strncpy(child->chroot, parent->chroot, GNUOS_PATH_MAX - 1);
    child->chroot[GNUOS_PATH_MAX - 1] = 0;
    /* The session keyring is credential state, so it follows the same rule
     * as the chroot: inherited by fork and clone, kept across exec. */
    child->session_kr = parent->session_kr;
    child->nsproxy = nsproxy_get(parent->nsproxy ? parent->nsproxy : &init_nsproxy);
}

int proc_in_group(const proc_t *p, uint32_t gid)
{
    if (!p)
        return 0;
    if (p->egid == gid)
        return 1;
    for (uint32_t i = 0; i < p->ngroups; i++)
        if (p->groups[i] == gid)
            return 1;
    return 0;
}

int proc_permitted(uint32_t mode, uint32_t uid, uint32_t gid, int want, int is_dir)
{
    proc_t *p = proc_current();

    /* Before there is a scheduler there is no one to check against, and the
     * kernel's own boot-time opens have to succeed. */
    if (!p)
        return 1;
    if (!want)
        return 1;

    cap_set_t caps = {p->cap_effective, p->cap_permitted, p->cap_inheritable};
    if (cap_have(&caps, CAP_DAC_OVERRIDE)) {
        /*
         * Privileged bypass (root owns this cap) -- except that "executable" is
         * not a privilege, it is a property of the file.  Linux refuses even
         * root an execve of a file with no x bit anywhere, and so do we: it
         * is what stops a stray `./notes.txt` reaching the ELF loader.  A
         * directory's x bit means "searchable", which root always may.
         */
        if ((want & 1) && !is_dir && !(mode & 0111))
            return 0;
        return 1;
    }

    int shift = (p->euid == uid) ? 6 : proc_in_group(p, gid) ? 3 : 0;
    return ((mode >> shift) & (uint32_t)want) == (uint32_t)want;
}

/* ---- fork ------------------------------------------------------------- */
int proc_fork(regs_t *r)
{
    proc_t *parent = g_current;

    proc_t *child = proc_alloc();
    if (!child)
        return -E_NOMEM;

    child->as = vmm_clone(parent->as);
    if (!child->as) {
        slot_release(child);
        return -E_NOMEM;
    }

    /* The child is born into its parent's cgroup; the pids controller may
     * refuse (fork then fails with EAGAIN, exactly as on Linux). */
    if (cg_attach_new(child, parent->cg) < 0) {
        vmm_put(child->as);
        child->as = NULL;
        slot_release(child);
        return -E_AGAIN;
    }

    child->ppid        = parent->pid;
    child->pgid        = parent->pgid;
    child->sid         = parent->sid;
    child->sig_ignored = parent->sig_ignored;
    /* The child inherits the parent's whole memory profile: blocked
     * signals, the break, the TLS base and every anonymous mapping, so a
     * post-fork execve starts from a clean copy and a post-fork return to
     * libc sees the same heap it left. */
    child->sig_mask = parent->sig_mask;
    /* Handlers survive fork -- the address space is a copy, so the handler
     * addresses still point at the same code.  (exec is where they have to
     * go away; see proc_execve.) */
    memcpy(child->sigact, parent->sigact, sizeof(child->sigact));
    child->brk             = parent->brk;
    child->fs_base         = parent->fs_base;
    child->clear_child_tid = parent->clear_child_tid;
    /* The current directory and the file-creation mask are inherited too;
     * that is what lets a shell `cd` once and have every command it forks
     * start there. */
    strncpy(child->cwd, parent->cwd, GNUOS_PATH_MAX - 1);
    child->session_kr = parent->session_kr;
    child->umask = parent->umask;
    inherit_creds(child, parent);
    strncpy(child->name, parent->name, sizeof(child->name) - 1);
    strncpy(child->exe_path, parent->exe_path, sizeof(child->exe_path) - 1);
    child->exe_path[sizeof(child->exe_path) - 1] = '\0';
    memcpy(child->cmdline, parent->cmdline, parent->cmdline_len);
    child->cmdline_len = parent->cmdline_len;
    /* The child's address space is a copy, so the same [start, end) names the
     * same environment block in it. */
    child->env_start   = parent->env_start;
    child->env_end     = parent->env_end;

    /* Shared file offsets are the point of the reference count; the fd
     * table itself is a private copy for fork(). */
    files_copy(child->files, parent->files);

    /* The child resumes exactly where the parent's syscall will return,
     * except that fork() reports 0 to it. */
    regs_t f         = *r;
    f.rax            = 0;
    child->saved_rsp = build_startup_stack(child, &f);
    proc_make_runnable(child);

    return child->pid;
}

/* ---- clone ------------------------------------------------------------
 * musl implements both fork() and pthread_create on top of the clone(2)
 * syscall, so a musl-linked userland (OpenRC, bash, ...) depends on it even
 * for a plain fork.  The toy has no copy-on-write and no shared-memory
 * threads worth the bookkeeping, so every case is handled as a full address
 * space copy -- exactly what proc_fork does.  That makes CLONE_VM "threads"
 * independent copies rather than truly shared, which is wrong if something
 * joins on a shared variable, but it cannot corrupt the parent's memory the
 * way sharing the page tables would when the child exits first.  The handful
 * of flags libc actually uses (TLS, the parent/child tid bookkeeping) are
 * honoured so futex-based synchronisation at least has a real tid to aim at.
 */
#define CLONE_FILES          0x00000400
#define CLONE_VM             0x00000100
#define CLONE_VFORK          0x00004000
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00040000
#define CLONE_PARENT_SETTID  0x00080000
#define CLONE_CHILD_CLEARTID 0x00100000
#define CLONE_CHILD_SETTID   0x00200000

/* Release the parent parked in WAIT_VFORK for this child (CLONE_VFORK's
 * "parent resumes once the child execs or exits" contract).  musl's
 * posix_spawn stages its exec arguments on the parent's own stack while
 * both share one address space, so resuming the parent early corrupts the
 * child's execve path mid-flight -- the reason clang's spawns failed with
 * garbage-path EACCES. */
static void vfork_wake_parent(proc_t *child)
{
    spin_lock_irq(&g_proc_lock);
    if (!child->vfork_parent) {
        spin_unlock_irq(&g_proc_lock);
        return;
    }
    proc_t *pp          = proc_by_pid(child->vfork_parent);
    child->vfork_parent = 0;
    /* Record the completion before looking at the parent: if it has not
     * parked yet, proc_clone() checks this flag under the same lock and
     * skips the sleep; if it has, sched_wake_locked() queues it. */
    child->vfork_done = 1;
    if (pp && pp->state == PROC_BLOCKED && pp->wait_reason == WAIT_VFORK)
        sched_wake_locked(pp);
    spin_unlock_irq(&g_proc_lock);
}

int proc_clone(regs_t *r)
{
    uint64_t  flags       = r->rdi;
    void     *child_stack = (void *)r->rsi;
    int      *parent_tid  = (int *)r->rdx;
    int      *child_tid   = (int *)r->r10;
    uintptr_t tls         = (uintptr_t)r->r8;

    proc_t *parent = g_current;

    proc_t *child = proc_alloc();
    if (!child)
        return -E_NOMEM;

    /*
     * fork() gets a private copy of the address space (no COW, an eager
     * copy -- fork here is almost always followed by execve).  A thread
     * (CLONE_VM) shares it: both tasks keep running on the same page
     * tables, each holding one reference, and the last one out destroys
     * it.  CLONE_VFORK also copies: musl's posix_spawn stages its execve
     * arguments on the parent's stack and relies only on "the child sees
     * the memory as of clone()" -- the frozen-parent contract -- and an
     * eager copy satisfies that while sidestepping the shared-CR3
     * visibility problem that made every clang spawn read an empty path.
     */
    if ((flags & CLONE_VM) && !(flags & CLONE_VFORK))
        child->as = vmm_share(parent->as);
    else
        child->as = vmm_clone(parent->as);
    if (!child->as) {
        slot_release(child);
        return -E_NOMEM;
    }

    /* The child is born into its parent's cgroup; the pids controller may
     * refuse (clone then fails with EAGAIN, exactly as on Linux). */
    if (cg_attach_new(child, parent->cg) < 0) {
        vmm_put(child->as);
        child->as = NULL;
        slot_release(child);
        return -E_AGAIN;
    }

    child->ppid = parent->pid;
    /*
     * A thread joins the parent's thread group, so both report the same
     * getpid(); the leader (pid == tgid) is what the grandparent waits on.
     * Plain fork gives the child a group of its own, which is why the
     * default from proc_alloc already fits and only this flag changes it.
     */
    if (flags & CLONE_THREAD)
        child->tgid = parent->tgid;
    child->pgid        = parent->pgid;
    child->sid         = parent->sid;
    child->sig_ignored = parent->sig_ignored;
    child->sig_mask    = parent->sig_mask;
    memcpy(child->sigact, parent->sigact, sizeof(child->sigact));
    child->brk     = parent->brk;
    child->fs_base = parent->fs_base;
    if (flags & CLONE_SETTLS)
        child->fs_base = tls;
    /* A plain copy inherits the parent's clear_child_tid; clone lets the
     * caller set its own so a thread can be joined via FUTEX_WAIT on it. */
    child->clear_child_tid =
        (flags & CLONE_CHILD_CLEARTID) ? (uintptr_t)child_tid : parent->clear_child_tid;
    strncpy(child->cwd, parent->cwd, GNUOS_PATH_MAX - 1);
    child->session_kr = parent->session_kr;
    child->umask = parent->umask;
    inherit_creds(child, parent);
    /* clone(CLONE_NEW*) 必须真正克隆命名空间（此前这里只走了 inherit_creds
     * 的共享引用，只有 unshare(2) 调用 nsproxy_clone，导致 bwrap 沙箱
     * 与全局共用一张挂载表）。必须放在 inherit_creds 之后，否则会被覆盖。 */
    if (flags & (CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |
                 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET)) {
        int        ns_err = 0;
        nsproxy_t *nsp    = nsproxy_clone(parent->nsproxy, flags, &ns_err);
        if (!nsp) {
            nsproxy_put(child->nsproxy);
            child->nsproxy = NULL;
            vmm_put(child->as);
            child->as = NULL;
            slot_release(child);
            return ns_err ? ns_err : -E_NOMEM;
        }
        nsproxy_put(child->nsproxy);
        child->nsproxy = nsp;
    }
    strncpy(child->name, parent->name, sizeof(child->name) - 1);
    strncpy(child->exe_path, parent->exe_path, sizeof(child->exe_path) - 1);
    child->exe_path[sizeof(child->exe_path) - 1] = '\0';
    memcpy(child->cmdline, parent->cmdline, parent->cmdline_len);
    child->cmdline_len = parent->cmdline_len;
    /* The child's address space is a copy, so the same [start, end) names the
     * same environment block in it. */
    child->env_start   = parent->env_start;
    child->env_end     = parent->env_end;

    if (flags & CLONE_FILES) {
        files_put(child->files); /* discard the fresh empty table */
        child->files = parent->files;
        files_get(child->files);
    } else {
        files_copy(child->files, parent->files);
    }

    /* CLONE_PARENT_SETTID is written into the *parent's* address space, and
     * it happens immediately; CLONE_CHILD_SETTID is written into the child's
     * once it starts (here, before it is marked runnable). */
    if (flags & CLONE_PARENT_SETTID) {
        int pid = child->pid;
        vmm_copy_to_user(parent->as, (uint64_t)parent_tid, &pid, sizeof pid);
    }
    if (flags & CLONE_CHILD_SETTID) {
        int pid = child->pid;
        vmm_copy_to_user(child->as, (uint64_t)child_tid, &pid, sizeof pid);
    }

    regs_t f = *r;
    f.rax    = 0;
    /* A thread (child_stack != NULL) must run on the stack libc prepared
     * rather than the parent's copied one. */
    if (child_stack)
        f.rsp = (uint64_t)child_stack;
    child->saved_rsp = build_startup_stack(child, &f);
    /* Publish the vfork parent BEFORE the child can run anywhere: with SMP
     * the child may execve and call vfork_wake_parent() on another core the
     * instant proc_make_runnable() drops the lock.  An earlier version set
     * this after make_runnable, so the child's wakeup found 0 and returned
     * while the parent then parked in WAIT_VFORK forever (the boot froze at
     * OpenRC's first posix_spawn, right after ebegin "Mounting /proc"). */
    if (flags & CLONE_VFORK) {
        child->vfork_parent = parent->pid;
        child->vfork_done   = 0;
    }
    proc_make_runnable(child);

    /* vfork: park the caller until the child execs or exits.  The test of
     * vfork_done and the transition to PROC_BLOCKED are under g_proc_lock,
     * and the park goes straight to schedule_locked(): if the child finished
     * before we got here the flag is set and we return; otherwise the wake
     * path cannot enqueue us until the stack switch has settled. */
    if (flags & CLONE_VFORK) {
        spin_lock_irq(&g_proc_lock);
        if (!child->vfork_done) {
            parent->wait_reason = WAIT_VFORK;
            parent->wait_mask   = 0;
            parent->state       = PROC_BLOCKED;
            sched_park_locked(); /* returns with g_proc_lock released */
        } else {
            spin_unlock_irq(&g_proc_lock);
        }
    }

    return child->pid;
}

/* ---- execve ----------------------------------------------------------- */
/*
 * Copy one string into the shared arena and hand back a pointer to it.
 * Returns NULL when the arena is full, which the caller turns into E2BIG.
 */
static char *arena_dup(const char *s)
{
    uint32_t len = (uint32_t)strlen(s) + 1;
    if (g_argused + len > sizeof(g_argbuf))
        return NULL;
    char *dst = g_argbuf + g_argused;
    memcpy(dst, s, len);
    g_argused += len;
    return dst;
}

/*
 * Resolve one level of `#!` interpretation.
 *
 * Returns 1 if `path` was a script and the vectors were rewritten, 0 if it
 * was not a script (leave it alone and let the ELF loader have it), or a
 * negative errno.
 *
 * The parsing rules are Linux's, from fs/binfmt_script.c, and the details
 * matter for compatibility:
 *
 *   - only the first 256 bytes are examined, and a line longer than that with
 *     no newline in it is not a script at all;
 *   - everything after the interpreter path is ONE argument, not a word list.
 *     "#!/bin/sh -eu" passes the single string "-eu"; it does not pass "-e"
 *     and "-u".  Splitting it would break every script that relies on the
 *     single-argument rule, which is most of the ones that use it;
 *   - the original argv[0] is discarded and replaced by the interpreter, and
 *     the script's own path is spliced in as the interpreter's first file
 *     argument.
 *
 * The path we splice in is the already-normalised absolute one rather than
 * the string the caller passed, so the interpreter can still find the script
 * if it happens to chdir() before opening it.
 */
static int resolve_interp(char *pathbuf, char **args, int *argc)
{
    int h = vfs_file_open(pathbuf, O_RDONLY);
    if (h < 0)
        return 0; /* let build_image report the real error */

    char    hdr[257];
    int32_t got = vfs_file_read(h, hdr, sizeof(hdr) - 1);
    vfs_file_unref(h);
    if (got < 2 || hdr[0] != '#' || hdr[1] != '!')
        return 0;
    hdr[got] = 0;

    /* Truncate at the first newline.  No newline in the first 256 bytes means
     * this is not a script header, whatever it looks like. */
    char *nl = hdr;
    while (*nl && *nl != '\n')
        nl++;
    if (*nl != '\n')
        return -E_NOEXEC;
    *nl = 0;

    char *s = hdr + 2;
    while (*s == ' ' || *s == '\t')
        s++;
    if (!*s)
        return -E_NOEXEC; /* "#!" with nothing after it */

    char *interp = s;
    while (*s && *s != ' ' && *s != '\t')
        s++;
    char *optarg = NULL;
    if (*s) {
        *s++ = 0;
        while (*s == ' ' || *s == '\t')
            s++;
        if (*s) {
            optarg = s;
            /* Strip trailing whitespace so "#!/bin/sh -e   " does not pass an
             * argument with three spaces glued to the end of it. */
            char *e = optarg + strlen(optarg);
            while (e > optarg && (e[-1] == ' ' || e[-1] == '\t'))
                *--e = 0;
        }
    }

    int extra = optarg ? 2 : 1;
    if (*argc + extra > MAX_ARGS)
        return -E_2BIG;

    char *interp_c = arena_dup(interp);
    char *optarg_c = optarg ? arena_dup(optarg) : NULL;
    char *script_c = arena_dup(pathbuf);
    if (!interp_c || !script_c || (optarg && !optarg_c))
        return -E_2BIG;

    /* Shift the caller's arguments up, dropping the old argv[0], and write
     * the new head of the vector underneath them. */
    for (int i = *argc - 1; i >= 1; i--)
        args[i + extra] = args[i];
    args[0] = interp_c;
    if (optarg_c) {
        args[1] = optarg_c;
        args[2] = script_c;
    } else {
        args[1] = script_c;
    }
    *argc += extra;

    strncpy(pathbuf, interp_c, GNUOS_PATH_MAX - 1);
    pathbuf[GNUOS_PATH_MAX - 1] = 0;
    return 1;
}

int proc_execve(const char *path, char *const argv[], char *const envp[], regs_t *r)
{
    proc_t *p = g_current;

    /*
     * Copy both vectors out of the old address space before we throw it
     * away; the strings live in the caller's memory and every pointer in
     * them dies with it.  argv and envp share one arena, so a program with a
     * huge environment has correspondingly less room for arguments -- which
     * is exactly how Linux's ARG_MAX behaves too.
     */
    g_argused = 0;

    int argc = 0;
    while (argc < MAX_ARGS && argv && argv[argc]) {
        char *c = arena_dup(argv[argc]);
        if (!c)
            return -E_2BIG;
        g_args[argc++] = c;
    }
    if (argc == 0) {
        char *c = arena_dup(path);
        if (!c)
            return -E_2BIG;
        g_args[argc++] = c;
    }

    int envc = 0;
    while (envc < MAX_ENVS && envp && envp[envc]) {
        char *c = arena_dup(envp[envc]);
        if (!c)
            return -E_2BIG;
        g_envs[envc++] = c;
    }
    g_args[argc] = NULL;
    g_envs[envc] = NULL;

    char pathbuf[GNUOS_PATH_MAX];
    strncpy(pathbuf, path, sizeof(pathbuf) - 1);
    pathbuf[sizeof(pathbuf) - 1] = 0;

    /*
     * The execute bit is checked against the file the caller named, before
     * any `#!` chasing: a script the user may not execute stays unexecutable
     * however friendly its interpreter is.  The same lookup hands us the
     * setuid/setgid bits, which are only honoured for a real ELF -- setuid on
     * a script is a well-known way to hand out a root shell by accident, and
     * Linux has ignored it for thirty years.
     */
    uint32_t f_uid = 0, f_gid = 0, f_mode = 0;
    int      f_dir = 0;
    {
        int r2 = vfs_owner(pathbuf, &f_uid, &f_gid, &f_mode, &f_dir, 1);
        if (r2 < 0) {
            /* Transient deep-path ENOENT trap: log only when a re-probe finds
             * the file (it exists, the first lookup transiently failed), not
             * for genuine misses such as OpenRC's normal PATH probing. */
            uint32_t ru, rg, rm;
            int      rd2;
            if (vfs_owner(pathbuf, &ru, &rg, &rm, &rd2, 1) == 0) {
                dbg_puts("EXEC-OWNER-FAIL(transient) path=");
                dbg_puts(pathbuf);
                dbg_puts("\r\n");
            }
            return r2;
        }
        if (f_dir)
            return -E_ACCES;
        if (!proc_permitted(f_mode, f_uid, f_gid, 1, 0))
            return -E_ACCES;
    }

    /* Chase `#!` lines until we reach something the ELF loader can take. */
    int interp_used = 0;
    for (int depth = 0;; depth++) {
        if (depth >= EXEC_INTERP_MAX)
            return -E_LOOP;
        int got = resolve_interp(pathbuf, g_args, &argc);
        if (got < 0)
            return got;
        if (got == 0)
            break;
        interp_used  = 1;
        g_args[argc] = NULL;
    }

    addrspace_t *as;
    uint64_t     entry, sp;
    uint64_t     env_lo = 0, env_hi = 0;
    int          rc = build_image(pathbuf, g_args, argc, g_envs, envc, &as, &entry, &sp,
                                  &env_lo, &env_hi);
    if (rc < 0)
        return rc;

    /*
     * execve() in a multithreaded process de-threads it: every other
     * member is sentenced to die (it is still holding the old address
     * space, which is about to be torn down), and the calling thread
     * becomes the group leader, exactly as Linux does.
     */
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = &g_procs[i];
        if (q->state == PROC_UNUSED || q == p || q->tgid != p->tgid)
            continue;
        q->group_dying = 1;
        if (q->state == PROC_BLOCKED)
            sched_wake(q);
    }
    if (p->pid != p->tgid)
        p->pid = p->tgid;

    /* Shared-memory segments attached in the old image are detached while
     * p->as still names that image (the detach unmaps inside it); the
     * address space swap below then hands the old space to the dying
     * threads.  SEM_UNDO adjustments are kept across exec, as on Linux. */
    sysv_exec_reset(p);

    /* Past this point the old image is gone and there is no way back. */
    addrspace_t *old = p->as;
    p->as            = as;
    vmm_switch(as);
    /* The dying threads still hold references to `old`; the last of them
     * to exit tears it down. */
    vmm_put(old);

    /*
     * Only now do the close-on-exec descriptors actually close.  Doing it
     * any earlier would be a bug: an exec that fails (missing file, bad
     * ELF) must leave the caller exactly as it was, and a shell that has
     * already closed the pipe it was about to report the error down has no
     * way to complain.
     */
    if (p->files) {
        for (int i = 0; i < PROC_MAX_FD; i++) {
            if ((p->files->fd_cloexec & (1ULL << i)) && p->files->fds[i] >= 0) {
                vfs_file_unref(p->files->fds[i]);
                p->files->fds[i] = -1;
            }
        }
        p->files->fd_cloexec = 0;
    }

    /* Record what we are running now, for /proc/[pid]/cmdline and ps, and
     * where the environment this image was exec'd with landed in the new
     * stack, for /proc/[pid]/environ. */
    proc_set_cmdline(p, g_args, argc);
    p->env_start = env_lo;
    p->env_end   = env_hi;

    /* A fresh image gets a fresh break and no TLS/mappings of its own. */
    p->brk             = USER_BRK_BASE;
    p->fs_base         = 0;
    p->clear_child_tid = 0;
    /* execve starts a fresh program image, so drop the old address space's
     * mmap records; the page tables are rebuilt for the new binary. */
    if (p->as)
        p->as->nmmaps = 0;

    /*
     * Every caught signal goes back to its default action.  This is not a
     * nicety: a handler address points into the image we just destroyed, so
     * letting one survive means the next signal jumps into whatever the new
     * program happens to have at that address.  Blocked and ignored sets do
     * carry over, which is what POSIX says and what lets a shell hand a child
     * an inherited SIG_IGN.
     */
    memset(p->sigact, 0, sizeof(p->sigact));

    const char *base = pathbuf;
    for (const char *c = pathbuf; *c; c++)
        if (*c == '/')
            base = c + 1;
    strncpy(p->name, base, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = 0;

    /* Rewrite the trap frame in place: when the syscall returns, it returns
     * into the new program instead of the old one. */
    make_user_frame(r, entry, sp);

    /*
     * Apply setuid/setgid only when we ran an ELF directly (no `#!` involved):
     * the owner of the binary becomes the effective, and saved, id.  A setuid
     * program that then drops privilege can still get it back via the saved
     * id, which is the whole point of having one.
     *
     * A nosuid mount suppresses both bits: the image runs with the caller's
     * ids.  pathbuf is still the ELF's own path here (no interpreter chase
     * happened), so it names the mount that actually holds the binary.
     */
    if (!interp_used) {
        int nosuid = vfs_path_is_nosuid(pathbuf);
        int suid   = !nosuid && (f_mode & S_ISUID) != 0;
        int sgid   = !nosuid && (f_mode & S_ISGID) != 0;
        if (suid) {
            p->euid = f_uid;
            p->suid = f_uid;
        }
        if (sgid) {
            p->egid = f_gid;
            p->sgid = f_gid;
        }
        /* Linux keeps the filesystem ids in step with the effective ids on
         * exec; a setuid binary must not inherit the caller's fsuid. */
        p->fsuid = p->euid;
        p->fsgid = p->egid;
    }

    /* /proc/self/exe: apk.static re-execs itself through it, so the path
     * of the loaded image (after #! chasing) is what the link shows. */
    strncpy(p->exe_path, pathbuf, sizeof(p->exe_path) - 1);
    p->exe_path[sizeof(p->exe_path) - 1] = '\0';

    /* vfork: the address space is now private to the new image, so the
     * parked parent may safely resume. */
    vfork_wake_parent(p);
    return 0;
}

/* ---- exit / wait ------------------------------------------------------ */
/*
 * The mechanical half of dying, shared by every exit path: close the
 * descriptors, clear the tid word pthread_join() waits on, and drop the
 * address-space reference.  `self` says whether `p` is the currently
 * running task -- when it is not (the group leader being closed out by a
 * dying sibling), the tid word belongs to somebody else's join and must be
 * left alone, and we cannot switch away from an address space that is not
 * the one we are standing on.
 */
static void proc_notify_parent(proc_t *p);

static void proc_teardown(proc_t *p, int self)
{
    /* Free the seccomp-BPF filter, if any. */
    seccomp_free(p);

    /* Leave the cgroup: the pids controller stops counting the task the
     * moment it stops being schedulable.  (A zombie is reaped later but is
     * no longer a living task either way.) */
    cg_detach(p);

    /* System V IPC bookkeeping: roll back SEM_UNDO adjustments and detach
     * shared-memory segments while p->as still names the address space the
     * segments are mapped into (vmm_put below may destroy it). */
    sysv_exit(p);

    /* Namespace references die with the task: every fork()ed proc holds one
     * ref on its nsproxy (inherit_creds), released exactly here. */
    nsproxy_put(p->nsproxy);
    p->nsproxy = NULL;

    if (p->files) {
        files_put(p->files);
        p->files = NULL;
    }

    /* Futex-based pthread_join relies on the kernel zeroing the thread's
     * tid word when it dies; musl set the address via set_tid_address and
     * waits on it.  Do this before we drop the address space. */
    if (self && p->clear_child_tid && p->as) {
        uint64_t z = 0;
        vmm_copy_to_user(p->as, p->clear_child_tid, &z, 8);
        proc_wake_futex(p->as, p->clear_child_tid);
    }

    if (p->as) {
        /* We are still running on this address space, so step off it first
         * -- but only when the put below actually destroys it.  A thread
         * exiting from a live group keeps the space alive for the others
         * and must keep running on it until the scheduler moves us away. */
        if (self && p->as->refs <= 1)
            vmm_switch_kernel();
        vmm_put(p->as);
        p->as = NULL;
    }

    /* Orphans are adopted by init, which is the only process guaranteed to
     * still be around to reap them.  Members of our own thread group are
     * not orphans -- they are dying with us -- so leave them alone. */
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state != PROC_UNUSED && g_procs[i].ppid == p->pid &&
            g_procs[i].tgid != p->tgid) {
            g_procs[i].ppid = 1;
            /* 已是僵尸的孤儿改由 init 收养后必须通知 init 收割，否则 init
             * 不知道它们存在，僵尸进程槽会永久堆积直到 MAX_PROCS 耗尽。 */
            if (g_procs[i].state == PROC_ZOMBIE && g_procs[i].pid == g_procs[i].tgid)
                proc_notify_parent(&g_procs[i]);
        }
    }
}

/* Called by the scheduler once the task that was switched out is off the
 * CPU, for a non-leader thread zombie.  A dead thread has no parent wait to
 * keep its slot alive (waitpid only reports group leaders), so freeing it
 * here is what stops a thread-heavy process from exhausting the fixed
 * process table.  The leader's zombie must stay for its parent's wait(). */
void proc_reap_dead_thread(proc_t *p)
{
    if (!p || p->state != PROC_ZOMBIE || p->pid == p->tgid)
        return;
    slot_release(p);
}

/* Wake the parent up and let it reap the group's zombie. */
static void proc_notify_parent(proc_t *p)
{
    proc_t *parent = proc_by_pid(p->ppid);
    if (parent) {
        proc_signal(parent, SIGCHLD);
        if (parent->state == PROC_BLOCKED && parent->wait_reason == WAIT_CHILD)
            sched_wake(parent);
    }
    /* pidfd 的 poll 复用 WAIT_PIPE 通道：子进程退出时唤醒所有在 ppoll 中
     * 监听 pidfd 的任务（多唤一次管道 sleeper 只造成一次无害的重扫）。 */
    sched_wake_reason(WAIT_PIPE);
}

/*
 * One thread of a group is going away and the group lives on.  Its zombie
 * stays parked until the group leader is reaped, which is the one moment
 * everything the thread owned is known to be unreachable; proc_waitpid()
 * sweeps it up then.
 */
void proc_exit(int status)
{
    proc_t *p = g_current;

    /* The group leader exiting is a whole-group exit: the process the
     * parent waits for is going away, so its threads have to go too. */
    if (p->pid == p->tgid) {
        proc_exit_group(status);
        /* not reached */
    }

    proc_teardown(p, 1);

    /* vfork: a child that dies without execing (posix_spawn failure path)
     * must still release its parked parent. */
    vfork_wake_parent(p);

    p->exit_status = status;
    p->state       = PROC_ZOMBIE;

    sched_yield();
    panic("proc_exit: scheduled a zombie");
}

/*
 * Tear the whole thread group down.  Whoever called it -- leader or any
 * thread -- has already decided the process is over; every other member is
 * sentenced to die and woken if it was sleeping, so it exits on its way
 * back to user mode.  The leader becomes the one zombie the parent waits
 * on, carrying the exit status; the rest are swept at reap time.
 */
void proc_exit_group(int status)
{
    proc_t *p      = g_current;
    proc_t *leader = (p->pid == p->tgid) ? p : proc_by_pid(p->tgid);

    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = &g_procs[i];
        if (q->state == PROC_UNUSED || q->tgid != p->tgid)
            continue;
        q->group_dying = 1;
        if (q != p && q->state == PROC_BLOCKED)
            sched_wake(q); /* READY ones die when next scheduled */
    }

    /*
     * If the caller is not the leader, the leader will never run again and
     * its share of the group's resources has to be released here, on its
     * behalf.  Do that before our own teardown: both hold a reference to
     * the same address space, and our own put may be the one that destroys
     * it -- which must not happen while we are still running on it.
     */
    if (leader != p) {
        /* The leader will never run again; if it is sitting in the run
         * queue, take it out before zombifying it. */
        spin_lock_irq(&g_proc_lock);
        rq_remove(leader);
        spin_unlock_irq(&g_proc_lock);
        proc_teardown(leader, 0);
        leader->exit_status = status;
        leader->term_sig    = p->term_sig;
        leader->state       = PROC_ZOMBIE;
    }

    proc_teardown(p, 1);

    if (leader == p) {
        p->exit_status = status;
        p->state       = PROC_ZOMBIE;
        proc_notify_parent(p);
    } else {
        /* A thread zombie like any other; swept when the leader is reaped. */
        p->exit_status = status;
        p->state       = PROC_ZOMBIE;
    }

    /* A CLONE_VFORK child is normally a single-threaded process and its
     * exit takes this path (proc_exit() bounces leaders here), so the
     * parked parent has to be released on this side too -- previously only
     * the execve() path woke it, and a child that exited without execing
     * (posix_spawn's exec-failure _exit(127)) left the parent asleep
     * forever. */
    vfork_wake_parent(leader);

    sched_yield();
    panic("proc_exit_group: scheduled a zombie");
}

/*
 * Wake every process blocked in futex(WAIT) on `addr` inside `as`.  Two
 * processes in different address spaces can wait on the same virtual
 * address (their pages differ), so the key is the pair.  The caller on
 * another CPU may publish the changed word and enter WAKE while this
 * task is still parking, so both the waiter's check/park (sys_futex) and
 * this scan must run under g_proc_lock: the waiter rechecks the word
 * under the lock and the waker cannot miss a sleeper that has already
 * passed its check.
 */
/* ---- futex_waitv(449) multi-key wait -----------------------------------
 * A waitv sleeper parks on several words at once and must be released by a
 * wake on ANY of them.  The set lives beside the process table (not in
 * proc_t, whose layout the FPU save area constrains) and is disarmed the
 * moment one of the words matches. */
typedef struct {
    uint64_t uaddr, key;
    int      shared;
} wv_ent_t;
typedef struct {
    wv_ent_t *v;
    uint32_t  n;
} futex_waitv_t;
static futex_waitv_t g_futex_waitv[MAX_PROCS];

int proc_futex_waitv_arm(const uint64_t *uaddr, uint32_t n)
{
    proc_t *p   = proc_current();
    int     idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS || !n || n > 128)
        return -E_INVAL;

    wv_ent_t *v = kmalloc(sizeof(wv_ent_t) * n);
    if (!v)
        return -E_NOMEM;
    for (uint32_t i = 0; i < n; i++) {
        v[i].uaddr  = uaddr[i];
        v[i].shared = p->as ? vmm_page_shared(p->as, uaddr[i]) : 0;
        v[i].key    = v[i].shared ? vmm_resolve(p->as, uaddr[i]) : 0;
    }
    g_futex_waitv[idx].v = v;
    g_futex_waitv[idx].n = n;
    return 0;
}

void proc_futex_waitv_disarm(void)
{
    proc_t *p   = proc_current();
    int     idx = (int)(p - g_procs);
    if (idx < 0 || idx >= MAX_PROCS)
        return;
    if (g_futex_waitv[idx].v)
        kfree(g_futex_waitv[idx].v);
    g_futex_waitv[idx].v = NULL;
    g_futex_waitv[idx].n = 0;
}

/* Called from proc_wake_futex: does this sleeper's waitv set contain the
 * word being woken? */
static int proc_futex_waitv_matches(int slot, addrspace_t *as, uint64_t addr, int shared,
                                    uint64_t key)
{
    futex_waitv_t *s = &g_futex_waitv[slot];
    if (!s->v || !s->n)
        return 0;
    proc_t *q = &g_procs[slot];
    for (uint32_t k = 0; k < s->n; k++) {
        if (shared ? (s->v[k].shared && s->v[k].key == key)
                   : (!s->v[k].shared && q->as == as && s->v[k].uaddr == addr))
            return 1;
    }
    return 0;
}

int proc_wake_futex_n(addrspace_t *as, uint64_t addr, int nr_wake)
{
    /* Wake waiters by the same rule they slept under: a word on a shared
     * page (POSIX named semaphore) matches on physical address, so a wake
     * in one address space finds waiters parked in others that map the
     * same frame.  nr_wake < 0 wakes every match (the historical over-wake);
     * >= 0 stops after that many, exactly like Linux futex_wake's
     * "if (++ret >= nr_wake) break" -- over-waking a WAKE(word,1) is what
     * multiplies futex churn by the waiter count on a busy desktop. */
    int      shared = as ? vmm_page_shared(as, addr) : 0;
    uint64_t key    = shared ? vmm_resolve(as, addr) : 0;
    int      n      = 0;
    spin_lock_irq(&g_proc_lock);
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = &g_procs[i];
        if (q->state != PROC_BLOCKED || q->wait_reason != WAIT_FUTEX)
            continue;
        int match = shared ? (q->futex_shared && q->futex_key == key)
                           : (!q->futex_shared && q->as == as && q->futex_addr == addr);
        if (!match && proc_futex_waitv_matches(i, as, addr, shared, key)) {
            if (g_futex_waitv[i].v)
                kfree(g_futex_waitv[i].v);
            g_futex_waitv[i].v = NULL;
            g_futex_waitv[i].n = 0;
            match              = 1;
        }
        if (match) {
            sched_wake_locked(q);
            n++;
            if (nr_wake >= 0 && n >= nr_wake)
                break;
        }
    }
    spin_unlock_irq(&g_proc_lock);
    return n;
}

int proc_wake_futex(addrspace_t *as, uint64_t addr)
{
    return proc_wake_futex_n(as, addr, -1);
}

int proc_waitpid_ex(int pid, int *status, int options, int nowait)
{
    proc_t *p = g_current;

    for (;;) {
        int have_child = 0;

        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *c = &g_procs[i];
            if (c->state == PROC_UNUSED || c->ppid != p->pid)
                continue;
            if (pid > 0 && c->pid != pid)
                continue;
            /* A thread is never waited for on its own: it is reaped with
             * its group leader, and waitpid(-1) must not mistake one for a
             * child process. */
            if (c->pid != c->tgid)
                continue;
            have_child = 1;

            if (c->state == PROC_ZOMBIE) {
                int cpid = c->pid;
                if (status)
                    *status = c->term_sig ? (c->term_sig & 0x7F) : ((c->exit_status & 0xFF) << 8);
                if (nowait)
                    return cpid;
                slot_release(c);
                /* Reaping the leader reaps the whole group: every thread
                 * zombie of it is unreachable now and its slot is freed
                 * here, the one place that knows it is safe. */
                for (int j = 0; j < MAX_PROCS; j++) {
                    if (g_procs[j].state == PROC_ZOMBIE && g_procs[j].tgid == cpid &&
                        &g_procs[j] != c)
                        slot_release(&g_procs[j]);
                }
                return cpid;
            }

            /* A ptrace stop is reported to the tracer unconditionally:
             * waitpid needs no WUNTRACED to see it, exactly like Linux.
             * The tracee is PROC_BLOCKED in ptrace_stop(), so it is the
             * ptrace_stopped marker -- not a PROC_STOPPED state -- that
             * identifies the stop. */
            if (c->traced && c->ptrace_stopped && !c->reported) {
                c->reported = 1;
                if (status)
                    *status = 0x7F | ((c->stop_sig & 0xFF) << 8);
                return c->pid;
            }

            /* WUNTRACED is how a shell learns that a job it started has been
             * suspended rather than having finished. */
            if ((options & WUNTRACED) && c->state == PROC_STOPPED && !c->reported) {
                c->reported = 1;
                if (status)
                    *status = 0x7F | ((c->stop_sig & 0xFF) << 8);
                return c->pid;
            }
        }

        if (!have_child)
            return -E_CHILD;
        if (options & WNOHANG)
            return 0;

        p->wait_pid    = pid;
        p->wait_reason = WAIT_CHILD;
        sched_block(WAIT_CHILD);

        /*
         * A signal can break the sleep without a child having exited.
         * SIGCHLD is the exception, and it has to be: it is almost always
         * the very wakeup we were waiting for, so returning EINTR here
         * would mean wait() never once succeeded on a process that
         * installed a SIGCHLD handler.  Loop round and reap instead; the
         * handler still runs on the way back to user mode, and if nothing
         * turned out to be collectable we simply block again.
         */
        if (proc_pending_signals(p) & ~SIGMASK(SIGCHLD))
            return -E_INTR;
    }
}

int proc_waitpid(int pid, int *status, int options)
{
    return proc_waitpid_ex(pid, status, options, 0);
}

/* ---- signals ---------------------------------------------------------- */
/* Default disposition of each signal. */
static int sig_is_stop(int s)
{
    return s == SIGSTOP || s == SIGTSTP || s == SIGTTIN || s == SIGTTOU;
}

static int sig_is_ignored_by_default(int s)
{
    return s == SIGCHLD;
}

/*
 * Signals that must never abort a blocking system call.  SIGCONT is here
 * because by the time anyone inspects the pending set the process has
 * already been resumed -- the wakeup was the whole point of the signal, and
 * there is nothing further to report.
 */
#define SIG_NOINTR (SIGMASK(SIGCONT))

/*
 * Does delivering this signal actually do anything?  A signal whose default
 * action is "ignore" and for which no handler is installed is dropped on the
 * way back to user mode, so letting it break a blocking call would hand the
 * caller an EINTR with nothing behind it: the program restarts the call,
 * finds the world unchanged, and the only trace is a mysterious short read.
 * Once a handler exists the signal does have an effect and POSIX wants the
 * call interrupted so that handler can run -- which is exactly what a shell
 * relies on to reap background jobs while sitting in read().
 */
static int sig_has_effect(const proc_t *p, int s)
{
    if (!sig_is_ignored_by_default(s))
        return 1;
    /* 0 is SIG_DFL and 1 is SIG_IGN; anything else is a real handler. */
    return p->sigact[s].handler > 1;
}

uint64_t proc_pending_signals(const proc_t *p)
{
    if (!p)
        return 0;
    /* A blocked signal must not break a sleeper out of its call: nobody is
     * going to deliver it on the way back, so the caller would just return
     * EINTR, be restarted, and hit the same still-pending bit forever. */
    uint64_t s = p->sig_pending & ~p->sig_ignored & ~p->sig_mask & ~SIG_NOINTR;

    for (int sig = 1; sig < NSIG; sig++)
        if ((s & SIGMASK(sig)) && !sig_has_effect(p, sig))
            s &= ~SIGMASK(sig);

    return s;
}

int proc_signal_blocked(const proc_t *p, int sig)
{
    if (!p || sig <= 0 || sig >= NSIG)
        return 0;
    return ((p->sig_ignored | p->sig_mask) & SIGMASK(sig)) != 0;
}

int proc_signal(proc_t *p, int sig)
{
    if (!p || sig <= 0 || sig >= NSIG || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE)
        return -E_INVAL;

    /* SIGCONT resumes immediately, before anyone looks at the pending set:
     * a stopped process is not running and would never get around to it. */
    if (sig == SIGCONT) {
        p->sig_pending &=
            ~(SIGMASK(SIGSTOP) | SIGMASK(SIGTSTP) | SIGMASK(SIGTTIN) | SIGMASK(SIGTTOU));
        if (p->state == PROC_STOPPED) {
            /* A ptrace stop is not a job-control stop: SIGCONT must not
             * unpark it -- only PTRACE_CONT/SYSCALL/DETACH can. */
            if (p->traced && p->ptrace_stopped)
                return 0;
            p->reported = 0;
            /* A stopped process is not queued; put it back with a fresh
             * slice, exactly like a wake. */
            spin_lock_irq(&g_proc_lock);
            enqueue_fresh(p);
            spin_unlock_irq(&g_proc_lock);
        }
        return 0;
    }

    /* An ignored signal is discarded outright rather than queued: leaving it
     * pending would mean a later signal(sig, SIG_DFL) suddenly delivered a
     * signal that was sent while the process was not listening. */
    if (p->sig_ignored & SIGMASK(sig))
        return 0;

    if (sig_is_stop(sig))
        p->sig_pending &= ~SIGMASK(SIGCONT);

    p->sig_pending |= SIGMASK(sig);

    /* Wake a sleeper so it can notice; SIGKILL/SIGSTOP even overrule a
     * stopped state. */
    if (p->state == PROC_BLOCKED)
        sched_wake(p);
    else if (p->state == PROC_STOPPED && sig == SIGKILL) {
        spin_lock_irq(&g_proc_lock);
        enqueue_fresh(p);
        spin_unlock_irq(&g_proc_lock);
    }

    return 0;
}

/* Force-deliver a synchronous fault signal (Linux force_sig semantics).
 * A CPU exception in ring 3 cannot be retried: if SIGSEGV is ignored or
 * blocked, or a caught handler itself faults, the plain signal path returns
 * to the same instruction and the CPU faults again forever.  Reset the
 * disposition to default, unblock it, queue it, and deliver it right here. */
void proc_force_fault_signal(proc_t *p, int sig, regs_t *r)
{
    if (!p || sig <= 0 || sig >= NSIG)
        return;

    p->sig_ignored &= ~SIGMASK(sig);
    p->sig_mask &= ~SIGMASK(sig);
    p->sigact[sig].handler  = SIG_DFL;
    p->sigact[sig].flags    = 0;
    p->sigact[sig].restorer = 0;
    p->sigact[sig].mask     = 0;

    /* Bypass proc_signal()'s "ignored -> discard" short circuit and put the
     * bit straight into the pending set so the check below cannot miss it. */
    p->sig_pending |= SIGMASK(sig);
    if (p->state == PROC_BLOCKED)
        sched_wake(p);
    proc_check_signals(r);
}

int proc_signal_group(int pgid, int sig)
{
    int n = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = &g_procs[i];
        if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE)
            continue;
        if (p->pgid != pgid)
            continue;
        proc_signal(p, sig);
        n++;
    }
    return n;
}

static void stop_current(int sig)
{
    proc_t *p = g_current;

    p->sig_pending &= ~SIGMASK(sig);
    p->state    = PROC_STOPPED;
    p->stop_sig = sig;
    p->reported = 0;

    proc_t *parent = proc_by_pid(p->ppid);
    if (parent) {
        proc_signal(parent, SIGCHLD);
        if (parent->state == PROC_BLOCKED && parent->wait_reason == WAIT_CHILD)
            sched_wake(parent);
    }

    dbg_puts("PROC: pid ");
    dbg_puts_dec((uint32_t)p->pid);
    dbg_puts(" stopped\r\n");

    sched_yield();
}

/*
 * Called on the way back to user mode.  Each pending signal resolves either
 * to a user handler -- see signal.c for the frame that gets built -- or to
 * its default action: terminate, stop, or nothing at all.
 */
void proc_check_signals(regs_t *r)
{
    proc_t *p = g_current;
    if (!p)
        return;

    /* Only act when returning to ring 3; a signal taken in the middle of
     * kernel work would leave the kernel's own state inconsistent. */
    if ((r->cs & 3) != 3)
        return;

    /*
     * A dying thread (exit_group / exec killed it while it was parked in a
     * syscall or preempted) must not resume user code -- its stack may be
     * gone.  Turn it into its zombie here, on the way out.
     */
    if (p->group_dying) {
        p->exit_status = 0;
        proc_exit(0);
        /* not reached */
    }

    for (;;) {
        uint64_t deliverable = p->sig_pending & ~p->sig_ignored & ~p->sig_mask;
        if (!deliverable)
            return;

        int sig = 0;
        for (int s = 1; s < NSIG; s++) {
            if (deliverable & SIGMASK(s)) {
                sig = s;
                break;
            }
        }
        if (!sig)
            return;

        p->sig_pending &= ~SIGMASK(sig);

        /*
         * A traced process stops for its tracer before the signal is
         * disposed of: the stop reports `sig` to the tracer's waitpid(),
         * and the signal the tracer hands back with PTRACE_CONT is what
         * actually gets delivered.  SIGKILL is the one exception -- Linux
         * never lets the tracer veto that either.
         */
        if (p->traced && sig != SIGKILL) {
            ptrace_signal_stop(p, r, sig);
            continue;
        }

        /*
         * A caught signal, and the only case that leaves this function early:
         * the trap frame now points at the handler, so there is no "rest of
         * the return path" left to deliver a second signal on.  Anything else
         * still pending gets its turn when the handler's rt_sigreturn comes
         * back through here.
         */
        uint64_t h = p->sigact[sig].handler;
        if (h != SIG_DFL && h != SIG_IGN && sig != SIGKILL && sig != SIGSTOP) {
            if (signal_deliver(p, sig, r) == 0)
                return;
            /* Nowhere writable in the user address space to put the frame.
             * There is no way to tell the process about the signal, so it
             * dies of the attempt -- which is what Linux does too.  Name the
             * signal and the RSP it was taken at: those two numbers are what
             * says whether the stack was misplaced or the frame too big. */
            dbg_puts("PROC: pid ");
            dbg_puts_dec((uint32_t)p->pid);
            dbg_puts(" has no stack for a signal frame (sig=");
            dbg_puts_dec((uint32_t)sig);
            dbg_puts(" rsp=");
            dbg_puts_hex(r->rsp);
            dbg_puts(")\r\n");
            p->term_sig = SIGSEGV;
            proc_exit_group(0);
        }

        if (sig_is_ignored_by_default(sig) || sig == SIGCONT)
            continue;

        if (sig_is_stop(sig)) {
            stop_current(sig);
            continue; /* resumed by SIGCONT; look again */
        }

        dbg_puts("PROC: pid ");
        dbg_puts_dec((uint32_t)p->pid);
        dbg_puts(" killed by signal ");
        dbg_puts_dec((uint32_t)sig);
        dbg_puts("\r\n");
        p->term_sig = sig;
        /* A fatal signal kills the whole group, not just the thread that
         * happened to be running when it landed -- that is the difference
         * between pthreads working and a worker thread's SIGSEGV leaving a
         * half-dead process behind. */
        proc_exit_group(0);
    }
}

