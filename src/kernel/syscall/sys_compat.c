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
 *     was installed when it was not.  Still stubbed: quotactl, fanotify_*,
 *     fsopen/fsconfig/fsmount/fspick and io_uring_* (pivot_root used to live
 *     on this list: it needed a multi-volume VFS, which now exists).
 *
 * The xattr table is kernel-global and volatile: it survives neither reboot
 * nor re-mount.  That is enough for systemd's cgroup bookkeeping, which sets
 * and immediately reads a handful of trusted.* attributes in one boot
 * session, and deliberately avoids changing the on-disk ext2 format.
 */
#include <stddef.h>
#include <stdint.h>
#include <gnos/namespace.h>
#include <gnos/smp.h>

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
#include <gnos/ext2.h>      /* inode identity for open_by_handle_at */
#include <gnos/swap.h>      /* swap_off for swapoff(168) */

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

/* ---- extended attributes ---------------------------------------------- */

#define XATTR_MAX_NAME 256
#define XATTR_MAX_SIZE 4096
#define XATTR_MAX_ENTS 256

/* Attributes are keyed by the object they describe, not by the name used to
 * reach it.
 *
 * On an ext2-backed node that object is (volume, inode).  rename(2) rewrites a
 * directory entry and leaves the inode alone, so a renamed file keeps its
 * attributes; two hard links to one inode share them.  That is what Linux
 * does, and what setfacl(1), tar --xattrs and rsync -X assume -- keying by
 * path silently dropped the attribute on the next mv and duplicated it across
 * links.
 *
 * tmpfs, kernfs and devtmpfs nodes carry no stable inode number here, so those
 * keep the canonical path.  They are the pseudo filesystems whose attributes
 * nobody expects to survive a rename anyway.
 *
 * The table stays kernel-global and volatile: it survives neither reboot nor
 * re-mount, because persisting means writing ext2's i_file_acl block and this
 * driver does not do that.  What changed is the *identity* of the key, not its
 * durability. */
typedef struct {
    const void *vol;                  /* ext2_fs_t*; NULL means path-keyed */
    uint32_t    ino;                  /* valid when vol != NULL */
    char        path[GNUOS_PATH_MAX]; /* valid when vol == NULL */
} xattr_key_t;

typedef struct {
    int         used;
    const void *vol;
    uint32_t    ino;
    char        path[GNUOS_PATH_MAX];
    char        name[XATTR_MAX_NAME];
    uint32_t    size;
    uint8_t    *value;
} xattr_ent_t;

static xattr_ent_t g_xattrs[XATTR_MAX_ENTS];

/* An inode key and a path key never collide: a node that has an inode is
 * always reached through the inode branch, so `vol` decides which half of the
 * union to compare. */
static int xattr_key_same(const xattr_ent_t *e, const xattr_key_t *k)
{
    if (!e->used)
        return 0;
    if (e->vol || k->vol)
        return e->vol == k->vol && e->ino == k->ino;
    return strcmp(e->path, k->path) == 0;
}

static void xattr_key_store(xattr_ent_t *e, const xattr_key_t *k)
{
    e->vol = k->vol;
    e->ino = k->ino;
    if (k->vol) {
        e->path[0] = 0;
        return;
    }
    strncpy(e->path, k->path, GNUOS_PATH_MAX - 1);
    e->path[GNUOS_PATH_MAX - 1] = 0;
}

static int xattr_find(const xattr_key_t *k, const char *name)
{
    for (int i = 0; i < XATTR_MAX_ENTS; i++) {
        xattr_ent_t *e = &g_xattrs[i];
        if (xattr_key_same(e, k) && !strcmp(e->name, name))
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

/* Resolve a user path into a key.  `follow` selects the symlink target (1) or
 * the link itself (0), which is the only difference between the name and the
 * l-name calls.  A path that does not resolve reports the resolver's error --
 * setxattr(2) on a missing file is ENOENT, not a new attribute on nothing. */
static int xattr_key_of_path(uint64_t upath, int follow, xattr_key_t *k)
{
    char abs[GNUOS_PATH_MAX];
    int  r = path_abs(upath, abs);
    if (r < 0)
        return r;
    memset(k, 0, sizeof(*k));
    vfs_node_t node;
    r = vfs_resolve_node(abs, &node, follow);
    if (r < 0)
        return r;
    if (node.vol && node.e2.ino) {
        k->vol = node.vol;
        k->ino = node.e2.ino;
        return 0;
    }
    strncpy(k->path, abs, GNUOS_PATH_MAX - 1);
    k->path[GNUOS_PATH_MAX - 1] = 0;
    return 0;
}

static int xattr_key_of_fd(int fd, xattr_key_t *k)
{
    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;
    memset(k, 0, sizeof(*k));
    const vfs_node_t *n = vfs_file_node(h);
    if (n && n->vol && n->e2.ino) {
        k->vol = n->vol;
        k->ino = n->e2.ino;
        return 0;
    }
    const char *p = vfs_file_path(h);
    if (!p || !p[0])
        return -E_BADF;
    strncpy(k->path, p, GNUOS_PATH_MAX - 1);
    k->path[GNUOS_PATH_MAX - 1] = 0;
    return 0;
}

static int64_t xattr_set(const xattr_key_t *k, const char *name, uint64_t uval,
                         uint64_t size, uint64_t flags)
{
    if (size > XATTR_MAX_SIZE || strlen(name) >= XATTR_MAX_NAME)
        return -E_INVAL;
    if (flags & ~(uint64_t)(XATTR_CREATE | XATTR_REPLACE))
        return -E_INVAL;
    int slot = xattr_find(k, name);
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
    xattr_key_store(e, k);
    strncpy(e->name, name, XATTR_MAX_NAME - 1);
    e->name[XATTR_MAX_NAME - 1] = 0;
    e->value = v;
    e->size  = (uint32_t)size;
    e->used  = 1;
    return 0;
}

static int64_t xattr_get(const xattr_key_t *k, const char *name, uint64_t ubuf,
                         uint64_t size)
{
    int slot = xattr_find(k, name);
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

static int64_t xattr_list(const xattr_key_t *k, uint64_t ubuf, uint64_t size)
{
    uint64_t need = 0; /* NUL-terminated names concatenated, as Linux does */
    for (int i = 0; i < XATTR_MAX_ENTS; i++) {
        xattr_ent_t *e = &g_xattrs[i];
        if (xattr_key_same(e, k))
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
        if (xattr_key_same(e, k)) {
            size_t n = strlen(e->name) + 1;
            memcpy(out, e->name, n);
            out += n;
        }
    }
    return (int64_t)need;
}

static int64_t xattr_remove(const xattr_key_t *k, const char *name)
{
    int slot = xattr_find(k, name);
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
    xattr_key_t k;
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 1, &k);
    if (rr < 0)
        return rr;
    return xattr_set(&k, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10, r->r8);
}

int64_t __x64_sys_lsetxattr(regs_t *r)
{
    /* Same call, but the key is the link's own inode rather than its target's. */
    xattr_key_t k;
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 0, &k);
    if (rr < 0)
        return rr;
    return xattr_set(&k, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10, r->r8);
}

int64_t __x64_sys_fsetxattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi))
        return -E_FAULT;
    if (xattr_key_of_fd((int)r->rdi, &k) < 0)
        return -E_BADF;
    return xattr_set(&k, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10, r->r8);
}

int64_t __x64_sys_getxattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 1, &k);
    if (rr < 0)
        return rr;
    return xattr_get(&k, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_lgetxattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 0, &k);
    if (rr < 0)
        return rr;
    return xattr_get(&k, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_fgetxattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi))
        return -E_FAULT;
    if (xattr_key_of_fd((int)r->rdi, &k) < 0)
        return -E_BADF;
    return xattr_get(&k, (const char *)(uintptr_t)r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_listxattr(regs_t *r)
{
    xattr_key_t k;
    if (!user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 1, &k);
    if (rr < 0)
        return rr;
    return xattr_list(&k, r->rsi, r->rdx);
}

int64_t __x64_sys_llistxattr(regs_t *r)
{
    xattr_key_t k;
    if (!user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 0, &k);
    if (rr < 0)
        return rr;
    return xattr_list(&k, r->rsi, r->rdx);
}

int64_t __x64_sys_flistxattr(regs_t *r)
{
    xattr_key_t k;
    if (xattr_key_of_fd((int)r->rdi, &k) < 0)
        return -E_BADF;
    return xattr_list(&k, r->rsi, r->rdx);
}

int64_t __x64_sys_removexattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 1, &k);
    if (rr < 0)
        return rr;
    return xattr_remove(&k, (const char *)(uintptr_t)r->rsi);
}

int64_t __x64_sys_lremovexattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi) || !user_ptr_ok(r->rdi, 1))
        return -E_FAULT;
    int64_t rr = xattr_key_of_path(r->rdi, 0, &k);
    if (rr < 0)
        return rr;
    return xattr_remove(&k, (const char *)(uintptr_t)r->rsi);
}

int64_t __x64_sys_fremovexattr(regs_t *r)
{
    xattr_key_t k;
    if (!name_ok(r->rsi))
        return -E_FAULT;
    if (xattr_key_of_fd((int)r->rdi, &k) < 0)
        return -E_BADF;
    return xattr_remove(&k, (const char *)(uintptr_t)r->rsi);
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

/* pivot_root(2) -------------------------------------------------------
 *
 * vfs_pivot_root() does the namespace swing; what lives here is the part the
 * VFS cannot know -- permission, and what the swing means for each task's
 * cwd and root.  Both the "someone would be stranded" refusal (EBUSY) and the
 * caller's own path fix-up are Linux behaviour, not conveniences.
 */
static int path_under(const char *path, const char *root)
{
    size_t n = strlen(root);
    if (!path || !path[0] || !root || !root[0])
        return 0;
    if (strncmp(path, root, n) != 0)
        return 0;
    return path[n] == 0 || path[n] == '/';
}

/* Re-express one namespace path after the swing: inside the new root it loses
 * that prefix, outside it the whole old tree is now under put_rel. */
static void path_rebase(char *path, const char *new_root, const char *put_rel)
{
    size_t n = strlen(new_root);
    if (path_under(path, new_root)) {
        if (path[n] == 0) {
            path[0] = '/';
            path[1] = 0;
            return;
        }
        memmove(path, path + n, strlen(path + n) + 1);
        return;
    }
    size_t a = strlen(put_rel), b = strlen(path);
    if (a + b + 1 > GNUOS_PATH_MAX) {
        strncpy(path, put_rel, GNUOS_PATH_MAX - 1);
        path[GNUOS_PATH_MAX - 1] = 0;
        return;
    }
    char tmp[GNUOS_PATH_MAX];
    memcpy(tmp, put_rel, a);
    memcpy(tmp + a, path, b + 1);
    memcpy(path, tmp, a + b + 1);
}

int64_t __x64_sys_pivot_root(regs_t *r)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (!(p->cap_effective & CAP_TO_BIT(CAP_SYS_ADMIN)))
        return -E_PERM;

    /* 放 BSS（按 CPU 分开）而不是 16 KiB 内核栈上：两个 4 KiB 缓冲加上
     * path_abs/path_norm 各自的 4 KiB 局部缓冲曾把栈压爆，踩坏 put_old。 */
    static char pr_buf[MAX_CPUS][2][GNUOS_PATH_MAX];
    int         cid      = cpu_self()->id % MAX_CPUS;
    char       *new_root = pr_buf[cid][0], *put_old = pr_buf[cid][1];
    int  rc = path_abs(r->rdi, new_root);
    if (rc < 0)
        return rc;
    rc = path_abs(r->rsi, put_old);
    if (rc < 0)
        return rc;

    /* Linux refuses to strand anyone: if another task's root or cwd would end
     * up outside the new root, the swing is EBUSY.  This is the check Debian's
     * switch_root never trips (run from init, alone), and the reason a busy
     * box cannot pivot out from under its own processes. */
    for (int pid = 1; pid < MAX_PROCS; pid++) {
        proc_t *q = proc_by_pid(pid);
        if (!q || q == p)
            continue;
        /* 只检查同一挂载命名空间内的任务：其它挂载命名空间有自己的挂载表，
         * pivot_root 不会移动它们的根（bwrap 在 CLONE_NEWNS 私有空间内做
         * pivot_root 时不会被系统里其它进程的 cwd 触发 EBUSY）。 */
        if (q->nsproxy != p->nsproxy && p->nsproxy && q->nsproxy &&
            q->nsproxy->mnt_ns != p->nsproxy->mnt_ns)
            continue;
        if (!path_under(q->cwd, new_root))
            return -E_BUSY;
        if (q->chroot[0] && !path_under(q->chroot, new_root))
            return -E_BUSY;
    }

    rc = vfs_pivot_root(new_root, put_old);
    if (rc < 0)
        return rc;

    /* The caller survives the swing with paths that still mean something. */
    const char *put_rel = put_old + strlen(new_root);
    path_rebase(p->cwd, new_root, put_rel);
    if (p->chroot[0])
        path_rebase(p->chroot, new_root, put_rel);
    return 0;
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
        return -E_INVAL; /* Linux: an empty request is a caller"bug */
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

/* ---- swapoff(168) ----------------------------------------------------
 *
 * This used to `return 0` while doing nothing, which is the worst answer
 * available: `swapoff -a` reported success with every swapped page still
 * parked on /swapfile.  Now it drains first -- every swapped PTE in every
 * address space is faulted back in -- and only then disables the area; if a
 * page cannot be brought back (out of memory) it refuses with E_BUSY instead
 * of leaving dangling references to a store it just turned off.
 *
 * One-way: there is no swapon(2) on this kernel (/swapfile is found at boot
 * by swap_init), so once the area is off it stays off until reboot.
 */
int64_t __x64_sys_swapoff(regs_t *r)
{
    char abs[GNUOS_PATH_MAX];
    int  rc = path_abs(r->rdi, abs);

    if (rc < 0)
        return rc;
    if (strcmp(abs, "/swapfile") != 0)
        return -E_INVAL; /* Linux: swapoff on a non-swap path is EINVAL */
    return swap_off();
}

/* ---- quotactl(179) ---------------------------------------------------
 *
 * Stays -ENOSYS on purpose.  There is no quota subsystem here: no dquot
 * objects, no per-inode usage accounting, no Q_QUOTAON to open a quota file
 * against.  A "no limits configured" reply (zeros from Q_GETINFO) wowld fe
 * literally true and still wrong, because callers read it as "quota is
 * supported and currently unset" and then try to set limits -- which would
 * return success and enforce nothing.  ENOSYS is what Linux returns from a
 * kernel built without CONFIG_QUOTA, and that is the honest description.
 */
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

/* ---- kcmp(312) -------------------------------------------------------
 *
 * KCMP_FILE asks "do these two descriptors, possibly in two different
 * processes, refer to the same open file description?"  Comparing the
 * numbers answers a different question -- 3 and 3 in two processes are
 * almost never the same file -- so this walks both PCBs and compares the
 * handles the VFS issued.  That is exactly the identity Linux compares
 * (struct file *), just named differently here.
 *
 * Permission follows ptrace: you may compare yourself against anyone, and
 * anyone against anybody only with CAP_SYS_PTRACE.
 */
int64_t __x64_sys_kcmp(regs_t *r)
{
    int    pid1 = (int)r->rdi;
    int    pid2 = (int)r->rsi;
    int    type = (int)r->rdx;
    int    fd1  = (int)r->r10;
    int    fd2  = (int)r->r8;
    proc_t *self = proc_current();

    if (type != 0 /* KCMP_FILE */)
        return -E_INVAL;

    proc_t *p1 = proc_by_pid(pid1);
    proc_t *p2 = proc_by_pid(pid2);
    if (!p1 || !p2)
        return -E_SRCH;

    int can_peek = self && (self == p1 || self == p2);
    if (!can_peek && !(self && (self->cap_effective & CAP_TO_BIT(CAP_SYS_PTRACE))))
        return -E_PERM;

    if (fd1 < 0 || fd2 < 0 || fd1 >= PROC_MAX_FD || fd2 >= PROC_MAX_FD)
        return -E_BADF;
    int h1 = p1->files->fds[fd1];
    int h2 = p2->files->fds[fd2];
    if (h1 < 0 || h2 < 0)
        return -E_BADF;

    return h1 == h2 ? 0 : 1;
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

/* ---- name_to_handle_at(303) / open_by_handle_at(304) -----------------
 *
 * A file handle has to name an inode rather than a path, because the caller
 * is explicitly allowed to rename or unlink between the two calls -- that is
 * the entire contract, and it is what makes a path-hash "handle" useless.
 * So the payload is ext2's own identity: {i_ino, i_generation}.  Generation
 * is what catches an inode number being reused after an unlink; when the
 * volume was made by tools that left i_generation at 0 the check degrades to
 * inode-number-only, which the comment on ext2_inode_info() spells out.
 *
 * Path round trip: ext2_parent_ino() walks up (each directory's own ".."),
 * ext2_child_name() recovers the component name inside each parent.  Depth is
 * capped so a corrupt parent chain cannot spin here.
 *
 * Only the boot ext2 volume can hand out handles.  For a path that a
 * tmpfs/fat/iso/dev/bind mount covers, name_to_handle_at answers EOPNOTSUPP
 * rather than handing out an inode number from the *shadowed* ext2 entry --
 * which would be a handle to the wrong file.
 */
#define FILEID_INO32_GEN   1
#define MAX_HANDLE_SZ      128
#define K_HANDLE_PAYLOAD   8 /* u32 ino + u32 generation */
#define K_HANDLE_DEPTH     16

typedef struct {
    uint32_t handle_bytes;
    int32_t  handle_type;
} kfile_handle_hdr_t;

static ext2_fs_t *root_volume(void)
{
    return (ext2_fs_t *)vfs_root_image();
}

/* Walks an inode number back into an absolute path.  Returns 0 and fills
 * `out', or a negative errno when the chain is broken (renamed out from
 * under us, deleted, or hopelessly deep). */
static int64_t handle_to_path(ext2_fs_t *fs, uint32_t ino, char *out)
{
    char     comp[K_HANDLE_DEPTH][EXT2_NAME_MAX];
    int      n   = 0;
    uint32_t cur = ino;

    while (cur != EXT2_ROOT_INO) {
        if (n >= K_HANDLE_DEPTH)
            return -E_STALE;

        ext2_inode_info_t ii;
        if (ext2_inode_info(fs, cur, &ii) < 0)
            return -E_STALE;
        if (!ii.parent || ii.parent == cur)
            return -E_STALE;
        if (ext2_child_name(fs, ii.parent, cur, comp[n], EXT2_NAME_MAX) < 0)
            return -E_STALE;

        n++;
        cur = ii.parent;
    }

    size_t len = 0;
    out[len++] = '/';
    for (int i = n - 1; i >= 0; i--) {
        size_t l = strlen(comp[i]);
        if (len + l + 2 > GNUOS_PATH_MAX)
            return -E_INVAL;
        memcpy(out + len, comp[i], l);
        len += l;
        if (i)
            out[len++] = '/';
    }
    out[len] = '\0';
    return 0;
}

int64_t __x64_sys_name_to_handle_at(regs_t *r)
{
    int      dfd   = (int)r->rdi;
    uint64_t upath = r->rsi;
    uint64_t ufh   = r->rdx;
    uint64_t umnt  = r->r10;
    uint64_t flags = r->r8;
    char     abs[GNUOS_PATH_MAX];

    if (flags & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW))
        return -E_INVAL;
    if (!ufh || !umnt || !user_ptr_ok(ufh, sizeof(kfile_handle_hdr_t)))
        return -E_FAULT;

    uint32_t hb = *(const uint32_t *)(uintptr_t)ufh;
    if (hb > MAX_HANDLE_SZ)
        return -E_INVAL;

    if (!upath || !user_ptr_ok(upath, 1))
        return -E_FAULT;
    if (*(const char *)(uintptr_t)upath == '\0') {
        if (!(flags & AT_EMPTY_PATH))
            return -E_NOENT;
        if (dfd == AT_FDCWD)
            return -E_BADF;
        const char *self = vfs_file_path(fd_handle(dfd));
        if (!self)
            return -E_BADF;
        strncpy(abs, self, GNUOS_PATH_MAX - 1);
        abs[GNUOS_PATH_MAX - 1] = '\0';
    } else {
        int64_t rc = path_at(dfd, upath, abs);
        if (rc < 0)
            return rc;
    }

    ext2_fs_t *fs = root_volume();
    if (!fs || !vfs_path_is_root_volume(abs))
        return -E_OPNOTSUPP;

    ext2_dirent_t de;
    if (ext2_lookup(fs, abs, &de, 0) < 0 || !de.ino)
        return -E_NOENT;

    ext2_inode_info_t ii;
    if (ext2_inode_info(fs, de.ino, &ii) < 0)
        return -E_STALE;

    /* Linux contract: a too-small buffer returns EOVERFLOW with the needed
     * size written back, so a caller can retry with the right size. */
    if (hb < K_HANDLE_PAYLOAD) {
        *(uint32_t *)(uintptr_t)ufh = K_HANDLE_PAYLOAD;
        return -E_OVERFLOW;
    }
    if (!user_ptr_ok(ufh, sizeof(kfile_handle_hdr_t) + K_HANDLE_PAYLOAD))
        return -E_FAULT;

    uint8_t *out = (uint8_t *)(uintptr_t)ufh;
    *(uint32_t *)out = K_HANDLE_PAYLOAD;
    *(int32_t *)(out + 4) = FILEID_INO32_GEN;
    *(uint32_t *)(out + 8) = ii.ino;
    *(uint32_t *)(out + 12) = ii.generation;
    *(int *)(uintptr_t)umnt = 1; /* GNOS_ROOT_MOUNT_ID */
    return 0;
}

int64_t __x64_sys_open_by_handle_at(regs_t *r)
{
    int      mount_fd = (int)r->rdi;
    uint64_t ufh      = r->rsi;
    uint64_t flags    = r->rdx;
    (void)mount_fd; /* one exportable volume: the mount id adds nothing */

    if (!ufh || !user_ptr_ok(ufh, sizeof(kfile_handle_hdr_t)))
        return -E_FAULT;

    uint32_t hb   = *(const uint32_t *)(uintptr_t)ufh;
    int32_t  type = *(const int32_t *)((const uint8_t *)(uintptr_t)ufh + 4);
    if (hb != K_HANDLE_PAYLOAD || type != FILEID_INO32_GEN)
        return -E_INVAL;
    if (!user_ptr_ok(ufh, sizeof(kfile_handle_hdr_t) + K_HANDLE_PAYLOAD))
        return -E_FAULT;

    const uint8_t *in = (const uint8_t *)(uintptr_t)ufh;
    uint32_t ino = *(const uint32_t *)(in + 8);
    uint32_t gen = *(const uint32_t *)(in + 12);

    ext2_fs_t *fs = root_volume();
    if (!fs)
        return -E_OPNOTSUPP;

    ext2_inode_info_t ii;
    if (ext2_inode_info(fs, ino, &ii) < 0)
        return -E_STALE;
    if (gen && ii.generation != gen)
        return -E_STALE; /* number reused since the handle was made */

    char abs[GNUOS_PATH_MAX];
    int64_t rc = handle_to_path(fs, ino, abs);
    if (rc < 0)
        return rc;

    int h = vfs_file_open(abs, (int)flags);
    if (h < 0)
        return h;

    proc_t *p = proc_current();
    if (!p) {
        vfs_file_unref(h);
        return -E_INVAL;
    }
    int fd = fd_alloc(p, h);
    if (fd < 0) {
        vfs_file_unref(h);
        return fd;
    }
    return fd;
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

/* ---- fsopen(430) / fsconfig(431) / fsmount(432) / fspick(433) ----------
 *
 * The "new mount API" split in four.  GNOS mounts through one table now
 * (vfs_find_fstype), so these are thin: a context holds the type plus its
 * parameters, CMD_CREATE makes the instance, fsmount hands out a detached
 * mount, and move_mount(2) -- already implemented -- attaches it.
 *
 * fspick only reports EOPNOTSUPP: its purpose is reconfiguring a live mount,
 * and reconfiguration by context does not exist here.  Returning a handle that
 * could not change anything would be the "number filled in, ability not" case
 * this kernel already has too many of.
 */
int64_t __x64_sys_fsopen(regs_t *r)
{
    uint64_t ufs = r->rdi;
    if (!ufs || !user_ptr_ok(ufs, 1))
        return -E_FAULT;
    char fst[32];
    strncpy(fst, (const char *)(uintptr_t)ufs, sizeof(fst) - 1);
    fst[sizeof(fst) - 1] = 0;
    return vfs_fsopen(fst);
}

int64_t __x64_sys_fsconfig(regs_t *r)
{
    int      fd  = (int)r->rdi;
    unsigned cmd = (unsigned)r->rsi;
    uint64_t key = r->rdx;
    uint64_t val = r->r10;
    int      aux = (int)r->r8;

    char kbuf[64];
    const char *k = NULL;
    if (key) {
        if (!user_ptr_ok(key, 1))
            return -E_FAULT;
        strncpy(kbuf, (const char *)(uintptr_t)key, sizeof(kbuf) - 1);
        kbuf[sizeof(kbuf) - 1] = 0;
        k = kbuf;
    }

    /* val is a user string for SET_STRING / SET_PATH; binary and fd forms are
     * refused by the VFS before the pointer is ever dereferenced as a string. */
    if (cmd == FSCONFIG_SET_BINARY || cmd == FSCONFIG_SET_FD)
        return vfs_fsconfig(fd, cmd, k, NULL, aux);

    char vbuf[128];
    const void *v = NULL;
    if (val) {
        if (!user_ptr_ok(val, 1))
            return -E_FAULT;
        strncpy(vbuf, (const char *)(uintptr_t)val, sizeof(vbuf) - 1);
        vbuf[sizeof(vbuf) - 1] = 0;
        v = vbuf;
    }
    return vfs_fsconfig(fd, cmd, k, v, aux);
}

int64_t __x64_sys_fsmount(regs_t *r)
{
    int      fd    = (int)r->rdi;
    unsigned mflag = (unsigned)r->rsi;
    unsigned msflag = (unsigned)r->rdx;
    return vfs_fsmount(fd, mflag, msflag);
}

int64_t __x64_sys_fspick(regs_t *r)
{
    uint64_t upath = r->rsi;
    unsigned flags = (unsigned)r->rdx;
    if (!upath || !user_ptr_ok(upath, 1))
        return -E_FAULT;
    char path[GNUOS_PATH_MAX];
    strncpy(path, (const char *)(uintptr_t)upath, sizeof(path) - 1);
    path[sizeof(path) - 1] = 0;
    return vfs_fspick(path, flags);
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

    /* open_by_handle_at: an inode number must walk back to its own path.
     * "/" is the base case of that climb; a real directory exercises the
     * parent-plus-name steps.  Whatever is not in the image is skipped, so
     * the test does not depend on a particular root image. */
    {
        ext2_fs_t *fs = root_volume();
        if (fs) {
            char path[GNUOS_PATH_MAX];
            if (handle_to_path(fs, EXT2_ROOT_INO, path) != 0 || strcmp(path, "/") != 0)
                ok = 0;

            ext2_dirent_t de;
            if (ext2_lookup(fs, "/bin", &de, 0) == 0 && de.ino) {
                if (handle_to_path(fs, de.ino, path) != 0 || strcmp(path, "/bin") != 0)
                    ok = 0;
            }
        }
    }

    /* swapoff: the counter it drives to zero must start at zero -- nothing
     * has been evicted this early in boot.  swap_off() itself is not called
     * here: disabling the area during the boot self-test would be an
     * unkind thing to do to the rest of boot. */
    if (swap_slots_in_use() != 0)
        ok = 0;

    /* xattr keys: an attribute belongs to the object, not to the name that
     * reached it.  Two keys built from one inode must collide even though the
     * paths differ -- that is exactly what rename(2) does, and what a path
     * key used to break -- while a key from a different inode must not. */
    {
        ext2_fs_t *fs = root_volume();
        if (fs) {
            xattr_key_t ka, kb, kp, kc;
            memset(&ka, 0, sizeof(ka));
            ka.vol = fs;
            ka.ino = EXT2_ROOT_INO;
            strncpy(ka.path, "/", GNUOS_PATH_MAX - 1);
            kb = ka;
            strncpy(kb.path, "/renamed", GNUOS_PATH_MAX - 1); /* same inode */

            if (xattr_set(&ka, "user.self", 0, 0, 0) != 0)
                ok = 0;
            if (xattr_get(&kb, "user.self", 0, 0) != 0) /* survives a rename */
                ok = 0;
            if (xattr_list(&kb, 0, 0) != (int64_t)(strlen("user.self") + 1))
                ok = 0;

            /* A real, different inode must not see it. */
            ext2_dirent_t other;
            uint32_t      other_ino = 0;
            if (ext2_lookup(fs, "/bin", &other, 0) == 0)
                other_ino = other.ino;
            if (!other_ino || other_ino == EXT2_ROOT_INO)
                other_ino = EXT2_ROOT_INO + 1;
            memset(&kc, 0, sizeof(kc));
            kc.vol = fs;
            kc.ino = other_ino;
            if (xattr_get(&kc, "user.self", 0, 0) != -E_NODATA)
                ok = 0;

            /* A path-keyed pseudo-fs node is not the same object as inode 2
             * just because both are reached as "/". */
            memset(&kp, 0, sizeof(kp));
            strncpy(kp.path, "/", GNUOS_PATH_MAX - 1);
            if (xattr_get(&kp, "user.self", 0, 0) != -E_NODATA)
                ok = 0;

            /* CREATE on a taken name and REPLACE on a free one are refused
             * the way Linux refuses them. */
            if (xattr_set(&kb, "user.self", 0, 0, XATTR_CREATE) != -E_EXIST)
                ok = 0;
            if (xattr_set(&kb, "user.gone", 0, 0, XATTR_REPLACE) != -E_NODATA)
                ok = 0;

            /* Removing through the other name clears both views. */
            if (xattr_remove(&kb, "user.self") != 0)
                ok = 0;
            if (xattr_get(&ka, "user.self", 0, 0) != -E_NODATA)
                ok = 0;
        }
    }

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
        dbg_puts("SYSC: compat self-test PASS (clock anchor/mlock flag/xattr key/"
                 "mempolicy/clone3/handle walk/swap counter)\r\n");
    else
        dbg_puts("SYSC: compat self-test FAIL\r\n");
}
