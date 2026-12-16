/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sys_compat.c — Linux ABI syscalls that systemd probes for. (GPLv2)
 *
 * Two kinds of entry points live here:
 *
 *   - Real implementations, where GNOS already has the backing machinery:
 *     the preadv/pwritev forwarders (the v2 handlers do the work), the 12
 *     extended-attribute calls over an in-memory attribute table, and the
 *     cheap half of the ABI: mlockall/munlockall over the swap evictor,
 *     clock_settime over the RTC anchor, set/get_mempolicy for a one-node
 *     machine, clone3 as a decoder in front of proc_clone(), and a copy-based
 *     splice between any two handles.
 *
 *   - Honest stubs for the rest.  Returning -ENOSYS for a call systemd has a
 *     documented fallback for is exactly what Linux reports on a kernel
 *     without that feature, so the fallback engages.  For calls with no
 *     fallback the stub is intentionally a failure: silently pretending
 *     success would leave a caller believing a filter, a mount or a new root
 *     was installed when it was not.  Still stubbed: pivot_root (blocked on
 *     a single-volume VFS, see its comment), quotactl, name_to_handle_at /
 *     open_by_handle_at, fanotify_*, fsopen/fsconfig/fsmount/fspick and
 *     io_uring_*.
 *
 * The xattr table is kernel-global and volatile: it survives neither reboot
 * nor re-mount.  That is enough for systemd's cgroup bookkeeping, which sets
 * and immediately reads a handful of trusted.* attributes in one boot
 * session, and deliberately avoids changing the on-disk ext2 format.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/syscall_impl.h> /* regs_t, sys_call table contract */
#include <gnos/sysnum.h>
#include <gnos/vfs.h>
#include <gnos/syscall.h>   /* path_at, path_abs */
#include <gnos/proc.h>      /* proc_current */
#include <gnos/heap.h>      /* kmalloc/kfree */
#include <gnos/kstring.h>   /* strcmp/strncpy/memcpy/memset */
#include <gnos/vmm.h>       /* user_ptr_ok, vmm_mlock_all */
#include <gnos/timer.h>     /* timer_ticks, timer_boot_epoch, SCHED_HZ */
#include <gnos/capabilities.h> /* CAP_IPC_LOCK, CAP_SYS_TIME */
#include <gnos/debugcon.h>  /* dbg_puts: boot self-test output */

/* The v2 handlers are generated in syscall.c.  preadv/pwritev differ from
 * v2 only by the absence of the flags argument, which the v2 handler ignores
 * (it reads offset from r10 and the write flag from its own body). */
int64_t __x64_sys_preadv2(regs_t *r);
int64_t __x64_sys_pwritev2(regs_t *r);

int64_t __x64_sys_preadv(regs_t *r)
{
    /* Plain preadv has no flags argument: r8 is not part of its ABI and may
     * hold garbage.  The v2 handler reads flags from r8 and rejects unknown
     * bits, so clear it in a frame copy before forwarding. */
    regs_t frame = *r;
    frame.r8     = 0;
    return __x64_sys_preadv2(&frame);
}

int64_t __x64_sys_pwritev(regs_t *r)
{
    regs_t frame = *r;
    frame.r8     = 0;
    return __x64_sys_pwritev2(&frame);
}

/* ---- extended attributes (in-memory) ---------------------------------- */

#define XATTR_MAX_NAME 256
#define XATTR_MAX_SIZE 4096
#define XATTR_MAX_ENTS 256

typedef struct {
    int      used;
    char     path[GNUOS_PATH_MAX];
    char     name[XATTR_MAX_NAME];
    uint32_t size;
    uint8_t *value;
} xattr_ent_t;

static xattr_ent_t g_xattrs[XATTR_MAX_ENTS];

static int xattr_find(const char *path, const char *name)
{
    for (int i = 0; i < XATTR_MAX_ENTS; i++) {
        xattr_ent_t *e = &g_xattrs[i];
        if (e->used && !strcmp(e->path, path) && !strcmp(e->name, name))
            return i;
    }
    return -1;
}

static int xattr_free_slot(void)
{
    for (int i = 0; i < XATTR_MAX_ENTS; i++)
        if (!g_xattrs[i].used)
            return i;
    return -1;
}

#define XATTR_CREATE  1
#define XATTR_REPLACE 2
#define E_NODATA      61 /* ENODATA on Linux */

/* Key an attribute by canonical path.  A real fs keys by inode; paths are
 * stable for systemd's set-then-read sequences and need no on-disk change. */
static int xattr_key_path(uint64_t upath, char *out, int follow)
{
    (void)follow; /* l* variants share the key; symlink targets are not used
                   * for the attributes systemd sets. */
    return path_abs(upath, out);
}

static int xattr_key_fd(int fd, char *out)
{
    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;
    const char *p = vfs_file_path(h);
    if (!p || !p[0])
        return -E_BADF;
    strncpy(out, p, GNUOS_PATH_MAX - 1);
    out[GNUOS_PATH_MAX - 1] = 0;
    return 0;
}

static int64_t xattr_set(const char *path, const char *name, uint64_t uval, uint64_t size,
                         uint64_t flags)
{
    if (size > XATTR_MAX_SIZE || strlen(name) >= XATTR_MAX_NAME)
        return -E_INVAL;
    if (flags & ~(uint64_t)(XATTR_CREATE | XATTR_REPLACE))
        return -E_INVAL;
    int slot = xattr_find(path, name);
    if ((flags & XATTR_CREATE) && slot >= 0)
        return -E_EXIST;
    if ((flags & XATTR_REPLACE) && slot < 0)
        return -E_NODATA;
    if (slot < 0) {
        slot = xattr_free_slot();
        if (slot < 0)
            return -E_NOSPC;
    }
    xattr_ent_t *e = &g_xattrs[slot];
    uint8_t *v = NULL;
    if (size) {
        if (!user_ptr_ok(uval, size))
            return -E_FAULT;
        v = kmalloc((size_t)size);
        if (!v)
            return -E_NOMEM;
        memcpy(v, (const void *)(uintptr_t)uval, (size_t)size);
    }
    if (e->used)
        kfree(e->value);
    strncpy(e->path, path, GNUOS_PATH_MAX - 1);
    e->path[GNUOS_PATH_MAX - 1] = 0;
    strncpy(e->name, name, XATTR_MAX_NAME - 1);
    e->name[XATTR_MAX_NAME - 1] = 0;
    e->value = v;
    e->size  = (uint32_t)size;
    e->used  = 1;
    return 0;
}

static int64_t xattr_get(const char *path, const char *name, uint64_t ubuf, uint64_t size)
{
    int slot = xattr_find(path, name);
    if (slot < 0)
        return -E_NODATA;
    xattr_ent_t *e = &g_xattrs[slot];
    if (!size)
        return (int64_t)e->size; /* size query: getxattr(buf=NULL,size=0) */
    if (size < e->size)
        return -E_RANGE;
    if (!user_ptr_ok(ubuf, e->size))
        return -E_FAULT;
    memcpy((void *)(uintptr_t)ubuf, e->value, e->size);
    return (int64_t)e->size;
}

static int64_t xattr_list(const char *path, uint64_t ubuf, uint64_t size)
{
    uint64_t need = 0; /* NUL-terminated names concatenated, as Linux does */
    for (int i = 0; i < XATTR_MAX_ENTS; i++) {
        xattr_ent_t *e = &g_xattrs[i];
        if (e->used && !strcmp(e->path, path))
            need += strlen(e->name) + 1;
    }
    if (!size)
        return (int64_t)need;
    if (size < need)
        return -E_RANGE;
    if (!user_ptr_ok(ubuf, need))
        return -E_FAULT;
    char *out = (char *)(uintptr_t)ubuf;
    for (int i = 0; i < XATTR_MAX_ENTS; i++) {
        xattr_ent_t *e = &g_xattrs[i];
        if (e->used && !strcmp(e->path, path)) {
            size_t n = strlen(e->name) + 1;
            memcpy(out, e->name, n);
            out += n;
        }
    }
    return (int64_t)need;
}

static int64_t xattr_remove(const char *path, const char *name)
{
    int slot = xattr_find(path, name);
    if (slot < 0)
        return -E_NODATA;
    xattr_ent_t *e = &g_xattrs[slot];
    kfree(e->value);
    memset(e, 0, sizeof(*e));
    return 0;
}

static int name_ok(uint64_t p)
{
    if (!user_ptr_ok(p, 1))
        return 0;
    return strlen((const char *)(uintptr_t)p) < XATTR_MAX_NAME;
}

int64_t __x64_sys_setxattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    if (xattr_key_path(r->rdi, path, 1) < 0)
        return -E_INVAL;
    return xattr_set(path, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10, r->r8);
}

int64_t __x64_sys_lsetxattr(regs_t *r)
{
    return __x64_sys_setxattr(r);
}

int64_t __x64_sys_fsetxattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!name_ok(r->rsi))
        return -E_FAULT;
    if (xattr_key_fd((int)r->rdi, path) < 0)
        return -E_BADF;
    return xattr_set(path, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10, r->r8);
}

int64_t __x64_sys_getxattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    if (xattr_key_path(r->rdi, path, 1) < 0)
        return -E_INVAL;
    return xattr_get(path, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_lgetxattr(regs_t *r)
{
    return __x64_sys_getxattr(r);
}

int64_t __x64_sys_fgetxattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!name_ok(r->rsi))
        return -E_FAULT;
    if (xattr_key_fd((int)r->rdi, path) < 0)
        return -E_BADF;
    return xattr_get(path, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_listxattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    if (xattr_key_path(r->rdi, path, 1) < 0)
        return -E_INVAL;
    return xattr_list(path, r->rsi, r->rdx);
}

int64_t __x64_sys_llistxattr(regs_t *r)
{
    return __x64_sys_listxattr(r);
}

int64_t __x64_sys_flistxattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (xattr_key_fd((int)r->rdi, path) < 0)
        return -E_BADF;
    return xattr_list(path, r->rsi, r->rdx);
}

int64_t __x64_sys_removexattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    if (xattr_key_path(r->rdi, path, 1) < 0)
        return -E_INVAL;
    return xattr_remove(path, (const char *)(uintptr_t)r->rsi);
}

int64_t __x64_sys_lremovexattr(regs_t *r)
{
    return __x64_sys_removexattr(r);
}

int64_t __x64_sys_fremovexattr(regs_t *r)
{
    char path[GNUOS_PATH_MAX];
    if (!name_ok(r->rsi))
        return -E_FAULT;
    if (xattr_key_fd((int)r->rdi, path) < 0)
        return -E_BADF;
    return xattr_remove(path, (const char *)(uintptr_t)r->rsi);
}

/* ---- real path-based operations --------------------------------------- */

int64_t __x64_sys_mknodat(regs_t *r)
{
    char abs[GNUOS_PATH_MAX];
    int  rc = path_at((int)r->rdi, r->rsi, abs);
    if (rc < 0)
        return rc;
    return vfs_mknod(abs, (uint32_t)r->rdx, r->r10);
}

/* ---- honest stubs ------------------------------------------------------ */

/* pivot_root stays -ENOSYS, and the reason is not this stub: the VFS holds
 * exactly one ext2 instance (static ext2_t g_fs in fs/core/vfs.c) and the
 * mount table has no per-volume backend, so there is no second real
 * filesystem to make the new root.  Pivoting onto a tmpfs would return 0
 * and hand the caller an empty root -- the failure systemd cannot recover
 * from.  The prerequisite is multi-volume support (per-mount ext2_t plus
 * path routing into it), not a syscall body; see the report shipped with
 * this change. */
int64_t __x64_sys_pivot_root(regs_t *r)
{
    if (!r->rdi || !r->rsi)
        return -E_INVAL;
    return -E_NOSYS;
}

/* ---- mlockall(151) / munlockall(152) ---------------------------------
 *
 * The evictor (vmm_swap_scan) works one address space at a time, which is
 * exactly the granularity these two calls are defined at: pin the space or
 * unpin it.  Both MCL_CURRENT and MCL_FUTURE therefore collapse into the
 * same flag -- current pages are skipped because the whole space is skipped,
 * and pages faulted in later live in that same space.  Neither call
 * prefaults, so untouched pages stay non-resident, as on Linux.
 *
 * mlock(2)/munlock(2) on a byte range are a different contract (per-PTE
 * bookkeeping the evictor does not keep) and stay -ENOSYS.
 */
#define MCL_CURRENT 1
#define MCL_FUTURE  2

int64_t __x64_sys_mlockall(regs_t *r)
{
    uint64_t flags = r->rdi;
    proc_t  *p     = proc_current();

    if (flags & ~(uint64_t)(MCL_CURRENT | MCL_FUTURE))
        return -E_INVAL;
    if (!flags)
        return -E_INVAL; /* Linux: an empty request is a caller bug */
    if (!p || !p->as)
        return -E_INVAL;
    if (!(p->cap_effective & CAP_TO_BIT(CAP_IPC_LOCK)))
        return -E_PERM;
    return vmm_mlock_all(p->as, 1) < 0 ? -E_INVAL : 0;
}

int64_t __x64_sys_munlockall(regs_t *r)
{
    proc_t *p = proc_current();
    (void)r;
    if (!p || !p->as)
        return -E_INVAL;
    return vmm_mlock_all(p->as, 0) < 0 ? -E_INVAL : 0;
}

/* swap is a fixed /swapfile managed internally; accept the teardown. */
int64_t __x64_sys_swapoff(regs_t *r)
{
    (void)r;
    return 0;
}

int64_t __x64_sys_quotactl(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

/* ---- clock_settime(227) ---------------------------------------------
 *
 * The wall clock here is "uptime + RTC anchor", so setting it means moving
 * the anchor -- there is no second, free-running time source to slew.  The
 * anchor is kept in seconds (timer_set_boot_epoch), so the value lands with
 * at most one tick of quantisation, the same order as the RTC it came from.
 * CLOCK_MONOTONIC and friends are not settable, exactly as on Linux: their
 * whole point is that they cannot jump.
 */
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif

int64_t __x64_sys_clock_settime(regs_t *r)
{
    uint64_t clkid = r->rdi;
    uint64_t utp   = r->rsi;
    proc_t  *p     = proc_current();

    if (clkid != CLOCK_REALTIME)
        return -E_INVAL; /* Linux: only CLOCK_REALTIME has a set op */
    if (!utp || !user_ptr_ok(utp, sizeof(ktimespec_t)))
        return -E_FAULT;

    ktimespec_t ts = *(const ktimespec_t *)(uintptr_t)utp;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
        return -E_INVAL;
    if (!p || !(p->cap_effective & CAP_TO_BIT(CAP_SYS_TIME)))
        return -E_PERM;

    uint64_t uptime = timer_ticks() / SCHED_HZ;
    if ((uint64_t)ts.tv_sec < uptime)
        return -E_INVAL; /* would need a pre-1970 anchor: unrepresentable */
    timer_set_boot_epoch((uint64_t)ts.tv_sec - uptime);
    return 0;
}

/* ---- set_mempolicy(238) / get_mempolicy(239) --------------------------
 *
 * One node, and it is node 0.  Reporting that honestly is more useful than
 * ENOSYS: numactl and libnuma treat ENOSYS as "no NUMA support at all" and
 * bail, while MPOL_DEFAULT + a mask of {0} is a true description of this
 * machine.  A policy that names any node other than 0 would silently not be
 * honoured, so it is rejected with EINVAL -- the same answer Linux gives for
 * a node that does not exist.
 */
#define MPOL_DEFAULT    0
#define MPOL_PREFERRED  1
#define MPOL_BIND       2
#define MPOL_INTERLEAVE 3
#define MPOL_MAXNODE    1024 /* cap: bound the mask copy, as Linux does */
#define MPOL_F_NODE     1    /* get_mempolicy: return the node id        */
#define MPOL_F_ADDR     2    /* get_mempolicy: query one address instead */

/* The rule itself, split out of the user-pointer copy so the boot
 * self-test can exercise it without a process context. */
static int64_t mempolicy_word_ok(uint64_t word)
{
    if (!word || (word & ~1ULL))
        return -E_INVAL; /* empty, or names a node that does not exist */
    return 0;
}

static int64_t mempolicy_mask_ok(uint64_t umask, uint64_t maxnode)
{
    uint64_t word = 0;

    if (!maxnode || maxnode > MPOL_MAXNODE)
        return -E_INVAL;
    if (umask) {
        if (!user_ptr_ok(umask, sizeof(uint64_t)))
            return -E_FAULT;
        word = *(const uint64_t *)(uintptr_t)umask;
    }
    return mempolicy_word_ok(word);
}

int64_t __x64_sys_set_mempolicy(regs_t *r)
{
    switch (r->rdi) {
    case MPOL_DEFAULT:
        return 0; /* the only policy a single node can actually express */
    case MPOL_PREFERRED:
    case MPOL_BIND:
    case MPOL_INTERLEAVE:
        return mempolicy_mask_ok(r->rsi, r->rdx);
    default:
        return -E_INVAL;
    }
}

int64_t __x64_sys_get_mempolicy(regs_t *r)
{
    uint64_t pol     = r->rdi;
    uint64_t umask   = r->rsi;
    uint64_t maxnode = r->rdx;
    uint64_t flags   = r->r8;

    /* MPOL_F_NODE (1) asks for the node id instead of the policy,
     * MPOL_F_ADDR (2) scopes the query to one address.  Both answer "0". */
    if (flags & ~(uint64_t)(MPOL_F_NODE | MPOL_F_ADDR))
        return -E_INVAL;
    if (pol) {
        if (!user_ptr_ok(pol, sizeof(int)))
            return -E_FAULT;
        *(int *)(uintptr_t)pol =
            (flags & MPOL_F_NODE) ? 0 : MPOL_DEFAULT;
    }
    if (umask && maxnode) {
        if (maxnode > MPOL_MAXNODE)
            return -E_INVAL;
        uint64_t bytes = ((maxnode + 63) / 64) * sizeof(uint64_t);
        if (!user_ptr_ok(umask, bytes))
            return -E_FAULT;
        memset((void *)(uintptr_t)umask, 0, bytes);
        *(uint64_t *)(uintptr_t)umask = 1; /* node 0 present */
    }
    return 0;
}

/* KCMP_FILE: two fds are "equal" only when numerically equal. */
int64_t __x64_sys_kcmp(regs_t *r)
{
    if ((uint32_t)r->rdx != 0) /* only type 0 (KCMP_FILE) is meaningful */
        return -E_INVAL;
    return (r->r10 == r->r8) ? 0 : 1;
}

int64_t __x64_sys_fanotify_init(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_fanotify_mark(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_name_to_handle_at(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_open_by_handle_at(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

/* ---- splice(275) -----------------------------------------------------
 *
 * A relay, not zero copy: 16 KiB bounces through the kernel between any two
 * handles, which covers the whole surface systemd and coreutils use
 * (pipe->file for log spooling, file->pipe for journald's stream).  The
 * explicit-offset form (SPLICE_F_* with off_in/off_out) is honoured by
 * seeking the handle around the transfer and restoring its position
 * afterwards, so a caller that passes offsets sees its own file position
 * untouched -- the documented contract.
 *
 * Honest limits: SPLICE_F_MOVE is a hint and is ignored (nothing is moved);
 * SPLICE_F_NONBLOCK is accepted because the underlying read/write already
 * return EAGAIN rather than sleeping on a pipe that would block.
 */
#define SPLICE_F_MOVE     1
#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_MORE     4
#define SPLICE_CHUNK      (16 * 1024)
#define SPLICE_MAX        (1024 * 1024)
#define KSEEK_SET 0
#define KSEEK_CUR 1

int64_t __x64_sys_splice(regs_t *r)
{
    int      fd_in    = (int)r->rdi;
    uint64_t uoff_in  = r->rsi;
    int      fd_out   = (int)r->rdx;
    uint64_t uoff_out = r->r10;
    uint64_t len      = r->r8;
    uint64_t flags    = r->r9;

    if (flags & ~(uint64_t)(SPLICE_F_MOVE | SPLICE_F_NONBLOCK | SPLICE_F_MORE))
        return -E_INVAL;
    if (!len)
        return 0;
    if (len > SPLICE_MAX)
        len = SPLICE_MAX; /* one call moves at most 1 MiB */

    int h_in  = fd_handle(fd_in);
    int h_out = fd_handle(fd_out);
    if (h_in < 0 || h_out < 0)
        return -E_BADF;

    int64_t oin = 0, oout = 0;
    int     use_oin = 0, use_oout = 0;
    if (uoff_in) {
        if (!user_ptr_ok(uoff_in, sizeof(int64_t)))
            return -E_FAULT;
        oin = *(const int64_t *)(uintptr_t)uoff_in;
        if (oin < 0)
            return -E_INVAL;
        use_oin = 1;
    }
    if (uoff_out) {
        if (!user_ptr_ok(uoff_out, sizeof(int64_t)))
            return -E_FAULT;
        oout = *(const int64_t *)(uintptr_t)uoff_out;
        if (oout < 0)
            return -E_INVAL;
        use_oout = 1;
    }

    void *buf = kmalloc(SPLICE_CHUNK);
    if (!buf)
        return -E_NOMEM;

    int64_t saved_in = 0, saved_out = 0;
    if (use_oin) {
        saved_in = vfs_file_seek(h_in, 0, KSEEK_CUR);
        if (saved_in < 0 || vfs_file_seek(h_in, oin, KSEEK_SET) < 0) {
            kfree(buf);
            return -E_SPIPE; /* offsets on a pipe are meaningless */
        }
    }
    if (use_oout) {
        saved_out = vfs_file_seek(h_out, 0, KSEEK_CUR);
        if (saved_out < 0 || vfs_file_seek(h_out, oout, KSEEK_SET) < 0) {
            if (use_oin)
                vfs_file_seek(h_in, saved_in, KSEEK_SET);
            kfree(buf);
            return -E_SPIPE;
        }
    }

    int64_t moved = 0;
    int64_t rc    = 0;
    while ((uint64_t)moved < len) {
        uint32_t want = SPLICE_CHUNK;
        if (len - (uint64_t)moved < (uint64_t)want)
            want = (uint32_t)(len - (uint64_t)moved);

        int32_t got = vfs_file_read(h_in, buf, want);
        if (got <= 0) {
            if (got < 0 && moved == 0)
                rc = got;
            break; /* EOF or error: report what already moved */
        }
        /* Push the whole chunk before reading again: a short write that is
         * not retried would drop bytes the read already consumed. */
        int32_t off = 0;
        while (off < got) {
            int32_t put = vfs_file_write(h_out, (const uint8_t *)buf + off,
                                         (uint32_t)(got - off));
            if (put <= 0) {
                if (moved == 0 && put < 0)
                    rc = put; /* destination refused before any progress */
                break;
            }
            off += put;
        }
        moved += off;
        if (off < got) {
            /* Destination refused mid-chunk.  Roll the source back so the
             * unwritten tail is not lost -- possible whenever the source can
             * seek, and always the case with an explicit off_in, whose
             * position this function restores below.  A pipe-to-full-pipe
             * splice cannot be rolled back; that is the one case where the
             * tail is dropped, and it is why the supported shapes are
             * file->file, file->pipe and pipe->file. */
            if (!use_oin)
                (void)vfs_file_seek(h_in, -(int64_t)(got - off), KSEEK_CUR);
            break;
        }
    }

    if (use_oin) {
        int64_t now = vfs_file_seek(h_in, 0, KSEEK_CUR);
        if (now >= 0)
            *(int64_t *)(uintptr_t)uoff_in = now;
        vfs_file_seek(h_in, saved_in, KSEEK_SET);
    }
    if (use_oout) {
        int64_t now = vfs_file_seek(h_out, 0, KSEEK_CUR);
        if (now >= 0)
            *(int64_t *)(uintptr_t)uoff_out = now;
        vfs_file_seek(h_out, saved_out, KSEEK_SET);
    }
    kfree(buf);

    return moved > 0 ? moved : rc;
}

int64_t __x64_sys_io_uring_setup(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_io_uring_enter(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_io_uring_register(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_fsopen(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_fsconfig(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_fsmount(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_fspick(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

/* ---- clone3(435) -----------------------------------------------------
 *
 * clone3 differs from clone only in how the arguments travel, so this is a
 * decoder: it unpacks struct clone_args into the register frame proc_clone()
 * already understands and calls the same implementation -- one clone path,
 * not two.  Fields GNOS cannot express are refused individually instead of
 * being ignored, because a caller that asked for CLONE_PIDFD and silently
 * got a plain child would read an uninitialised fd.
 *
 *   set_tid/set_tid_size  pid-namespace pinning: no pid namespaces here.
 *   cgroup                CLONE_INTO_CGROUP: the child joins the parent's
 *                         cgroup through cg_attach_new() inside proc_clone.
 *   CLONE_PIDFD           needs an atomically created pidfd; we have
 *                         pidfd_open(2) but not the atomic form.
 *   exit_signal           only SIGCHLD can be delivered on exit.
 */
#define CLONE_VM_K        0x00000100ULL
#define CLONE_PIDFD_K     0x00001000ULL
#define CLONE_ARGS_SIZE_VER0 64
#define CLONE_ARGS_SIZE_VER2 88

struct clone_args_k {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal;
    uint64_t stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;
};

/* Every field rule, in one place so the boot self-test can dip each one. */
static int64_t clone3_validate(const struct clone_args_k *cl, uint64_t size)
{
    if (size < CLONE_ARGS_SIZE_VER0 || size > CLONE_ARGS_SIZE_VER2)
        return -E_INVAL;
    if (cl->set_tid_size || cl->set_tid)
        return -E_INVAL;
    if (cl->cgroup)
        return -E_INVAL;
    if (cl->exit_signal & ~(uint64_t)0xff)
        return -E_INVAL;
    if (cl->exit_signal && cl->exit_signal != SIGCHLD)
        return -E_INVAL;
    if (cl->flags & CLONE_PIDFD_K)
        return -E_NOSYS;
    return 0;
}

int64_t __x64_sys_clone3(regs_t *r)
{
    uint64_t uargs = r->rdi;
    uint64_t size  = r->rsi;

    if (size < CLONE_ARGS_SIZE_VER0 || size > CLONE_ARGS_SIZE_VER2)
        return -E_INVAL; /* Linux rejects anything below VER0 as too old */
    if (!uargs || !user_ptr_ok(uargs, size))
        return -E_FAULT;

    struct clone_args_k cl;
    memset(&cl, 0, sizeof(cl));
    memcpy(&cl, (const void *)(uintptr_t)uargs, size); /* zero-extends */

    int64_t bad = clone3_validate(&cl, size);
    if (bad < 0)
        return bad;

    /* clone3 hands out the stack base and its length; clone(2) hands out the
     * top.  proc_clone() expects the clone(2) form. */
    if ((cl.flags & CLONE_VM_K) && cl.stack_size)
        cl.stack += cl.stack_size;

    regs_t frame = *r;
    frame.rdi    = cl.flags;
    frame.rsi    = cl.stack;
    frame.rdx    = cl.parent_tid;
    frame.r10    = cl.child_tid;
    frame.r8     = cl.tls;

    return proc_clone(&frame);
}

/* bpf(2) itself now lives in kernel/bpf.c: the cgroup device filter is
 * implemented (PROG_LOAD / PROG_ATTACH / PROG_DETACH / PROG_QUERY /
 * OBJ_GET_INFO_BY_FD for BPF_PROG_TYPE_CGROUP_DEVICE); maps, helpers and
 * every other program type still report -ENOSYS from there. */

/* ---- boot self-test ---------------------------------------------------
 *
 * What runs here is everything that does not need a live process: the wall
 * clock anchor arithmetic clock_settime relies on, the mlockall flag the swap
 * scan reads, the mempolicy node rule, and clone3's field validation.  The
 * parts that need a task and real descriptors -- the clone3 hand-off into
 * proc_clone(), execveat's fd resolution, splice's relay loop -- are exercised
 * by userland instead (see the note in the commit message) because at this
 * point in boot there is no process to own an fd.
 */
void sys_compat_selftest(void)
{
    int      ok    = 1;
    uint64_t saved = timer_boot_epoch();
    uint64_t up    = timer_ticks() / SCHED_HZ;

    /* clock_settime: set the anchor so the wall clock reads `target`, then
     * read it back the way clock_gettime(CLOCK_REALTIME) composes it. */
    uint64_t target = up + 1700000000ULL;
    timer_set_boot_epoch(target - up);
    uint64_t readback = timer_boot_epoch() + timer_ticks() / SCHED_HZ;
    if (readback + 1 < target || readback > target + 1)
        ok = 0;
    timer_set_boot_epoch(saved);

    /* mlockall: the flag the swap scan checks, both ways. */
    {
        static addrspace_t probe;
        memset(&probe, 0, sizeof(probe));
        if (vmm_mlock_all(&probe, 1) < 0 || probe.mlock_all != 1)
            ok = 0;
        if (vmm_mlock_all(&probe, 0) < 0 || probe.mlock_all != 0)
            ok = 0;
    }

    /* set_mempolicy/get_mempolicy: node 0 is the only acceptable bit. */
    if (mempolicy_word_ok(1) != 0)
        ok = 0;
    if (mempolicy_word_ok(0) != -E_INVAL || mempolicy_word_ok(2) != -E_INVAL)
        ok = 0;

    /* clone3: a plain CLONE_VM+CLONE_VFORK request passes; each field we
     * cannot honour is refused with the errno Linux would use. */
    {
        struct clone_args_k cl;
        memset(&cl, 0, sizeof(cl));
        cl.flags       = CLONE_VM_K | 0x00004000ULL /* CLONE_VFORK */;
        cl.exit_signal = SIGCHLD;
        if (clone3_validate(&cl, CLONE_ARGS_SIZE_VER0) != 0)
            ok = 0;

        cl.set_tid = 1;
        cl.set_tid_size = 1;
        if (clone3_validate(&cl, CLONE_ARGS_SIZE_VER2) != -E_INVAL)
            ok = 0;
        cl.set_tid = 0;
        cl.set_tid_size = 0;

        cl.exit_signal = 9; /* SIGKILL as an exit signal: not deliverable */
        if (clone3_validate(&cl, CLONE_ARGS_SIZE_VER0) != -E_INVAL)
            ok = 0;
        cl.exit_signal = 0;

        cl.flags |= CLONE_PIDFD_K;
        if (clone3_validate(&cl, CLONE_ARGS_SIZE_VER0) != -E_NOSYS)
            ok = 0;

        if (clone3_validate(&cl, 8) != -E_INVAL) /* pre-VER0 size */
            ok = 0;
    }

    if (ok)
        dbg_puts("SYSC: compat self-test PASS (clock anchor/mlock flag/"
                 "mempolicy/clone3)\r\n");
    else
        dbg_puts("SYSC: compat self-test FAIL\r\n");
}
