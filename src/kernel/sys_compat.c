/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sys_compat.c — Linux ABI syscalls that systemd probes for. (GPLv2)
 *
 * Two kinds of entry points live here:
 *
 *   - Real implementations where GNOS has the backing machinery: the
 *     preadv/pwritev forwarders (the v2 handlers already do the work) and
 *     the 12 extended-attribute calls over an in-memory attribute table.
 *
 *   - Honest stubs for the rest.  Returning -ENOSYS for a call systemd has a
 *     documented fallback for is exactly what Linux reports on a kernel
 *     without that feature, so the fallback engages.  For calls systemd has
 *     NO fallback for (bpf, pivot_root) the stub is intentionally a failure:
 *     silently pretending success would leave a unit believing a device
 *     filter or a new root was installed when it was not.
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
#include <gnos/vmm.h>       /* user_ptr_ok */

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

int64_t __x64_sys_mlockall(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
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

int64_t __x64_sys_clock_settime(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_set_mempolicy(regs_t *r)
{
    (void)r;
    return -E_NOSYS; /* single-node, like Linux without CONFIG_NUMA */
}

int64_t __x64_sys_get_mempolicy(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
}

int64_t __x64_sys_execveat(regs_t *r)
{
    (void)r;
    return -E_NOSYS; /* AT_EMPTY_PATH via dirfd not representable here */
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

int64_t __x64_sys_splice(regs_t *r)
{
    (void)r;
    return -E_NOSYS;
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

int64_t __x64_sys_clone3(regs_t *r)
{
    (void)r;
    return -E_NOSYS; /* systemd falls back to fork + cgroup.procs */
}

/* bpf(2) itself now lives in kernel/bpf.c: the cgroup device filter is
 * implemented (PROG_LOAD / PROG_ATTACH / PROG_DETACH / PROG_QUERY /
 * OBJ_GET_INFO_BY_FD for BPF_PROG_TYPE_CGROUP_DEVICE); maps, helpers and
 * every other program type still report -ENOSYS from there. */
