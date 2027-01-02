/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vfs.c — one ext2 root mount, /dev character devices, and anonymous pipes.
 * (GPLv2)
 *
 * Three node kinds share one open-file table, and the differences between
 * them are worth naming because everything else here follows from them:
 *
 *   - A *file* has a position; read() and write() advance it, and a write
 *     past the end allocates more blocks underneath.
 *   - A *directory* is read as a stream of fixed-size gdirent_t records
 *     rather than raw bytes, so `ls` needs no parser and no allocator.
 *   - A *character device* and a *pipe* have no position at all: the offset
 *     is meaningless and is never advanced.
 *
 * Pipes are also the only nodes here that can block.  A reader sleeps until
 * there are bytes or every writer has gone away (that is end-of-file); a
 * writer sleeps until there is room or every reader has gone away (that is
 * SIGPIPE).  Both conditions are decided purely by the reference counts the
 * open-file table already maintains, which is why closing the write end of a
 * pipeline is what makes the reader finish.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/vfs.h>
#include <gnos/bpf.h>
#include <gnos/kernfs.h>
#include <gnos/namespace.h>
#include <gnos/pagecache.h>
#include <gnos/heap.h>
#include <gnos/smp.h>
#include <gnos/dcache.h>
#include <gnos/cgroup.h>
#include <gnos/ext2.h>
#include <gnos/fatfs_vfs.h>
#include <gnos/iso9660.h>
#include <gnos/proc.h>
#include <gnos/procfs.h>
#include <gnos/debugfs.h>
#include <gnos/sysfs.h>
#include <gnos/tmpfs.h>
#include <gnos/sock.h>
#include <gnos/netlink.h>
#include <gnos/unix.h>
#include <gnos/kstring.h>
#include <gnos/debugcon.h>
#include <gnos/inotify.h>
#include <gnos/syscall.h>

void vfs_kernfs_init(void);
int devtmpfs_readdir(const char *mntrel, uint32_t pos, char *name, uint8_t *dt);
static uint8_t dev_kind_to_dt(int kind);
static tmpfs_t *vfs_route_tmpfs(const char *abs, char *rel);
static int      pipe_holds_rd(int flags);
static int      pipe_holds_wr(int flags);
static int      dev_symlink_readdir(const char *dir, uint32_t want, uint32_t *idx,
                                    char *name, uint8_t *dt);
int             vfs_dev_symlink_remove(const char *path);

typedef struct {
    int      used;
    int      named;   /* 1 = a tmpfs FIFO owns this buffer.  Its directory
                       * entry outlives every descriptor, so only unlink()
                       * may start the release. */
    int      fds;     /* open-file descriptions on a named FIFO */
    int      zombie;  /* unlinked while still open: recycle on last close */
    int      readers; /* references held on the read end  */
    int      writers; /* references held on the write end */
    uint32_t head, tail, count;
    uint8_t  buf[VFS_PIPE_CAP];
} pipe_t;

typedef struct {
    int        refs; /* 0 == this slot is free */
    vfs_node_t node;
    uint64_t   pos;
    int        flags;
    char       path[VFS_PATH_MAX]; /* absolute path this descriptor names */
    uint64_t   mnt_id; /* mount id resolved at open; statx(STATX_MNT_ID) and
                        * /proc/<pid>/fdinfo's "mnt_id:" report this, which is
                        * how systemd's path_is_mount_point() tells a mount
                        * point from a plain directory under it. */
} vfs_file_t;

/* Storage for the boot volume, plus "which volume sits at / right now": the
 * pointer is what pivot_root(2) swings.  After a pivot the new root is some
 * mounted volume's own instance, while this storage survives as the mount at
 * put_old.  Swap keeps using the boot volume, because that is where the file
 * it opened at boot lives. */
static ext2_fs_t  g_boot_fs;

#define MAX_MOUNTS 64
#define MT_TMPFS   1
#define MT_CGROUP  2
#define MT_EXT2    3 /* an ext2/ext4 volume from a block device */
#define MT_FAT     4 /* a FAT12/16/32 volume from a block device */
#define MT_ISO     5 /* a read-only ISO9660 volume (CD-ROM) */
#define MT_DEV     6 /* devtmpfs: /dev backed by the live device registry */
#define MT_BIND    7 /* bind mount: mnt is the target, src is the source path */
#define MT_DEVPTS  8 /* devpts: the /dev/pts subtree served at mnt */

/* A mount that exists but is attached nowhere: fsmount(2) hands one out and
 * move_mount(2) later gives it a path.  Its name starts with a byte no path
 * can, so every prefix router (tmpfs, ext2, fat, iso, cgroup, mount-id
 * lookup) ignores it without needing a special case -- only pivot_root, which
 * mangles paths wholesale, has to skip it explicitly. */
#define MOUNT_DETACHED '\001'

typedef struct {
    char     mnt[GNUOS_PATH_MAX];
    int      type;
    tmpfs_t *fs;      /* MT_TMPFS payload; NULL for MT_CGROUP/MT_EXT2 */
    ext2_fs_t *e2;    /* MT_EXT2 payload: this mount's own instance, heap
                       * allocated so any number of volumes can be mounted
                       * at once.  NULL for every other type. */
    int      e2_owned; /* 0 for the boot storage, which pivot_root hands to a
                        * mount but which must never be freed by umount */
    char     src[GNUOS_PATH_MAX]; /* MT_BIND: absolute source path */
    uint64_t id;        /* unique, monotonic; survives array compaction */
    uint64_t parent_id; /* parent mount id; 1 = the root mount */
    uint32_t flags;     /* MS_* ; see sysnum.h */
    char     data[256]; /* mount(2) data= string (tmpfs size=, ...) */
    int      refs;      /* open_tree handles + links hold a ref */
} gfs_mount_t;

/* ---- mount namespaces -----------------------------------------------
 *
 * Everything above is per-namespace state: the mount table, which volume sits
 * at "/" and whether "/" is tmpfs.  One vfs_mntns_t is one namespace's whole
 * view of the tree, so unshare(CLONE_NEWNS) copies the struct and the two
 * processes stop seeing each other's mounts -- which is the entire meaning of
 * a mount namespace.
 *
 * 68 KiB per namespace (MAX_MOUNTS times two 4 KiB paths) is why they are
 * heap allocated and refcounted rather than static: an embedder that never
 * unshares pays nothing.
 *
 * The boot namespace is this struct, statically allocated; proc/sysfs/debugfs
 * stay global singletons on purpose (see the registry) and bind mounts record
 * a path rather than a pinned vnode, so neither travels with the copy.  Both
 * are limits of this kernel, stated rather than hidden.
 */
typedef struct vfs_mntns {
    int         refs;
    int         count;   /* entries in use in mt[] */
    int         root_ok; /* "/" is a mounted volume */
    ext2_fs_t  *root_fs; /* volume at "/" (boot volume unless pivoted) */
    tmpfs_t    *root_tfs;/* non-NULL when "/" is tmpfs */
    gfs_mount_t mt[MAX_MOUNTS];
} vfs_mntns_t;

/* Parameterless namespace hints for the slices of this file that run before a
 * process exists (early boot) or inside a namespace-agnostic helper. */
static vfs_mntns_t  g_init_mntns = {.refs = 1};
static vfs_mntns_t *g_ns_override; /* self-test / explicit switch */

static vfs_mntns_t *mntns_cur(void)
{
    if (g_ns_override)
        return g_ns_override;
    proc_t *p = proc_current();
    if (p && p->nsproxy && p->nsproxy->mnt_ns && p->nsproxy->mnt_ns->root_mount)
        return (vfs_mntns_t *)p->nsproxy->mnt_ns->root_mount;
    return &g_init_mntns;
}

/* The three names the rest of this file has always used, now routed through
 * the current namespace instead of being file-static. */
#define g_mounts      (mntns_cur()->mt)
#define g_mount_count (mntns_cur()->count)
#define g_root_ok     (mntns_cur()->root_ok)
#define g_root_fs     (mntns_cur()->root_fs)
#define g_root_tfs    (mntns_cur()->root_tfs)

/* Live-volume registry lives with the sync code far below; the namespace
 * teardown path needs it first. */
static void vol_register(ext2_fs_t *fs);
static void vol_unregister(ext2_fs_t *fs);

static int mount_is_detached(int i)
{
    return g_mounts[i].mnt[0] == MOUNT_DETACHED;
}

/* Name a freshly built entry.  An empty path means "detached": live but
 * unreachable until move_mount(2) attaches it. */
static void mount_set_name(int idx, const char *path)
{
    if (!path || !path[0]) {
        g_mounts[idx].mnt[0] = MOUNT_DETACHED;
        g_mounts[idx].mnt[1] = 0;
        return;
    }
    strncpy(g_mounts[idx].mnt, path, GNUOS_PATH_MAX - 1);
    g_mounts[idx].mnt[GNUOS_PATH_MAX - 1] = 0;
}


void *vfs_mntns_current(void)
{
    return mntns_cur();
}

/* Snapshot of everything a namespace is.  The mount *instances* (tmpfs trees,
 * ext2 volumes) are shared, not copied -- copying them would duplicate the
 * data, and Linux does not either; they carry their own refcounts. */
void *vfs_mntns_clone(void *from)
{
    vfs_mntns_t *src = from ? (vfs_mntns_t *)from : mntns_cur();
    vfs_mntns_t *ns  = kmalloc(sizeof(*ns));
    if (!ns)
        return NULL;
    memcpy(ns, src, sizeof(*ns));
    ns->refs = 1;
    for (int i = 0; i < ns->count; i++)
        if (ns->mt[i].type == MT_EXT2 && ns->mt[i].e2 && ns->mt[i].e2_owned)
            ns->mt[i].e2->ns_refs++;
    return ns;
}

void vfs_mntns_hold(void *ns)
{
    if (ns)
        ((vfs_mntns_t *)ns)->refs++;
}

/* Release one reference; the last one drops the mount instances the table
 * still holds, so a namespace that exits does not leak its volumes. */
void vfs_mntns_put(void *ns)
{
    vfs_mntns_t *n = (vfs_mntns_t *)ns;
    if (!n || n == &g_init_mntns)
        return;
    if (--n->refs > 0)
        return;
    for (int i = 0; i < n->count; i++) {
        if (n->mt[i].type == MT_EXT2 && n->mt[i].e2 && n->mt[i].e2_owned) {
            if (--n->mt[i].e2->ns_refs <= 0) {
                vol_unregister(n->mt[i].e2);
                kfree(n->mt[i].e2);
            }
        }
    }
    /* 回收私有命名空间独占的 tmpfs 实例（去重，避免同一实例被多路径引用时重复释放）。 */
    tmpfs_t *freed[64];
    int      nf = 0;
    if (n->root_tfs)
        freed[nf++] = n->root_tfs;
    for (int i = 0; i < n->count; i++) {
        if (n->mt[i].type != MT_TMPFS || !n->mt[i].fs)
            continue;
        tmpfs_t *tfs = n->mt[i].fs;
        int      seen = 0;
        for (int k = 0; k < nf; k++)
            if (freed[k] == tfs) { seen = 1; break; }
        if (!seen && nf < 64) {
            freed[nf++] = tfs;
            tmpfs_destroy(tfs);
        }
    }
    if (n->root_tfs)
        tmpfs_destroy(n->root_tfs);
    kfree(n);
}

/* Enter a namespace for the calling context.  NULL returns to whatever the
 * process' nsproxy names (the normal path); a non-NULL value is for the
 * self-test and for kernel threads that deliberately work on another view. */
void vfs_mntns_switch(void *ns)
{
    g_ns_override = (vfs_mntns_t *)ns;
}

/* Root mounted as tmpfs instead of ext2: pivot_root(2) sets it when the new
 * root is a tmpfs mount, and "/" then resolves through that instance.  It is
 * per-namespace, so one namespace can pivot without moving another's root. */


/* Root-image filesystem for the swap backing file (mm/swap.c).  NULL when
 * the image is not mounted. */
void *vfs_root_image(void)
{
    /* Deliberately the *boot* volume: the swap file found at boot lives on
     * this instance, and a later pivot_root must not move the backing store
     * out from under the pages already parked on it. */
    return g_boot_fs.inodes_count ? &g_boot_fs : NULL;
}

/* The flat /dev registry.  It used to be a fixed VFS_MAX_DEV array, which
 * made pty slaves and driver-probed devices compete for 128 slots; it now
 * grows on the kernel heap by doubling (dev_table_reserve).  Resolution is by
 * name and every caller copies the entry out immediately, so a krealloc that
 * moves the table is invisible to open descriptors. */
static vfs_node_t *g_dev;
static unsigned    g_dev_count;
static unsigned    g_dev_cap;
#define DEV_TABLE_INIT 64u
/* DEV_SYMLINK_MAX_PATH is gone: link paths and targets now live in
 * heap-allocated strings, so the only bound is the path buffer callers
 * already resolve into (GNUOS_PATH_MAX). */

static vfs_file_t g_files[VFS_MAX_FILES];
static pipe_t     g_pipes[VFS_MAX_PIPES];
/* Named FIFOs get their own budget.  They used to draw from g_pipes, and a
 * FIFO holds its buffer from mkfifo() until unlink(): sixteen mkfifo() calls
 * emptied the sixteen-slot anonymous pool, which is what g_spawn() takes its
 * close-on-exec error pipe from -- so creating FIFOs could stop the system
 * from exec'ing anything.  Separate arrays make that impossible by shape. */
static pipe_t     g_fifos[VFS_MAX_FIFOS];

/* Map the ext2 driver's failure codes onto the errno the caller expects. */
static int fs_errno(int e)
{
    switch (e) {
    case EXT2_OK:
        return 0;
    case EXT2_ENOENT:
        return -E_NOENT;
    case EXT2_EEXIST:
        return -E_EXIST;
    case EXT2_ENOSPC:
        return -E_NOSPC;
    case EXT2_ENOTDIR:
        return -E_NOTDIR;
    case EXT2_ENOTEMPTY:
        return -E_NOTEMPTY;
    case EXT2_EISDIR:
        return -E_ISDIR;
    case EXT2_EROFS:
        return -E_ROFS;
    default:
        return -E_INVAL;
    }
}

/* ---- the ext2 mount --------------------------------------------------- */
/* The volume an ext2 node came from.  One instance per mount point means the
 * ops cannot name a filesystem; the node has to remember it.  The fallback
 * covers nodes built before this field existed (there are none at runtime,
 * but a NULL here would otherwise be a crash rather than a wrong read). */
static ext2_fs_t *node_vol(const vfs_node_t *n)
{
    return n->vol ? (ext2_fs_t *)n->vol : g_root_fs;
}

static int32_t fs_node_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    if (off > 0xFFFFFFFFULL)
        return 0;
    return (int32_t)ext2_read(node_vol(n), &n->e2, (uint32_t)off, buf, len);
}

static int32_t fs_node_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    if (off > 0xFFFFFFFFULL)
        return -E_INVAL;

    uint32_t w = ext2_write(node_vol(n), &n->e2, (uint32_t)off, buf, len);
    if (!w)
        return len ? -E_NOSPC : 0;

    n->size = n->e2.size;
    return (int32_t)w;
}

static const vfs_ops_t g_fs_ops = {.read = fs_node_read, .write = fs_node_write};

/*
 * Reading a directory yields whole gdirent_t records.  The offset is a byte
 * count like any other, so lseek() and a plain sequence of read() calls both
 * work; we just divide it back into a record index.
 */
static int32_t dir_node_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    const uint32_t rec = (uint32_t)sizeof(gdirent_t);

    if (off % rec)
        return -E_INVAL;
    if (len < rec)
        return -E_INVAL;

    uint32_t skip = (uint32_t)(off / rec);
    uint32_t room = len / rec;

    gdirent_t    *out = (gdirent_t *)buf;
    ext2_dir_t    d;
    ext2_dirent_t e;

    ext2_opendir(node_vol(n), n->e2.ino, &d);

    uint32_t seen = 0, got = 0;
    while (got < room && ext2_readdir(&d, &e)) {
        if (seen++ < skip)
            continue;

        int i = 0;
        while (i < GDIRENT_NAME - 1 && e.name[i]) {
            out[got].name[i] = e.name[i];
            i++;
        }
        while (i < GDIRENT_NAME)
            out[got].name[i++] = 0;

        out[got].size = e.size;
        out[got].kind = ext2_is_dir(&e) ? GK_DIR : GK_FILE;
        got++;
    }

    return (int32_t)(got * rec);
}

static int32_t dir_node_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    (void)len;
    return -E_ISDIR;
}

static const vfs_ops_t g_dir_ops = {.read = dir_node_read, .write = dir_node_write};

/* ---- pipes ------------------------------------------------------------ */

/* A pipe read has two things to get right that the plain vfs_ops_t.read hook
 * cannot express, because it is handed nothing but the node:
 *
 *   1. O_NONBLOCK.  An empty pipe must answer -EAGAIN instead of parking.
 *      GLib's GMainContext wakeup is exactly such a pipe, drained by
 *
 *          do res = read (wakeup->fds[0], &b, sizeof b);
 *          while (res == -1 && errno == EINTR);
 *
 *      so a kernel that parks there makes that loop unreturnable and every
 *      synchronous GDBus call in the tree hangs with it (that is what wedged
 *      xfce4-session: xfconf's GDBusProxy::initable_init).  Reporting
 *      -E_INTR instead is no better -- GLib treats EINTR as "retry", so the
 *      loop spins forever rather than terminating.
 *
 *   2. The wakeup.  Test-and-sleep has to be atomic against the writer, and
 *      `cli` is not: it masks interrupts on this core only, while the writer
 *      runs on another one.  A writer that stored its byte and called
 *      sched_wake_reason(WAIT_PIPE) before this core reached its PROC_BLOCKED
 *      store woke a task that was still running -- the wakeup was dropped and
 *      the reader then slept forever.  That is the "does not *reliably*
 *      terminate" in tools/build-gdbus-fix.sh: sometimes the race is won.
 *      Both sides therefore run under g_proc_lock, the lock the waker takes,
 *      and the condition test, the PROC_BLOCKED store and the stack switch
 *      form one unbroken critical section (sched_park_locked). */
static int32_t pipe_node_read_f(vfs_node_t *n, uint64_t off, void *buf, uint32_t len, int flags)
{
    (void)off;

    pipe_t  *p        = (pipe_t *)n->priv;
    uint8_t *d        = (uint8_t *)buf;
    int      nonblock = (flags & O_NONBLOCK) != 0;
    uint32_t n2       = 0;

    if (!p || !len)
        return 0;

    for (;;) {
        proc_t *me;

        spin_lock_irq(&g_proc_lock);

        if (p->count > 0)
            break; /* data is there; the copy below runs under this lock */

        if (p->writers == 0) { /* nobody left to send anything */
            spin_unlock_irq(&g_proc_lock);
            return 0;
        }
        if (nonblock) {
            spin_unlock_irq(&g_proc_lock);
            return -E_AGAIN; /* POSIX: empty and O_NONBLOCK */
        }

        me = proc_current();
        if (!me || proc_pending_signals(me)) {
            spin_unlock_irq(&g_proc_lock);
            return -E_INTR;
        }

        /* Publish "asleep on this pipe" and switch away without ever dropping
         * g_proc_lock in between: a writer that takes the lock from here on
         * finds PROC_BLOCKED, and no second core can pick the task up from a
         * stale saved_rsp while this one is still in its stack.  Returns with
         * the lock released. */
        me->wait_reason = WAIT_PIPE;
        me->state       = PROC_BLOCKED;
        sched_park_locked();
        /* Woken by a writer or by a close: re-test everything. */
    }

    while (n2 < len && p->count) {
        d[n2++] = p->buf[p->tail];
        p->tail = (p->tail + 1) % VFS_PIPE_CAP;
        p->count--;
    }

    sched_wake_reason_locked(WAIT_PIPE); /* a blocked writer has room now */
    spin_unlock_irq(&g_proc_lock);

    return (int32_t)n2;
}

static int32_t pipe_node_write_f(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len,
                                 int flags)
{
    (void)off;

    pipe_t        *p        = (pipe_t *)n->priv;
    const uint8_t *s        = (const uint8_t *)buf;
    uint32_t       done     = 0;
    int            nonblock = (flags & O_NONBLOCK) != 0;

    if (!p || !len)
        return 0;

    for (;;) {
        proc_t *me;

        spin_lock_irq(&g_proc_lock);

        if (p->readers == 0) {
            spin_unlock_irq(&g_proc_lock);
            /* Writing into a pipe with no reader is the classic broken
             * pipe; the default action of SIGPIPE ends the writer. */
            me = proc_current();
            if (me)
                proc_signal(me, SIGPIPE);
            return done ? (int32_t)done : -E_PIPE;
        }

        if (p->count < VFS_PIPE_CAP) {
            while (done < len && p->count < VFS_PIPE_CAP) {
                p->buf[p->head] = s[done++];
                p->head         = (p->head + 1) % VFS_PIPE_CAP;
                p->count++;
            }
            sched_wake_reason_locked(WAIT_PIPE);
            spin_unlock_irq(&g_proc_lock);
            if (done == len)
                return (int32_t)done;
            continue; /* filled to CAP with bytes left: ask again below */
        }

        if (nonblock) {
            spin_unlock_irq(&g_proc_lock);
            return done ? (int32_t)done : -E_AGAIN;
        }

        me = proc_current();
        if (!me || proc_pending_signals(me)) {
            spin_unlock_irq(&g_proc_lock);
            return done ? (int32_t)done : -E_INTR;
        }

        me->wait_reason = WAIT_PIPE;
        me->state       = PROC_BLOCKED;
        sched_park_locked();
    }
}

/* The flagless shapes the node-level callers (path walkers, in-kernel
 * readers) use: blocking semantics, exactly as before. */
static int32_t pipe_node_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    return pipe_node_read_f(n, off, buf, len, 0);
}

static int32_t pipe_node_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    return pipe_node_write_f(n, off, buf, len, 0);
}

static const vfs_ops_t g_pipe_ops = {.read    = pipe_node_read,
                                     .write   = pipe_node_write,
                                     .read_f  = pipe_node_read_f,
                                     .write_f = pipe_node_write_f};

/* A named FIFO is a tmpfs node whose priv is a pipe buffer from the same
 * pool vfs_pipe() uses.  The ops are the ones above, so read/write on an
 * opened FIFO behave exactly like the two ends of an anonymous pipe. */
void *vfs_fifo_alloc(void)
{
    for (int i = 0; i < VFS_MAX_FIFOS; i++)
        if (!g_fifos[i].used) {
            pipe_t *p = &g_fifos[i];
            p->used    = 1;
            p->named   = 1;
            p->fds     = 0;
            p->zombie  = 0;
            /* A FIFO just created has nobody on either end: that is what
             * makes read() see EOF and write() see EPIPE until somebody
             * opens it.  open() adds the ends, vfs_file_unref() removes
             * them, and only vfs_fifo_free() ever clears the buffer. */
            p->readers = 0;
            p->writers = 0;
            p->head = p->tail = p->count = 0;
            return p;
        }
    return NULL;
}

void vfs_fifo_free(void *pipe)
{
    if (!pipe)
        return;
    pipe_t *p = (pipe_t *)pipe;
    /* unlink() drops the directory entry, not the FIFO itself: a reader that
     * still holds an fd has to keep reading this buffer (POSIX: an unlinked
     * FIFO lives until the last descriptor closes).  Defer the recycle and
     * let the last close do it.  node_free() clears the tmpfs pointer, so
     * nothing else can reach this slot in the meantime. */
    if (p->fds > 0) {
        p->zombie = 1;
        return;
    }
    p->used = 0;
    p->named = 0;
    p->fds = p->zombie = 0;
    p->readers = p->writers = 0;
    p->head = p->tail = p->count = 0;
}

const vfs_ops_t *vfs_fifo_ops(void)
{
    return &g_pipe_ops;
}

int vfs_init(uint8_t *img, uint32_t img_size)
{
    memset(&g_boot_fs, 0, sizeof(g_boot_fs));
    if (g_dev) {
        kfree(g_dev);
        g_dev = NULL;
    }
    memset(g_files, 0, sizeof(g_files));
    memset(g_pipes, 0, sizeof(g_pipes));
    g_dev_count = 0;
    g_dev_cap   = 0;
    vfs_kernfs_init();

    g_root_fs = &g_boot_fs;
    g_root_ok = ext2_mount(&g_boot_fs, img, img_size);
    if (g_root_ok)
        vol_register(&g_boot_fs);
    else {
        dbg_puts("VFS: initrd is not an ext2/ext3 volume\r\n");
        return 0;
    }

    dbg_puts("VFS: mounted ext2 read/write on / (");
    dbg_puts_dec(g_boot_fs.blocks_count);
    dbg_puts(" blocks, ");
    dbg_puts_dec(g_boot_fs.block_size);
    dbg_puts(" bytes/block, ");
    dbg_puts_dec(g_boot_fs.inodes_count);
    dbg_puts(" inodes)\r\n");

    return 1;
}

/* ---- /dev ------------------------------------------------------------- */
/* Make room for `need` entries, doubling from DEV_TABLE_INIT.  New slots are
 * zeroed so a later vfs_dev_set_perm()/unregister never touches garbage. */
static int dev_table_reserve(unsigned need)
{
    if (need <= g_dev_cap)
        return 0;
    unsigned ncap = g_dev_cap ? g_dev_cap : DEV_TABLE_INIT;
    while (ncap < need) {
        if (ncap > (1u << 24))
            return -E_NOMEM;
        ncap <<= 1;
    }
    vfs_node_t *p = krealloc(g_dev, (size_t)ncap * sizeof(*p));
    if (!p)
        return -E_NOMEM;
    memset(p + g_dev_cap, 0, (size_t)(ncap - g_dev_cap) * sizeof(*p));
    g_dev     = p;
    g_dev_cap = ncap;
    return 0;
}

static int register_dev(const char *name, const vfs_ops_t *ops, void *priv, int kind, uint64_t size,
                        uint32_t rdev)
{
    int rr = dev_table_reserve(g_dev_count + 1);
    if (rr < 0)
        return rr;

    for (unsigned i = 0; i < g_dev_count; i++) {
        if (strcmp(g_dev[i].name, name) == 0) {
            dbg_puts("VFS: duplicate /dev/");
            dbg_puts(name);
            dbg_puts("\r\n");
            return -E_EXIST;
        }
    }

    vfs_node_t *n = &g_dev[g_dev_count++];
    strncpy(n->name, name, VFS_NAME_MAX - 1);
    n->name[VFS_NAME_MAX - 1] = 0;
    n->kind                   = kind;
    n->size                   = size;
    n->ops                    = ops;
    n->priv                   = priv;
    n->rdev                   = rdev;
    /* Device nodes default to root-owned 0666; a driver that wants tighter
     * (or looser) ownership records it through vfs_dev_set_perm(). */
    n->mode = 0666;
    n->uid  = 0;
    n->gid  = 0;

    dbg_puts("VFS: registered /dev/");
    dbg_puts(n->name);
    dbg_puts("\r\n");
    return 0;
}

/* Record a /dev node's ownership and mode (from the chrdev registry). */
/* Linux encodes a small device number as minor in the low byte, major in the
 * bits above it; new_encode_dev() in register_dev() adds the high minor bits
 * above bit 19.  Decode the same shape so mknod's third argument matches what
 * stat(2) reports and what the drivers registered. */
static uint32_t dev_decode_major(uint64_t dev)
{
    return (uint32_t)((dev >> 8) & 0xfff);
}

static uint32_t dev_decode_minor(uint64_t dev)
{
    return (uint32_t)((dev & 0xff) | ((dev >> 12) & 0xfffff00));
}

int vfs_mknod(const char *path, uint32_t mode, uint64_t dev)
{
    /* S_IFIFO: a named FIFO lives in a tmpfs mount (systemd's ListenFIFO=
     * creates /run/initctl with mkfifo).  It is a real pipe node -- open()
     * yields the same g_pipe_ops an anonymous pipe uses -- not a regular
     * file pretending to be one. */
    if ((mode & 0xF000) == 0x1000) {
        char     rel[GNUOS_PATH_MAX];
        tmpfs_t *tfs = vfs_route_tmpfs(path, rel);
        if (!tfs)
            return -E_NODEV;
        return tmpfs_create_fifo(tfs, rel, mode & 07777);
    }

    char       name[VFS_NAME_MAX];
    uint32_t   maj  = dev_decode_major(dev);
    uint32_t   min  = dev_decode_minor(dev);
    uint32_t   rdev = (min & 0xff) | (maj << 8) | ((min & ~0xffu) << 12);
    int        kind;
    int        found = 0;
    vfs_node_t src;

    if (!path || strncmp(path, "/dev/", 5) != 0)
        return -EINVAL;
    const char *rel = path + 5;
    if (!*rel || strlen(rel) >= sizeof name)
        return -EINVAL;
    memcpy(name, rel, strlen(rel) + 1);

    /* S_IFCHR = 0x2000, S_IFBLK = 0x6000 (Linux asm/stat.h). */
    if ((mode & 0xf000) == 0x2000)
        kind = VFS_CHARDEV;
    else if ((mode & 0xf000) == 0x6000)
        kind = VFS_BLOCKDEV;
    else
        return -EINVAL; /* FIFOs/sockets are not device nodes here */

    /* The driver owns the behaviour; we only give its node another name. */
    for (unsigned i = 0; i < g_dev_count; i++) {
        if (g_dev[i].rdev == rdev && g_dev[i].kind == kind) {
            src   = g_dev[i];
            found = 1;
            break;
        }
    }
    if (!found)
        return -ENODEV;

    int r = register_dev(name, src.ops, src.priv, kind, src.size, rdev);
    if (r < 0)
        return r;
    return vfs_dev_set_perm(name, (uint16_t)(mode & 07777), src.uid, src.gid);
}

int vfs_dev_set_perm(const char *name, uint16_t mode, uint32_t uid, uint32_t gid)
{
    for (unsigned i = 0; i < g_dev_count; i++) {
        if (strcmp(g_dev[i].name, name) != 0)
            continue;
        g_dev[i].mode = mode;
        g_dev[i].uid  = uid;
        g_dev[i].gid  = gid;
        return 0;
    }
    return -E_NOENT;
}

int vfs_register_devnum(const char *name, const vfs_ops_t *ops, void *priv, uint32_t maj,
                        uint32_t min)
{
    /* Linux's new_encode_dev() */
    uint32_t rdev = (min & 0xff) | (maj << 8) | ((min & ~0xffu) << 12);
    return register_dev(name, ops, priv, VFS_CHARDEV, 0, rdev);
}

int vfs_register_dev(const char *name, const vfs_ops_t *ops, void *priv)
{
    return register_dev(name, ops, priv, VFS_CHARDEV, 0, 0);
}

int vfs_register_blkdev(const char *name, const vfs_ops_t *ops, void *priv, uint64_t size)
{
    return register_dev(name, ops, priv, VFS_BLOCKDEV, size, 0);
}

int vfs_register_blkdevnum(const char *name, const vfs_ops_t *ops, void *priv, uint64_t size,
                           uint32_t maj, uint32_t min)
{
    /* Linux's new_encode_dev(), the same shape vfs_register_devnum() uses. */
    uint32_t rdev = (min & 0xff) | (maj << 8) | ((min & ~0xffu) << 12);
    return register_dev(name, ops, priv, VFS_BLOCKDEV, size, rdev);
}

int vfs_unregister_dev(const char *name)
{
    for (unsigned i = 0; i < g_dev_count; i++) {
        if (strcmp(g_dev[i].name, name) != 0)
            continue;
        /* Close the hole by moving the last entry down.  Nothing holds an
         * index into this table across a call -- resolution is by name -- so
         * the reshuffle is invisible.  A descriptor already open on the node
         * keeps working: vfs_file_t carries its own copy of the node. */
        g_dev[i] = g_dev[--g_dev_count];
        return 0;
    }
    return -E_NOENT;
}

static vfs_node_t *dev_lookup(const char *name)
{
    for (unsigned i = 0; i < g_dev_count; i++)
        if (strcmp(g_dev[i].name, name) == 0)
            return &g_dev[i];
    return NULL;
}

/* ---- kernfs adapters: every pseudo filesystem shares the same tree ----
 * The generators keep their own public entry points; these thin wrappers
 * adapt them to kernfs's (abs, rel, follow) callback shape. */
static int kfn_proc_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)rel; (void)follow;
    return procfs_resolve(abs, out);
}
static int kfn_proc_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)rel;
    return procfs_readdir(abs, idx, name, dt);
}

static int kfn_debug_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)rel; (void)follow;
    return debugfs_resolve(abs, out);
}
static int kfn_debug_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)rel;
    return debugfs_readdir(abs, idx, name, dt);
}

static int kfn_sys_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)rel;
    return sysfs_resolve(abs, out, follow);
}
static int kfn_sys_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)rel;
    return sysfs_readdir(abs, idx, name, dt);
}

static int kfn_cgroup_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)abs; (void)follow;
    return cgfs_resolve(rel, out);
}
static int kfn_cgroup_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)abs;
    return cgfs_readdir(rel, idx, name, dt);
}

/* A device name may carry a '/', e.g. "dri/card0" or "pts/3".  Those
 * components are implicit directories under the flat /dev registry; this
 * helper says whether `p` (relative to /dev, no leading slash) is such a
 * directory.  "shm" and "pts" are always present as mount points even before
 * systemd mounts anything on them -- Linux's devtmpfs exposes them too. */
static int dev_is_implicit_dir(const char *p)
{
    if (!p || !*p)
        return 1;
    if (strcmp(p, "shm") == 0 || strcmp(p, "pts") == 0)
        return 1;
    size_t plen = strlen(p);
    for (unsigned i = 0; i < g_dev_count; i++) {
        const char *n = g_dev[i].name;
        if (strncmp(n, p, plen) == 0 && n[plen] == '/')
            return 1;
    }
    return 0;
}

/* Copy the last component of a '/'-separated name into `out`. */
static void dev_leaf_name(const char *p, char *out)
{
    const char *leaf = p;
    for (const char *q = p; *q; q++)
        if (*q == '/')
            leaf = q + 1;
    size_t n = strlen(leaf);
    if (n >= VFS_NAME_MAX)
        n = VFS_NAME_MAX - 1;
    memcpy(out, leaf, n);
    out[n] = 0;
}

static int kfn_dev_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)abs;
    (void)follow;
    if (!strcmp(rel, "/")) {
        memset(out, 0, sizeof(*out));
        strncpy(out->name, "dev", VFS_NAME_MAX - 1);
        out->kind = VFS_DIR;
        out->mode = 0755;
        return 0;
    }
    const char *p = rel + 1;
    vfs_node_t *d = dev_lookup(p);
    if (d) {
        *out = *d;
        dev_leaf_name(p, out->name);
        return 0;
    }
    if (dev_is_implicit_dir(p)) {
        memset(out, 0, sizeof(*out));
        dev_leaf_name(p, out->name);
        out->kind = VFS_DIR;
        out->mode = 0755;
        return 0;
    }
    return -E_NOENT;
}
static int kfn_dev_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)abs;
    return devtmpfs_readdir(rel, idx, name, dt);
}

/* systemd mounts several LSM/pseudo filesystems it only needs to exist as
 * empty directories (securityfs, smackfs, pstore, bpf).  One shared pair of
 * callbacks serves them all: the root is a directory, every child is absent
 * until a real generator is written for it. */
static void kfn_emptyfs_root_name(const char *abs, char *name)
{
    const char *leaf = abs;
    for (const char *p = abs; *p; p++)
        if (*p == '/' && p[1])
            leaf = p + 1;
    size_t n = strlen(leaf);
    if (n >= VFS_NAME_MAX)
        n = VFS_NAME_MAX - 1;
    memcpy(name, leaf, n);
    name[n] = 0;
}

static int kfn_emptyfs_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)follow;
    if (rel && strcmp(rel, "/") != 0)
        return -E_NOENT;
    memset(out, 0, sizeof(*out));
    kfn_emptyfs_root_name(abs, out->name);
    out->kind = VFS_DIR;
    out->mode = 0755;
    return 0;
}

static int kfn_emptyfs_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)abs;
    (void)rel;
    if (idx == 0) {
        strcpy(name, ".");
        *dt = 4;
        return 0;
    }
    if (idx == 1) {
        strcpy(name, "..");
        *dt = 4;
        return 0;
    }
    return -E_NOENT;
}

/* devpts is the mount systemd puts on /dev/pts.  GNOS keeps pty slaves in
 * the flat device registry as "pts/N"; devpts must expose the same nodes so
 * mounting it does not hide them.  /dev/pts/ptmx aliases /dev/ptmx. */
static int kfn_devpts_resolve(const char *abs, const char *rel, int follow, vfs_node_t *out)
{
    (void)abs;
    (void)follow;
    if (!rel || strcmp(rel, "/") == 0) {
        memset(out, 0, sizeof(*out));
        strncpy(out->name, "pts", VFS_NAME_MAX - 1);
        out->kind = VFS_DIR;
        out->mode = 0755;
        return 0;
    }
    const char *p = rel + 1;
    if (strchr(p, '/'))
        return -E_NOENT;

    char devname[VFS_NAME_MAX];
    if (strcmp(p, "ptmx") == 0) {
        strncpy(devname, "ptmx", VFS_NAME_MAX - 1);
    } else {
        size_t n = strlen(p);
        if (n + 4 >= VFS_NAME_MAX)
            return -E_NOENT;
        memcpy(devname, "pts/", 4);
        memcpy(devname + 4, p, n + 1);
    }
    vfs_node_t *d = dev_lookup(devname);
    if (!d)
        return -E_NOENT;
    *out = *d;
    strncpy(out->name, p, VFS_NAME_MAX - 1);
    return 0;
}

static int kfn_devpts_readdir(const char *abs, const char *rel, uint32_t idx, char *name, uint8_t *dt)
{
    (void)abs;
    if (rel && strcmp(rel, "/") != 0)
        return -E_NOENT;
    if (idx == 0) {
        strcpy(name, ".");
        *dt = 4;
        return 0;
    }
    if (idx == 1) {
        strcpy(name, "..");
        *dt = 4;
        return 0;
    }
    uint32_t want = idx - 2;
    for (unsigned i = 0; i < g_dev_count; i++) {
        const char *n = g_dev[i].name;
        if (strncmp(n, "pts/", 4) != 0)
            continue;
        const char *rest = n + 4;
        if (!*rest || strchr(rest, '/'))
            continue;
        if (want-- == 0) {
            strncpy(name, rest, VFS_NAME_MAX - 1);
            name[VFS_NAME_MAX - 1] = 0;
            *dt = dev_kind_to_dt(g_dev[i].kind);
            return 0;
        }
    }
    return -E_NOENT;
}

void vfs_kernfs_init(void)
{
    kernfs_init();
    kernfs_register("/proc", kfn_proc_resolve, kfn_proc_readdir);
    kernfs_register("/sys/fs/cgroup", kfn_cgroup_resolve, kfn_cgroup_readdir);
    kernfs_register("/sys", kfn_sys_resolve, kfn_sys_readdir);
    kernfs_register("/debug", kfn_debug_resolve, kfn_debug_readdir);
    kernfs_register("/dev", kfn_dev_resolve, kfn_dev_readdir);
    kernfs_register("/sys/kernel/security", kfn_emptyfs_resolve, kfn_emptyfs_readdir);
    kernfs_register("/sys/fs/smackfs", kfn_emptyfs_resolve, kfn_emptyfs_readdir);
    kernfs_register("/sys/fs/pstore", kfn_emptyfs_resolve, kfn_emptyfs_readdir);
    kernfs_register("/sys/fs/bpf", kfn_emptyfs_resolve, kfn_emptyfs_readdir);
    kernfs_register("/dev/pts", kfn_devpts_resolve, kfn_devpts_readdir);
}

/* ---- mount table ------------------------------------------------------
 * A mount is a filesystem instance attached at an absolute path.  Two
 * kinds exist: a tmpfs instance (its own in-memory tree) and the shared
 * cgroup v2 hierarchy (one global tree, mountable at several paths).
 * Resolution, readdir and the modifying VFS calls consult this table
 * (longest prefix wins) before falling through to the ext2 root or the
 * /proc overlay, exactly the way the VFS already special-cases /proc.
 * There is no generic filesystem registry beyond these two types.
 */

/* Mount IDs are stable identities: the array is compacted by assignment on
 * umount, so nothing may keep a raw index across a call.  id 1 is reserved
 * for the root filesystem ("/") which is not an entry in g_mounts[] — its
 * flags live in g_root_flags.  First real mount therefore gets id 2. */
#define GNOS_ROOT_MOUNT_ID 1
static uint64_t g_next_mount_id = GNOS_ROOT_MOUNT_ID + 1;
static uint32_t g_root_flags   = 0; /* MS_* on the root mount; not per-namespace
 * (a pivoted root keeps the boot root's flag word, which is what the
 * remount path expects to find) */

int vfs_path_is_root_volume(const char *abs)
{
    if (!g_root_ok || g_root_tfs || !abs || abs[0] != '/')
        return 0;

    size_t best = 0;
    for (int i = 0; i < g_mount_count; i++) {
        const char *m  = g_mounts[i].mnt;
        size_t      ml = strlen(m);
        if ((strcmp(abs, m) == 0 || (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) &&
            ml > best)
            best = ml;
    }
    /* Any covering mount -- even another ext2 volume -- is a different
     * inode space than g_fs, so only "nothing covers it" qualifies. */
    return best == 0;
}

/* Scan the current table for a mount id.  Returns the array index or -1.
 * Never cache the returned index across a mount/umount. */
static int __attribute__((unused)) mount_by_id(uint64_t id)
{
    for (int i = 0; i < g_mount_count; i++)
        if (g_mounts[i].id == id)
            return i;
    return -1;
}

/* Longest-prefix mount flags for an absolute path.  Falls back to the root
 * mount flags (id 1) when no explicit mount covers the path. */
static uint32_t __attribute__((unused)) mount_flags_for_path(const char *abs)
{
    uint32_t flags = g_root_flags;
    int      best  = -1;
    for (int i = 0; i < g_mount_count; i++) {
        const char *m = g_mounts[i].mnt;
        size_t      ml = strlen(m);
        if ((strcmp(abs, m) == 0 || (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) &&
            (int)ml > best) {
            best  = (int)ml;
            flags = g_mounts[i].flags;
        }
    }
    return flags;
}

uint32_t vfs_get_mount_flags(const char *abs)
{
    return mount_flags_for_path(abs);
}


static void mount_init_meta(int idx, uint64_t parent_id)
{
    g_mounts[idx].id        = g_next_mount_id++;
    g_mounts[idx].parent_id = parent_id ? parent_id : GNOS_ROOT_MOUNT_ID;
    g_mounts[idx].flags     = 0;
    g_mounts[idx].data[0]   = 0;
    g_mounts[idx].refs      = 0;
}

static vfs_file_t *get(int h); /* defined further down; needed by vfs_file_mnt_id */

/* The mount id an open descriptor belongs to.  Resolved once at open (via
 * mount_id_for_path) and cached in the file slot, so a statx read never
 * re-walks the table and a descriptor's id stays stable across later mounts.
 * This is the same number statx(STATX_MNT_ID) reports and the one systemd's
 * path_is_mount_point() compares between a path and its parent. */
uint64_t vfs_file_mnt_id(int h)
{
    vfs_file_t *f = get(h);
    return f ? f->mnt_id : GNOS_ROOT_MOUNT_ID;
}

/*
 * Block I/O shims.  The device node travels in the blkio ctx (a vfs_node_t *),
 * so these serve every volume equally -- the root one mounted straight from a
 * device by vfs_init_bdev, and each mount point's own instance.  There is no
 * "current device" global to keep in sync, which is what makes several
 * volumes on different devices possible at all. */
static int32_t bfs_blk_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    vfs_node_t *d = (vfs_node_t *)ctx;
    return d->ops->read(d, off, buf, len);
}

static int32_t bfs_blk_write(void *ctx, uint64_t off, const void *buf, uint32_t len)
{
    vfs_node_t *d = (vfs_node_t *)ctx;
    return d->ops->write(d, off, buf, len);
}

/* One ops pair now serves every ext2 volume: the node carries the instance
 * (vfs_node_t.vol), so there is nothing volume-specific left to duplicate.
 * The old g_bfs_* pair existed only to hardcode a second filesystem. */

static uint8_t dev_kind_to_dt(int kind)
{
    return kind == VFS_BLOCKDEV ? 6 /* DT_BLK */
           : kind == VFS_DIR    ? 4 /* DT_DIR */
                                : 2 /* DT_CHR */;
}

/* If `full` (a device name, '/' separated) has an immediate child below
 * directory `dir` (relative to /dev, no leading slash), write that child's
 * name and d_type and return 1.  An intermediate component is a directory,
 * the final one takes the device's own type. */
static int dev_child_name(const char *dir, const char *full, int kind, char *child, uint8_t *dt)
{
    size_t dl = strlen(dir);
    const char *rest;
    if (dl == 0) {
        rest = full;
    } else {
        if (strncmp(full, dir, dl) != 0 || full[dl] != '/')
            return 0;
        rest = full + dl + 1;
    }
    if (!*rest)
        return 0;

    const char *slash = rest;
    while (*slash && *slash != '/')
        slash++;
    size_t cl = (size_t)(slash - rest);
    if (cl >= VFS_NAME_MAX)
        cl = VFS_NAME_MAX - 1;
    memcpy(child, rest, cl);
    child[cl] = 0;
    *dt = (*slash == '/') ? 4 /* DT_DIR */ : dev_kind_to_dt(kind);
    return 1;
}

/* devtmpfs readdir: enumerate the live registry by index.  Device names with
 * a '/' expose their components as directories ("dri/card0" shows "card0"
 * inside "dri"), "shm" and "pts" are always present as mount points, and
 * duplicate components contributed by several devices are emitted once. */
int devtmpfs_readdir(const char *mntrel, uint32_t pos, char *name, uint8_t *dt)
{
    if (pos == 0) {
        strcpy(name, ".");
        *dt = 4;
        return 0;
    }
    if (pos == 1) {
        strcpy(name, "..");
        *dt = 4;
        return 0;
    }
    const char *dir = (mntrel && mntrel[0] == '/') ? mntrel + 1 : (mntrel ? mntrel : "");
    uint32_t    want = pos - 2;
    uint32_t    idx  = 0;

    for (unsigned i = 0; i < g_dev_count; i++) {
        char    cname[VFS_NAME_MAX];
        uint8_t cdt;
        if (!dev_child_name(dir, g_dev[i].name, g_dev[i].kind, cname, &cdt))
            continue;
        int dup = 0;
        for (unsigned j = 0; j < i; j++) {
            char    pname[VFS_NAME_MAX];
            uint8_t pdt;
            if (dev_child_name(dir, g_dev[j].name, g_dev[j].kind, pname, &pdt) &&
                strcmp(pname, cname) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup)
            continue;
        if (idx++ == want) {
            strncpy(name, cname, VFS_NAME_MAX - 1);
            name[VFS_NAME_MAX - 1] = 0;
            *dt                    = cdt;
            return 0;
        }
    }

    if (dev_symlink_readdir(dir, want, &idx, name, dt))
        return 0;

    /* Mount-point directories exist even when nothing is mounted on them. */
    if (!dir[0]) {
        static const char *const synth[] = {"shm", "pts"};
        for (unsigned s = 0; s < 2; s++) {
            int dup = 0;
            for (unsigned j = 0; j < g_dev_count; j++) {
                char    pname[VFS_NAME_MAX];
                uint8_t pdt;
                if (dev_child_name(dir, g_dev[j].name, g_dev[j].kind, pname, &pdt) &&
                    strcmp(pname, synth[s]) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (dup)
                continue;
            if (idx++ == want) {
                strncpy(name, synth[s], VFS_NAME_MAX - 1);
                name[VFS_NAME_MAX - 1] = 0;
                *dt                    = 4;
                return 0;
            }
        }
    }
    return -E_NOENT;
}

/* Longest mount prefix of any type that covers `abs', or 0 if none does.
 *
 * A tmpfs *root* cannot be a table entry ("/" matches everything and would
 * shadow every other mount), so it is a fallback in vfs_route_tmpfs() -- and
 * that fallback has to know whether something else already claims the path,
 * or /old/bin under a pivoted tmpfs root would be looked up in RAM and 404.
 * The mount table is at most eight entries, so this costs nothing. */
static size_t mount_prefix_len(const char *abs)
{
    size_t best = 0;
    for (int i = 0; i < g_mount_count; i++) {
        const char *m  = g_mounts[i].mnt;
        size_t      ml = strlen(m);
        if (ml < 2)
            continue; /* "/" is never an entry */
        if (g_mounts[i].type == MT_BIND && strcmp(m, g_mounts[i].src) == 0)
            continue; /* 自 bind 占位挂载点本身就在当前文件系统上 */
        if ((strcmp(abs, m) == 0 || (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) &&
            ml > best)
            best = ml;
    }
    return best;
}

/* Return the explicit tmpfs mount that owns `abs`, choosing the longest
 * matching mount prefix, and write the path relative to that mount's root
 * into `rel` (always begins with '/').  Returns NULL when `abs` is on no
 * explicit tmpfs mount.  Kept separate from vfs_route_tmpfs() so callers can
 * check a real tmpfs mount before the kernfs pseudo-filesystem layer. */
static tmpfs_t *vfs_route_tmpfs_explicit(const char *abs, char *rel)
{
    tmpfs_t *best    = NULL;
    int      bestlen = -1;
    for (int i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].type != MT_TMPFS)
            continue;
        const char *m  = g_mounts[i].mnt;
        int         ml = (int)strlen(m);
        if (strcmp(abs, m) == 0) {
            if (ml > bestlen) {
                best    = g_mounts[i].fs;
                bestlen = ml;
                rel[0]  = '/';
                rel[1]  = 0;
            }
        } else if (strncmp(abs, m, ml) == 0 && abs[ml] == '/') {
            if (ml > bestlen) {
                best    = g_mounts[i].fs;
                bestlen = ml;
                strncpy(rel, abs + ml, GNUOS_PATH_MAX - 1);
                rel[GNUOS_PATH_MAX - 1] = 0;
            }
        }
    }
    return best;
}

static tmpfs_t *vfs_route_tmpfs(const char *abs, char *rel)
{
    tmpfs_t *best = vfs_route_tmpfs_explicit(abs, rel);
    if (best)
        return best;

    /* A tmpfs root has no mount entry to match (its prefix would be "/",
     * which the loop above cannot express); it is the last resort instead.
     * Every path that no other mount claims belongs to it. */
    if (g_root_tfs && !mount_prefix_len(abs)) {
        strncpy(rel, abs, GNUOS_PATH_MAX - 1);
        rel[GNUOS_PATH_MAX - 1] = 0;
        return g_root_tfs;
    }
    return NULL;
}

/* Is `abs` under a cgroup mount?  Same longest-prefix rule as
 * vfs_route_tmpfs; writes the path relative to that mount's root into
 * `rel`.  Returns 1 (with rel filled) or 0. */
static int vfs_route_cgroup(const char *abs, char *rel)
{
    int bestlen = -1;
    for (int i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].type != MT_CGROUP)
            continue;
        const char *m  = g_mounts[i].mnt;
        int         ml = (int)strlen(m);
        if (strcmp(abs, m) == 0) {
            if (ml > bestlen) {
                bestlen = ml;
                rel[0]  = '/';
                rel[1]  = 0;
            }
        } else if (strncmp(abs, m, ml) == 0 && abs[ml] == '/') {
            if (ml > bestlen) {
                bestlen = ml;
                strncpy(rel, abs + ml, GNUOS_PATH_MAX - 1);
                rel[GNUOS_PATH_MAX - 1] = 0;
            }
        }
    }
    return bestlen >= 0;
}

int vfs_mount_tmpfs_data(const char *path, const char *data)
{
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;
    for (int i = 0; i < g_mount_count; i++)
        if (!mount_is_detached(i) && strcmp(g_mounts[i].mnt, path) == 0)
            return -E_EXIST;
    tmpfs_t *fs = tmpfs_create();
    if (!fs)
        return -E_NOSPC;

    uint64_t size_bytes = 0;
    tmpfs_parse_data(data, &size_bytes);
    if (size_bytes)
        tmpfs_set_size_limit(fs, size_bytes);

    mount_set_name(g_mount_count, path);
    g_mounts[g_mount_count].type                    = MT_TMPFS;
    g_mounts[g_mount_count].fs                      = fs;
    mount_init_meta(g_mount_count, 0);
    if (data) {
        strncpy(g_mounts[g_mount_count].data, data, 255);
        g_mounts[g_mount_count].data[255] = 0;
    }
    g_mount_count++;
    dcache_flush(); /* a now-shadowed cached resolve must not win */
    return 0;
}

int vfs_mount_tmpfs(const char *path)
{
    return vfs_mount_tmpfs_data(path, NULL);
}

int vfs_mount_devtmpfs(const char *path)
{
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;
    for (int i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].mnt, path) == 0) {
            /* The boot path already exposes devtmpfs at /dev; a later
             * mount(2) of the same type there (systemd does this) succeeds
             * idempotently instead of failing with EBUSY/EEXIST. */
            if (g_mounts[i].type == MT_DEV) {
                if (strcmp(path, "/dev") == 0)
                    kernfs_mount("/dev");
                return 0;
            }
            return -E_EXIST;
        }
    }

    strncpy(g_mounts[g_mount_count].mnt, path, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].mnt[GNUOS_PATH_MAX - 1] = 0;
    g_mounts[g_mount_count].type                    = MT_DEV;
    g_mounts[g_mount_count].fs                      = NULL;
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    /* devtmpfs_init built the tree early; mount(2) exposes it at /dev.
     * A mount at any other path keeps the entry in the mount table only. */
    if (strcmp(path, "/dev") == 0)
        kernfs_mount("/dev");
    dcache_flush();
    return 0;
}

int vfs_mount_cgroupfs(const char *path)
{
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;
    for (int i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].mnt, path) == 0) {
            /* cgroup2 is a singleton hierarchy already attached by init. */
            if (g_mounts[i].type == MT_CGROUP) {
                if (strcmp(path, "/sys/fs/cgroup") == 0)
                    kernfs_mount("/sys/fs/cgroup");
                return 0;
            }
            return -E_EXIST;
        }
    }
    strncpy(g_mounts[g_mount_count].mnt, path, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].mnt[GNUOS_PATH_MAX - 1] = 0;
    g_mounts[g_mount_count].type                    = MT_CGROUP;
    g_mounts[g_mount_count].fs                      = NULL;
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    if (strcmp(path, "/sys/fs/cgroup") == 0)
        kernfs_mount("/sys/fs/cgroup");
    dcache_flush();
    return 0;
}

/* MS_BIND: make `tgt` an alias for `src`.  Both are absolute, normalised
 * paths supplied by the syscall layer.  The source must resolve to an
 * existing node (Linux requires this for mount --bind); resolve() is
 * defined below, hence the forward declaration. */
static int resolve(const char *path, vfs_node_t *out, int follow);
int vfs_mount_bind(const char *tgt, const char *src)
{
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;
    if (!tgt || !src || tgt[0] != '/' || src[0] != '/')
        return -E_INVAL;

    vfs_node_t probe;
    int        r = resolve(src, &probe, 1);
    if (r < 0)
        return r; /* source does not exist */

    for (int i = 0; i < g_mount_count; i++)
        if (strcmp(g_mounts[i].mnt, tgt) == 0) {
            /* Linux 允许在已有挂载点上再叠加 bind；对重复挂载同一目标
             * 的命名空间（bwrap 沙箱）直接覆盖 MT_BIND 来源，避免 EEXIST。 */
            if (g_mounts[i].type == MT_BIND) {
                strncpy(g_mounts[i].src, src, GNUOS_PATH_MAX - 1);
                g_mounts[i].src[GNUOS_PATH_MAX - 1] = '\0';
                dcache_flush();
                return 0;
            }
            return -E_EXIST;
        }
    strncpy(g_mounts[g_mount_count].mnt, tgt, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].mnt[GNUOS_PATH_MAX - 1] = 0;
    strncpy(g_mounts[g_mount_count].src, src, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].src[GNUOS_PATH_MAX - 1] = 0;
    g_mounts[g_mount_count].type = MT_BIND;
    g_mounts[g_mount_count].fs   = NULL;
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    dcache_flush();
    return 0;
}

/* ---- devpts -----------------------------------------------------------
 *
 * The pseudo-terminals are not a filesystem of their own here: cloning a
 * master makes pty_reattach_master() publish the slave into the chrdev
 * registry as pts/N, and devtmpfs already serves /dev/pts as an implicit
 * directory (dev_is_impl    strncpy(g_mounts[g_mount_count].mnt, tgt, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].mnt[GNUOS_PATH_MAX - 1] = 0;
    strncpy(g_mounts[g_mount_count].src, src, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].src[GNUOS_PATH_MAX - 1] = 0;
    g_mounts[g_mount_count].type = MT_BIND;
    g_mounts[g_mount_count].fs   = NULL;
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    dcache_flush();
    return 0;
}

/* ---- devpts -----------------------------------------------------------
 *
 * The pseudo-terminals are not a filesystem of their own here: cloning a
 * master makes pty_reattach_master() publish the slave into the chrdev
 * registry as pts/N, and devtmpfs already serves /dev/pts as an implicit
 * directory (dev_is_implicit_dir).  Mounting devpts therefore does not
 * instantiate a tree -- it declares "this path is a pts directory".  At
 * /dev/pts that is already true and only the mount entry is missing; anywhere
 * else the target has to reach the same subtree, which is a bind.
 *
 * This replaces the previous mapping of devpts onto ft_procfs: that pointed
 * the mount at a proc tree which knows nothing about the registry, so
 * mount(2) came back ENOENT and ptsname(3) had nothing to resolve.
 */
int vfs_mount_devpts(const char *path)
{
    if (!path || path[0] != '/')
        return -E_INVAL;
    for (int i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].mnt, path) != 0)
            continue;
        /* Already mounted: idempotent, the way /dev is for devtmpfs. */
        if (g_mounts[i].type == MT_DEVPTS)
            return 0;
        return -E_EXIST;
    }
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;

    if (strcmp(path, "/dev/pts") != 0) {
        int r = vfs_mount_bind(path, "/dev/pts");
        if (r < 0)
            return r;
        /* Retype so /proc/mounts reports devpts; bind_redirect() follows
         * MT_DEVPTS entries that carry a source path. */
        g_mounts[g_mount_count - 1].type = MT_DEVPTS;
        return 0;
    }

    strncpy(g_mounts[g_mount_count].mnt, path, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].mnt[GNUOS_PATH_MAX - 1] = 0;
    /* No source: this entry is the pts directory itself, not a redirect. */
    g_mounts[g_mount_count].src[0] = 0;
    g_mounts[g_mount_count].type   = MT_DEVPTS;
    g_mounts[g_mount_count].fs     = NULL;
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    dcache_flush();
    return 0;
}

/*
 * Mount an ext2/ext4 volume from a block device at `path`.
 * `devname` is the /dev node (e.g. "nvme0n1p1"); its registered ops do
 * the sector I/O through the blkio shims above.  Every call gets its own
 * ext2 instance, so any number of volumes can be mounted at once -- the
 * installer mounting a second partition no longer evicts the first, and
 * a mount above the root image is what pivot_root(2) needs.
 */
/* Pull an entire registered block device -- a real disk partition named like
 * "sda1" or "nvme0n1p1" -- into a RAM buffer so it can be mounted as the root
 * filesystem through vfs_init().  This is what `root=/dev/sda1` uses: instead
 * of the hardcoded disk0/partition1 the legacy disk-root path reads, the
 * kernel loads whatever device the boot command line named.  Returns the
 * number of bytes copied, or 0 on error or when the device exceeds `cap`. */
uint32_t vfs_load_blockdev(const char *name, uint8_t *dst, uint32_t cap)
{
    vfs_node_t *d = dev_lookup(name);
    if (!d || d->kind != VFS_BLOCKDEV)
        return 0;
    uint64_t total = d->size;
    if (total == 0 || total > cap)
        return 0;

    uint64_t off = 0;
    while (off < total) {
        uint32_t chunk = (uint32_t)(total - off);
        if (chunk > 65536)
            chunk = 65536;
        int32_t r = d->ops->read(d, off, dst + off, chunk);
        if (r < 0)
            return 0;
        off += (uint64_t)r;
        if ((uint32_t)r < chunk)
            break;
    }
    return (uint32_t)off;
}

/* Mount the root filesystem straight from a block device -- /dev/sda1,
 * nvme0n1p1, ... -- instead of a RAM image.  This is what the kernel's
 * root= option uses, and it is what makes root writes persistent: every
 * ext2 read and write goes through the device's own blkio, so the on-disk
 * filesystem is the live one.  Returns 1 on success.  Only ext2/ext3/ext4 is
 * accepted (the root must be a real filesystem, not a FAT stick). */
int vfs_init_bdev(const char *name)
{
    vfs_node_t *d = dev_lookup(name);
    if (!d || d->kind != VFS_BLOCKDEV)
        return 0;

    memset(&g_boot_fs, 0, sizeof(g_boot_fs));
    ext2_blkio_t blkio = {
        .read  = bfs_blk_read,
        .write = bfs_blk_write,
        .ctx   = d,
    };
    g_root_fs = &g_boot_fs;
    g_root_ok = ext2_mount_bdev(&g_boot_fs, &blkio);
    if (g_root_ok)
        vol_register(&g_boot_fs);
    else {
        dbg_puts("VFS: root device ");
        dbg_puts(name);
        dbg_puts(" is not a mountable ext2/ext3 volume\r\n");
        return 0;
    }
    dbg_puts("VFS: mounted ext2 read/write on / (device ");
    dbg_puts(name);
    dbg_puts(")\r\n");
    return 1;
}

int vfs_mount_bdev(const char *path, const char *devname)
{
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;
    for (int i = 0; i < g_mount_count; i++)
        if (!mount_is_detached(i) && strcmp(g_mounts[i].mnt, path) == 0)
            return -E_EXIST;

    vfs_node_t *d = dev_lookup(devname);
    if (!d || d->kind != VFS_BLOCKDEV)
        return -E_NODEV;

    ext2_blkio_t blkio = {
        .read  = bfs_blk_read,
        .write = bfs_blk_write,
        .ctx   = d,
    };
    /* One instance per mount point, heap allocated: nothing here is
     * "the" second volume any more, so N volumes coexist. */
    ext2_fs_t *vol = kmalloc(sizeof(*vol));
    if (!vol)
        return -E_NOMEM;
    memset(vol, 0, sizeof(*vol));
    if (!ext2_mount_bdev(vol, &blkio)) {
        kfree(vol);
        /* Not ext2.  Try FAT before giving up: a USB stick is far more
         * likely to be FAT32 than anything else, and the same block
         * device node serves either. */
        int fr = fatfs_mount_bdev(path, d, d->size / 512);
        if (fr == 0) {
            mount_set_name(g_mount_count, path);
            g_mounts[g_mount_count].type                    = MT_FAT;
            g_mounts[g_mount_count].fs                      = NULL;
            mount_init_meta(g_mount_count, 0);
            g_mount_count++;
            dcache_flush();
            return 0;
        }
        /* Last resort: an ISO9660 volume (the boot CD). */
        if (iso9660_mount_bdev(path, d, d->size / 2048) == 0) {
            mount_set_name(g_mount_count, path);
            g_mounts[g_mount_count].type                    = MT_ISO;
            g_mounts[g_mount_count].fs                      = NULL;
            mount_init_meta(g_mount_count, 0);
            g_mount_count++;
            dcache_flush();
            return 0;
        }
        dbg_puts("VFS: ");
        dbg_puts(devname);
        dbg_puts(" holds neither ext2/ext4 nor FAT\r\n");
        return -E_INVAL;
    }

    /* This used to evict every previous MT_EXT2 entry -- "a second attempt
     * replaces the first" -- which is exactly what made two volumes
     * impossible.  Each mount now keeps its own instance. */
    mount_set_name(g_mount_count, path);
    g_mounts[g_mount_count].type                    = MT_EXT2;
    g_mounts[g_mount_count].fs                      = NULL;
    g_mounts[g_mount_count].e2                      = vol;
    g_mounts[g_mount_count].e2_owned                = 1;
    vol->ns_refs                                    = 1;
    vol_register(vol);
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    dcache_flush();

    dbg_puts("VFS: mounted ");
    dbg_puts(devname);
    dbg_puts(" ext4/ext2 on ");
    dbg_puts(path);
    dbg_puts(" (");
    dbg_puts_dec(vol->blocks_count);
    dbg_puts(" blocks, ");
    dbg_puts_dec(vol->block_size);
    dbg_puts(" B/block, ");
    dbg_puts(vol->has_extents ? "extents" : "indirect");
    dbg_puts(")\r\n");
    return 0;
}

/* The ext2 volume that owns `abs`, plus the path relative to that volume's
 * root (always '/'-rooted, which is what ext2_lookup expects).  Longest mount
 * prefix wins, exactly like the tmpfs and cgroup routers.
 *
 * The root volume is the fallback, so every ext2 path ends up here: resolve()
 * no longer has a separate "is this on a mount?" branch. */
static int vfs_route_ext2(const char *abs, ext2_fs_t **vol, char *rel)
{
    int    best    = -1;
    size_t bestlen = 0;

    for (int i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].type != MT_EXT2 || !g_mounts[i].e2)
            continue;
        size_t ml = strlen(g_mounts[i].mnt);
        if ((strcmp(abs, g_mounts[i].mnt) == 0 ||
             (strncmp(abs, g_mounts[i].mnt, ml) == 0 && abs[ml] == '/')) &&
            ml > bestlen) {
            best    = i;
            bestlen = ml;
        }
    }

    if (best >= 0) {
        *vol = g_mounts[best].e2;
        if (abs[bestlen]) {
            strncpy(rel, abs + bestlen, GNUOS_PATH_MAX - 1);
            rel[GNUOS_PATH_MAX - 1] = 0;
        } else {
            rel[0] = '/';
            rel[1] = '\0';
        }
        return 1;
    }

    if (!g_root_ok || g_root_tfs)
        return 0; /* a tmpfs root means nothing below "/" is ext2 */
    *vol = g_root_fs;
    strncpy(rel, abs, GNUOS_PATH_MAX - 1);
    rel[GNUOS_PATH_MAX - 1] = 0;
    return 1;
}

/* Mount an ext2 image that already sits in RAM (not a block device).
 *
 * The caller owns `img' and must keep it alive for as long as the mount
 * exists.  Note the sharp edge: two volumes over the *same* buffer have
 * separate block caches, so a write through one leaves the other stale --
 * fine for the read-only use this exists for (an initramfs payload, a loop
 * image, the volume-routing self-test), wrong for a writable pair.
 */
int vfs_mount_image(const char *path, uint8_t *img, uint32_t size)
{
    if (!path || path[0] != '/' || !img || !size)
        return -E_INVAL;
    if (g_mount_count >= MAX_MOUNTS)
        return -E_NFILE;
    for (int i = 0; i < g_mount_count; i++)
        if (strcmp(g_mounts[i].mnt, path) == 0)
            return -E_EXIST;

    ext2_fs_t *vol = kmalloc(sizeof(*vol));
    if (!vol)
        return -E_NOMEM;
    memset(vol, 0, sizeof(*vol));
    if (!ext2_mount(vol, img, size)) {
        kfree(vol);
        return -E_INVAL;
    }
    vol->ns_refs = 1;
    vol_register(vol);

    strncpy(g_mounts[g_mount_count].mnt, path, GNUOS_PATH_MAX - 1);
    g_mounts[g_mount_count].mnt[GNUOS_PATH_MAX - 1] = 0;
    g_mounts[g_mount_count].type     = MT_EXT2;
    g_mounts[g_mount_count].fs       = NULL;
    g_mounts[g_mount_count].e2       = vol;
    g_mounts[g_mount_count].e2_owned = 1;
    vol->ns_refs                     = 1;
    vol_register(vol);
    mount_init_meta(g_mount_count, 0);
    g_mount_count++;
    dcache_flush();
    return 0;
}

/* pivot_root(2): make `new_root' the root of the namespace and move what is
 * there now under `put_old'.
 *
 * The namespace is a table of absolute paths, so the swing is a rebase: every
 * mount under new_root loses that prefix, everything else (the old root's own
 * other mounts) is re-rooted under put_old, and the old volume itself becomes
 * a mount at put_old.  From then on "/" resolves through new_root's instance.
 *
 * Two kinds of volume can be the new root.  ext2 (the case switch_root hits
 * on a real disk) and tmpfs -- the RAM-root case, which the tmpfs router
 * serves through g_root_tfs because a "/"-prefixed mount entry is not
 * expressible in a longest-prefix table.
 *
 * Deliberately refused: a new_root that is not a mount point at all (Linux
 * answers EINVAL, and there is no volume to swing to), and any other type
 * (FAT/ISO/tmpfs-as-non-root), because none of them can serve "/".
 */
int vfs_pivot_root(const char *new_root, const char *put_old)
{
    if (!new_root || !put_old || new_root[0] != '/' || put_old[0] != '/') {
        return -E_INVAL;
    }

    size_t nlen = strlen(new_root);
    if (nlen < 2 || new_root[nlen - 1] == '/') {
        return -E_INVAL;
    }
    int same_dir = (strcmp(new_root, put_old) == 0);
    if (strncmp(put_old, new_root, nlen) != 0 || (!same_dir && put_old[nlen] != '/')) {
        return -E_INVAL;
    }
    const char *put_rel = same_dir ? "" : put_old + nlen;

    int ni = -1;
    for (int i = 0; i < g_mount_count; i++)
        if (strcmp(g_mounts[i].mnt, new_root) == 0)
            ni = i;
    if (ni < 0) {
        return -E_INVAL;
    }

    ext2_fs_t *new_vol = NULL;
    tmpfs_t   *new_tfs = NULL;
    if (g_mounts[ni].type == MT_EXT2 && g_mounts[ni].e2) {
        new_vol = g_mounts[ni].e2;
        ext2_dirent_t de;
        if (!ext2_lookup_ex(new_vol, put_rel[0] ? put_rel : "/", &de, 1, NULL) || !ext2_is_dir(&de)) {
            return -E_NOTDIR;
        }
    } else if (g_mounts[ni].type == MT_TMPFS && g_mounts[ni].fs) {
        vfs_node_t pn;
        new_tfs = g_mounts[ni].fs;
        if (tmpfs_resolve(new_tfs, put_rel[0] ? put_rel : "/", &pn) < 0 || !(pn.kind == VFS_DIR)) {
            return -E_NOTDIR;
        }
    } else if (g_mounts[ni].type == MT_BIND) {
        /* bind 挂载点（如 bwrap 自 bind 出的 newroot 目录）：底层文件系统
         * 就是当前命名空间的根 tmpfs/ext2；切入后下面各 bind 挂载条目经
         * 路径重定位成为新根的 /usr、/lib 等。 */
        if (same_dir) {
            if (g_root_tfs)
                new_tfs = g_root_tfs;
            else
                new_vol = g_root_fs;
        } else {
            if (g_root_tfs)
                new_tfs = g_root_tfs;
            else
                new_vol = g_root_fs;
        }
    } else {
        return -E_INVAL;
    }

    /* The rebase table is eight mount entries of two 4 KiB path buffers each
     * -- 68 KiB, which would blow the 32 KiB kernel stack.  Take it from the
     * heap and give both exits a single kfree. */
    int old_ni = ni;
    gfs_mount_t *rebased = kmalloc(sizeof(*rebased) * MAX_MOUNTS);
    if (!rebased)
        return -E_NOMEM;
    int n = 0;

    for (int i = 0; i < g_mount_count; i++) {
        if (i == old_ni)
            continue; /* this one becomes the root and leaves the table */
        char np[GNUOS_PATH_MAX];
        const char *m = g_mounts[i].mnt;

        if (mount_is_detached(i)) {
            /* Never in any namespace yet: leave it exactly as it is. */
            rebased[n++] = g_mounts[i];
            continue;
        }
        if (strncmp(m, new_root, nlen) == 0 && m[nlen] == '/') {
            strncpy(np, m + nlen, GNUOS_PATH_MAX - 1);
            np[GNUOS_PATH_MAX - 1] = 0;
        } else if (same_dir) {
            /* pivot_root(".", ".")：保留命名空间其它位置的既有挂载（新根下
             * 各 MT_BIND 的来源仍可能指向它们），只重定位 new_root 下的挂载。 */
            rebased[n] = g_mounts[i];
            n++;
            continue;
        } else {
            /* Outside the new root: the old tree moves under put_old, and
             * these mounts move with it. */
            size_t a = strlen(put_rel), b = strlen(m);
            if (a + b + 1 > sizeof(np)) {
                kfree(rebased);
                return -E_NAMETOOLONG;
            }
            memcpy(np, put_rel, a);
            memcpy(np + a, m, b + 1);
        }
        rebased[n]       = g_mounts[i];
        rebased[n].mnt[0] = 0;
        strncpy(rebased[n].mnt, np, GNUOS_PATH_MAX - 1);
        /* bind 来源路径同样按新根重定位，不能继续指向旧的绝对路径。 */
        if (rebased[n].type == MT_BIND && g_mounts[i].src[0]) {
            const char *s0 = g_mounts[i].src;
            char        nsrc[GNUOS_PATH_MAX];
            if (strncmp(s0, new_root, nlen) == 0 && (s0[nlen] == '\0' || s0[nlen] == '/')) {
                const char *r0 = s0 + nlen; /* "" 或 "/sub" */
                if (r0[0]) {
                    strncpy(nsrc, r0, sizeof(nsrc) - 1);
                    nsrc[sizeof(nsrc) - 1] = '\0';
                } else {
                    strcpy(nsrc, "/");
                }
            } else {
                size_t a = strlen(put_rel), b = strlen(s0);
                if (a + b + 1 > sizeof(nsrc)) {
                    kfree(rebased);
                    return -E_NAMETOOLONG;
                }
                memcpy(nsrc, put_rel, a);
                memcpy(nsrc + a, s0, b + 1);
            }
            strncpy(rebased[n].src, nsrc, sizeof(rebased[n].src) - 1);
            rebased[n].src[sizeof(rebased[n].src) - 1] = '\0';
        }
        rebased[n].parent_id = GNOS_ROOT_MOUNT_ID;
        n++;
    }

    if (!same_dir) {
    /* The old root becomes a mount at put_old.  Not owned when it is the boot
     * storage this file holds statically -- umount must never free that. */
    memset(&rebased[n], 0, sizeof(rebased[n]));
    strncpy(rebased[n].mnt, put_rel, GNUOS_PATH_MAX - 1);
    if (g_root_tfs) {
        /* old root was a tmpfs (a second pivot): keep it as a normal mount */
        rebased[n].type = MT_TMPFS;
        rebased[n].fs   = g_root_tfs;
    } else {
        rebased[n].type     = MT_EXT2;
        rebased[n].e2       = g_root_fs;
        rebased[n].e2_owned = (g_root_fs != &g_boot_fs);
    }
    /* mount_init_meta() writes through g_mounts, and this entry only exists
     * in the temporary array yet, so stamp it here. */
    rebased[n].id        = g_next_mount_id++;
    rebased[n].parent_id = GNOS_ROOT_MOUNT_ID;
    rebased[n].refs      = 0;
    n++;
    }

    memcpy(g_mounts, rebased, sizeof(g_mounts[0]) * (size_t)n);
    kfree(rebased);
    g_mount_count = n;
    g_root_tfs    = new_tfs; /* NULL when the new root is ext2 */
    if (new_vol) {
        g_root_fs = new_vol;
        g_root_ok = 1;
    }

    /* Every cached path now names a different object or nothing at all. */
    dcache_flush();
    if (new_vol)
        ext2_tree_invalidate(new_vol);
    return 0;
}

int vfs_mount_count(void)
{
    return g_mount_count;
}

const char *vfs_mount_path(int i)
{
    if (i < 0 || i >= g_mount_count)
        return 0;
    return g_mounts[i].mnt;
}

const char *vfs_mount_source(int i)
{
    if (i < 0 || i >= g_mount_count || g_mounts[i].type != MT_BIND)
        return 0;
    return g_mounts[i].src;
}

const char *vfs_mount_fstype(int i)
{
    if (i < 0 || i >= g_mount_count)
        return 0;
    switch (g_mounts[i].type) {
    case MT_TMPFS: return "tmpfs";
    case MT_DEV:   return "devtmpfs";
    case MT_CGROUP:return "cgroup2";
    case MT_EXT2:  return "ext2";
    case MT_FAT:   return "vfat";
    case MT_ISO:   return "iso9660";
    case MT_BIND:  return "none";
    case MT_DEVPTS:return "devpts";
    default:       return 0;
    }
}

int vfs_path_is_ro(const char *abs)
{
    if (!abs || abs[0] != '/')
        return 0;
    return (mount_flags_for_path(abs) & MS_RDONLY) != 0;
}

int vfs_path_is_nosuid(const char *abs)
{
    if (!abs || abs[0] != '/')
        return 0;
    return (mount_flags_for_path(abs) & MS_NOSUID) != 0;
}

/* Apply new flags to the mount covering `abs` (longest prefix), or to the
 * synthetic root mount when abs == "/".  MS_REMOUNT only toggles the flag
 * bits it is given; the caller has already merged them with the old flags. */
int vfs_mount_remount(const char *abs, uint32_t flags)
{
    if (!abs || abs[0] != '/')
        return -E_INVAL;
    if (strcmp(abs, "/") == 0) {
        g_root_flags = flags;
        dcache_flush();
        return 0;
    }
    int best = -1, bestlen = -1;
    for (int i = 0; i < g_mount_count; i++) {
        const char *m = g_mounts[i].mnt;
        int ml = (int)strlen(m);
        if ((strcmp(abs, m) == 0 || (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) &&
            ml > bestlen) {
            best = i;
            bestlen = ml;
        }
    }
    if (best < 0)
        return -E_INVAL; /* no mount covers this path */
    g_mounts[best].flags = flags;
    dcache_flush();
    return 0;
}

/* Record a mount-propagation mode on the mount covering `abs`.  GNOS keeps no
 * real propagation tree (there is no peer group to propagate mounts through), so
 * this only stores the requested mode in the mount's flag word where
 * mount_flags_for_path() can read it back -- the honest minimum that lets
 * systemd's boot-time mount(NULL, "/", NULL, MS_REC|MS_SHARED, NULL) succeed
 * instead of failing with ENODEV.  The four propagation modes are mutually
 * exclusive, so the new mode replaces any existing one; the other flag bits
 * (MS_RDONLY, MS_NOSUID, ...) are preserved. */
int vfs_set_mount_propagation(const char *abs, uint32_t prop)
{
    if (!abs || abs[0] != '/' || !prop)
        return -E_INVAL;
    const uint32_t modes = MS_UNBINDABLE | MS_PRIVATE | MS_SHARED | MS_SLAVE;
    if (prop & ~modes)
        return -E_INVAL; /* only a pure propagation mode is accepted here */

    if (strcmp(abs, "/") == 0) {
        g_root_flags = (g_root_flags & ~modes) | prop;
        dcache_flush();
        return 0;
    }
    int best = -1, bestlen = -1;
    for (int i = 0; i < g_mount_count; i++) {
        const char *m = g_mounts[i].mnt;
        int ml = (int)strlen(m);
        if ((strcmp(abs, m) == 0 || (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) &&
            ml > bestlen) {
            best = i;
            bestlen = ml;
        }
    }
    if (best < 0)
        return -E_INVAL; /* no mount covers this path */
    g_mounts[best].flags = (g_mounts[best].flags & ~modes) | prop;
    dcache_flush();
    return 0;
}

static int umount_rest(const char *path);

int vfs_umount(const char *path)
{
    /* Kernel-pre-mounted pseudo filesystems (/proc, /sys, /debug, /dev,
     * /sys/fs/cgroup) are singletons switched on by mount(2), not stackable
     * mounts: Linux hides an older mount under a newer one but keeps it alive,
     * and systemd's mount_setup_early mounts /proc and then umounts it as part
     * of its normal bring-up.  Answering that umount by switching the tree off
     * makes every /proc/<file> open afterwards fall through to the empty ext2
     * directory and return ENOENT -- which is exactly how systemd's
     * "Failed to fix up PID 1 environment" halt began.  These roots stay on:
     * report success (the caller asked for an unmount and the pseudo tree is
     * still serving its path) but keep them mounted. */
    if (path && (strcmp(path, "/proc") == 0 || strcmp(path, "/sys") == 0 ||
                 strcmp(path, "/debug") == 0 || strcmp(path, "/dev") == 0 ||
                 strcmp(path, "/sys/fs/cgroup") == 0))
        return kernfs_mounted(path) ? 0 : -E_NOENT;
    if (iso9660_umount(path) == 0) {
        for (int i = 0; i < g_mount_count; i++)
            if (g_mounts[i].type == MT_ISO && strcmp(g_mounts[i].mnt, path) == 0) {
                memmove(&g_mounts[i], &g_mounts[i + 1],
                        (unsigned)(g_mount_count - i - 1) * sizeof(g_mounts[0]));
                g_mount_count--;
                dcache_flush();
                return 0;
            }
        return 0;
    }
    if (fatfs_umount(path) == 0) {
        for (int i = 0; i < g_mount_count; i++)
            if (g_mounts[i].type == MT_FAT && strcmp(g_mounts[i].mnt, path) == 0) {
                memmove(&g_mounts[i], &g_mounts[i + 1],
                        (unsigned)(g_mount_count - i - 1) * sizeof(g_mounts[0]));
                g_mount_count--;
                dcache_flush();
                return 0;
            }
        return 0;
    }
    return umount_rest(path);
}


static int umount_rest(const char *path)
{
    for (int i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].mnt, path) == 0) {
            /* bind 挂载会钉住来源所在的挂载（Linux vfsmount 引用计数）。我们的
             * MT_BIND 记录的是路径，因此在仍有其它 bind 的 src 位于该挂载
             * 之下时，把来源挂载保留在命名空间内（umount 仍返回成功），避免
             * 卸载 /oldroot 后所有 /usr -> /oldroot/usr 的 bind 变成悬空路径。 */
            size_t plen = strlen(path);
            for (int k = 0; k < g_mount_count; k++) {
                if (k == i || g_mounts[k].type != MT_BIND)
                    continue;
                const char *bs = g_mounts[k].src;
                if (strcmp(bs, path) == 0 ||
                    (plen > 1 && strncmp(bs, path, plen) == 0 && bs[plen] == '/'))
                    return 0; /* pinned by a bind mount */
            }
            int type = g_mounts[i].type;
            tmpfs_t *dead_tfs = (type == MT_TMPFS) ? g_mounts[i].fs : NULL;
            /* Last namespace out frees the volume; the others still route
             * through it until their own umount or teardown. */
            if (type == MT_EXT2 && g_mounts[i].e2 && g_mounts[i].e2_owned &&
                --g_mounts[i].e2->ns_refs <= 0) {
                vol_unregister(g_mounts[i].e2);
                kfree(g_mounts[i].e2);
            }
            for (int j = i; j < g_mount_count - 1; j++)
                g_mounts[j] = g_mounts[j + 1];
            g_mount_count--;
            if (dead_tfs && dead_tfs != g_root_tfs)
                tmpfs_destroy(dead_tfs);
            if (type == MT_DEV)
                kernfs_unmount("/dev");
            else if (type == MT_CGROUP)
                kernfs_unmount("/sys/fs/cgroup");
            dcache_flush();
            return 0;
        }
    }
    return -E_INVAL;
}

/* ---- path resolution -------------------------------------------------- */
/* MS_BIND redirection: if `abs` falls under a bind mount, rewrite it to the
 * source path plus the same suffix.  Longest matching mount wins, and we
 * iterate to handle nested binds (bounded by the mount-table size so a bind
 * cycle cannot hang).  Returns 1 and fills `out` when redirected.
 * `scratch` must be GNUOS_PATH_MAX bytes and distinct from `abs`. */
/* Symlinks under /dev: devtmpfs is a flat registry with no directory nodes,
 * but systemd creates /dev/log -> /run/systemd/journal/dev-log and
 * /dev/initctl -> /run/initctl.  Keep those in a small table and follow them
 * during path resolution; everything else under /dev stays a device node. */
/* 32 entries of two 4 KiB path buffers was 256 KiB of .bss held resident for a
 * table that normally carries two links, and a fixed 32-entry ceiling meant a
 * udev/systemd boot that creates many /dev links (disk/by-*, fd, stdin/out/err,
 * log, initctl, ...) started failing with -ENOSPC.  Entries are now a heap
 * array of heap-allocated strings: the count grows by doubling and the length
 * bound is the resolver's own GNUOS_PATH_MAX buffer, never a silent truncation. */
struct dev_symlink {
    char *path;
    char *target;
};
static struct dev_symlink *g_dev_symlinks;
static int g_dev_symlink_count;
static int g_dev_symlink_cap;
#define DEV_SYMLINK_INIT 8

static void dev_symlink_copy(char *dst, const char *src)
{
    size_t n = strlen(src);
    memcpy(dst, src, n + 1);
}

static int dev_symlink_reserve(int need)
{
    if (need <= g_dev_symlink_cap)
        return 0;
    int ncap = g_dev_symlink_cap ? g_dev_symlink_cap : DEV_SYMLINK_INIT;
    while (ncap < need) {
        if (ncap > (1 << 20))
            return -E_NOMEM;
        ncap <<= 1;
    }
    struct dev_symlink *p = krealloc(g_dev_symlinks, (size_t)ncap * sizeof(*p));
    if (!p)
        return -E_NOMEM;
    memset(p + g_dev_symlink_cap, 0, (size_t)(ncap - g_dev_symlink_cap) * sizeof(*p));
    g_dev_symlinks     = p;
    g_dev_symlink_cap  = ncap;
    return 0;
}

int vfs_dev_symlink(const char *path, const char *target)
{
    if (strncmp(path, "/dev/", 5) != 0 || !target || !target[0])
        return -E_INVAL;
    if (strlen(path) >= GNUOS_PATH_MAX || strlen(target) >= GNUOS_PATH_MAX)
        return -E_NAMETOOLONG;
    for (int i = 0; i < g_dev_symlink_count; i++)
        if (strcmp(g_dev_symlinks[i].path, path) == 0) {
            if (strcmp(g_dev_symlinks[i].target, target) == 0)
                return 0;
            char *nt = kstrdup(target);
            if (!nt)
                return -E_NOMEM;
            kfree(g_dev_symlinks[i].target);
            g_dev_symlinks[i].target = nt;
            /* Retarget: any cached answer for this path is now wrong. */
            dcache_flush();
            return 0;
        }
    int rr = dev_symlink_reserve(g_dev_symlink_count + 1);
    if (rr < 0)
        return rr;
    char *np = kstrdup(path);
    char *nt = kstrdup(target);
    if (!np || !nt) {
        if (np)
            kfree(np);
        if (nt)
            kfree(nt);
        return -E_NOMEM;
    }
    g_dev_symlinks[g_dev_symlink_count].path   = np;
    g_dev_symlinks[g_dev_symlink_count].target = nt;
    g_dev_symlink_count++;
    dcache_flush();
    return 0;
}

/* Remove a table-only link.  The count is a live count, not a watermark: the
 * last entry is moved into the hole, so a systemd unit that creates and
 * destroys /dev/log on every daemon-reload cannot exhaust the table over a
 * long uptime.  Returns -E_NOENT when the path is not in the table, which is
 * how vfs_unlink() tells a link from a synthetic device node. */
int vfs_dev_symlink_remove(const char *path)
{
    for (int i = 0; i < g_dev_symlink_count; i++) {
        if (strcmp(g_dev_symlinks[i].path, path) != 0)
            continue;
        kfree(g_dev_symlinks[i].path);
        kfree(g_dev_symlinks[i].target);
        if (i != g_dev_symlink_count - 1)
            g_dev_symlinks[i] = g_dev_symlinks[g_dev_symlink_count - 1];
        g_dev_symlink_count--;
        dcache_flush();
        return 0;
    }
    return -E_NOENT;
}

static int dev_symlink_redirect(const char *abs, char *out)
{
    for (int i = 0; i < g_dev_symlink_count; i++)
        if (strcmp(g_dev_symlinks[i].path, abs) == 0) {
            dev_symlink_copy(out, g_dev_symlinks[i].target);
            return 1;
        }
    return 0;
}

/* A /proc/<pid>/fd/N link resolves to the absolute path of the descriptor's
 * target file (vfs_path_of_fd).  systemd's fd_reopen() -- and libc's ttyname()
 * -- reopen such a link with open("/proc/self/fd/N", O_RDONLY); without a
 * follow-time redirect the lookup returns the bare VFS_SYMLINK node whose
 * ops->read is NULL, so the subsequent read answers -E_INVAL (errno 22) and
 * systemd's os-release parse fails with "Invalid argument".  Mirror the /dev
 * symlink redirect: when the caller asked to follow, rewrite the lookup to the
 * link's target.  The target is already an absolute path, so no normalisation
 * is needed; a non-absolute target (should one ever appear) is left to the
 * regular resolver rather than guessed at.  Returns 1 and fills `out` on a hit. */
static int proc_fd_redirect(const char *abs, char *out)
{
    static char tgt_a[MAX_CPUS][GNUOS_PATH_MAX];
    char *tgt = tgt_a[cpu_self()->id];

    /* A /proc/<pid>/fd/N link resolves to the absolute path of the descriptor's
     * target file (vfs_path_of_fd).  systemd's fd_reopen() -- and libc's ttyname()
     * -- reopen such a link with open("/proc/self/fd/N", O_RDONLY); without a
     * follow-time redirect the lookup returns the bare VFS_SYMLINK node whose
     * ops->read is NULL, so the subsequent read answers -E_INVAL (errno 22) and
     * systemd's os-release parse fails with "Invalid argument".  Mirror the /dev
     * symlink redirect: when the caller asked to follow, rewrite the lookup to the
     * link's target.  The target is already an absolute path, so no normalisation
     * is needed; a non-absolute target (should one ever appear) is left to the
     * regular resolver rather than guessed at.  Returns 1 and fills `out` on a hit.
     *
     * The path shape is /proc/<pid-or-self-or-thread-self>/fd/<digits>: the "/fd/"
     * segment sits AFTER the process component, not at the string end, so we locate
     * it by scanning past "/proc/" rather than matching the tail.  (The earlier
     * tail-match checked abs+alen-4 == "/fd/", which for /proc/self/fd/4 is "fd/4"
     * -- a guaranteed miss, so the redirect never fired and the reopen stayed a
     * bare symlink.) */
    const char *p = abs;
    size_t     alen = strlen(abs);
    if (alen < 11 || strncmp(p, "/proc/", 6) != 0)
        return 0;
    p += 6; /* past "/proc/" */
    /* Skip the process component (pid digits, or "self"/"thread-self") up to the
     * next '/'. */
    for (; *p && *p != '/'; p++)
        ;
    if (*p != '/')
        return 0;
    p++; /* past the '/' before "fd" */
    if (strncmp(p, "fd/", 3) != 0)
        return 0;
    p += 3; /* past "fd/" */
    /* At least one digit, and nothing but digits to the end. */
    if (*p < '0' || *p > '9')
        return 0;
    int fd = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9')
            return 0;
        fd = fd * 10 + (*p - '0');
        if (fd >= PROC_MAX_FD)
            return 0;
    }

    int n = vfs_path_of_fd(fd, tgt, sizeof(tgt_a[0]));
    if (n <= 0)
        return 0; /* not an open descriptor, or no path recorded */
    if (tgt[0] != '/')
        return 0; /* relative target: let the regular resolver handle it */
    dev_symlink_copy(out, tgt);
    return 1;
}

/* The link itself, for lookups that must not follow it (lstat, fstatat with
 * AT_SYMLINK_NOFOLLOW, open with O_NOFOLLOW|O_PATH).  devtmpfs has no node for
 * these entries -- they live in the table above -- so the node is synthesised
 * on the spot.  size is the target length and kind is VFS_SYMLINK, which is
 * what stat() needs to report S_ISLNK. */
static int dev_symlink_node(const char *abs, vfs_node_t *out)
{
    for (int i = 0; i < g_dev_symlink_count; i++) {
        if (strcmp(g_dev_symlinks[i].path, abs) != 0)
            continue;
        const char *base = abs;
        const char *q    = abs;
        while (*q) {
            if (*q == '/')
                base = q + 1;
            q++;
        }
        memset(out, 0, sizeof(*out));
        out->kind = VFS_SYMLINK;
        out->size = strlen(g_dev_symlinks[i].target);
        out->mode = 0777;
        strncpy(out->name, base, VFS_NAME_MAX - 1);
        out->name[VFS_NAME_MAX - 1] = 0;
        return 1;
    }
    return 0;
}

/* Table-only links are directory entries too.  Without this /dev/log resolves,
 * lstat()s and readlink()s while never appearing in readdir(), so `ls /dev`
 * and stat("/dev/log") disagree about whether the file exists.  `dir` is the
 * path relative to /dev ("" for /dev itself). */
static int dev_symlink_readdir(const char *dir, uint32_t want, uint32_t *idx,
                               char *name, uint8_t *dt)
{
    for (int i = 0; i < g_dev_symlink_count; i++) {
        const char *p    = g_dev_symlinks[i].path;
        const char *base = p + 5; /* past "/dev/" */
        const char *last = NULL;
        const char *q    = base;
        while (*q) {
            if (*q == '/')
                last = q;
            q++;
        }
        if (last) {
            size_t plen = (size_t)(last - base);
            if (strlen(dir) != plen || strncmp(base, dir, plen) != 0)
                continue;
            base = last + 1;
        } else if (dir[0]) {
            continue; /* a direct child of /dev, but we are in a subdirectory */
        }
        if ((*idx)++ == want) {
            strncpy(name, base, VFS_NAME_MAX - 1);
            name[VFS_NAME_MAX - 1] = 0;
            *dt                    = 10; /* DT_LNK */
            return 1;
        }
    }
    return 0;
}

static int bind_redirect(const char *abs, char *out, char *scratch)
{
    const char *cur = abs;
    for (int pass = 0; pass < MAX_MOUNTS; pass++) {
        int   best = -1, bestlen = -1;
        for (int i = 0; i < g_mount_count; i++) {
            if (g_mounts[i].type != MT_BIND && g_mounts[i].type != MT_DEVPTS)
                continue;
            /* A devpts mount recorded in place at /dev/pts carries no source:
             * it is not a redirect, the subtree is already there. */
            if (!g_mounts[i].src[0])
                continue;
            /* 自 bind（mnt == src）只表示「这是一个挂载点」，路径不发生跳转。 */
            if (strcmp(g_mounts[i].mnt, g_mounts[i].src) == 0)
                continue;
            const char *m  = g_mounts[i].mnt;
            int         ml = (int)strlen(m);
            if ((strcmp(cur, m) == 0 || (strncmp(cur, m, ml) == 0 && cur[ml] == '/'))) {
                if (ml > bestlen) {
                    best    = i;
                    bestlen = ml;
                }
            }
        }
        if (best < 0) {
            if (cur != out)
                strncpy(out, cur, GNUOS_PATH_MAX - 1), out[GNUOS_PATH_MAX - 1] = 0;
            return pass > 0;
        }
        const char *m   = g_mounts[best].mnt;
        int         ml  = (int)strlen(m);
        const char *sfx = cur + ml; /* "" or "/..." */
        /* Manual concat: this freestanding build has no snprintf declared. */
        size_t sl = strlen(g_mounts[best].src);
        /* src 以 '/' 结尾且 sfx 也以 '/' 开头时只留一个斜杠（例如 src="/"）。 */
        int skip = (sl > 0 && g_mounts[best].src[sl - 1] == '/' && sfx[0] == '/') ? 1 : 0;
        const char *sfx2 = sfx + skip;
        size_t xl = strlen(sfx2);
        if (sl + xl >= GNUOS_PATH_MAX)
            return 0; /* would overflow: leave path unchanged */
        memcpy(scratch, g_mounts[best].src, sl);
        memcpy(scratch + sl, sfx2, xl + 1);
        cur = scratch;
    }
    strncpy(out, cur, GNUOS_PATH_MAX - 1);
    out[GNUOS_PATH_MAX - 1] = 0;
    return 1;
}

/* 把当前挂载命名空间里 MT_DEV / MT_CGROUP 挂载条目的 mnt 前缀映射回其
 * kernfs 服务根：pivot_root / 命名空间内把 /dev 移到 /oldroot/dev 后，
 * 内核对象仍由 devtmpfs/kernfs 服务，但路径前缀已经变成 mnt。 */
static int route_pseudo_mount_prefix(const char *abs, char *out)
{
    if (!abs || abs[0] != '/')
        return 0;
    int best = -1, bestlen = -1;
    for (int i = 0; i < g_mount_count; i++) {
        int t = g_mounts[i].type;
        if (t != MT_DEV && t != MT_CGROUP)
            continue;
        const char *m  = g_mounts[i].mnt;
        size_t      ml = strlen(m);
        if (strcmp(abs, m) == 0 || (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) {
            if ((int)ml > bestlen) {
                best    = i;
                bestlen = (int)ml;
            }
        }
    }
    if (best < 0)
        return 0;
    const char *sfx = abs + bestlen; /* "" 或 "/..." */
    const char *kr  = g_mounts[best].type == MT_DEV ? "/dev" : "/sys/fs/cgroup";
    size_t      kl  = strlen(kr);
    size_t      xl  = strlen(sfx);
    if (kl + xl >= GNUOS_PATH_MAX)
        return 0;
    memcpy(out, kr, kl);
    if (xl)
        memcpy(out + kl, sfx, xl + 1);
    else
        out[kl] = '\0';
    return 1;
}

static int resolve(const char *path, vfs_node_t *out, int follow)
{
    /* MS_BIND: redirect the lookup path before any cache/route lookup. */
    static char bind_a[MAX_CPUS][GNUOS_PATH_MAX];
    static char bind_b[MAX_CPUS][GNUOS_PATH_MAX];
    char *redirect = bind_a[cpu_self()->id];
    char *bscratch = bind_b[cpu_self()->id];
    if (bind_redirect(path, redirect, bscratch))
        path = redirect;
    {
        static char pmnt_a[MAX_CPUS][GNUOS_PATH_MAX];
        char       *pmnt = pmnt_a[cpu_self()->id % MAX_CPUS];
        if (route_pseudo_mount_prefix(path, pmnt))
            path = pmnt;
    }

    /* A /dev symlink (systemd's /dev/log, /dev/initctl) redirects the lookup
     * to its target before any cache/route lookup -- but only when the caller
     * asked to follow it.  lstat()/fstatat(AT_SYMLINK_NOFOLLOW) must see the
     * link, and this has to run before dcache_lookup(): otherwise one cached
     * follow=1 answer would also answer the follow=0 question. */
    static char devsym_a[MAX_CPUS][GNUOS_PATH_MAX];
    char       *devredirect = devsym_a[cpu_self()->id];
    if (!follow && dev_symlink_node(path, out))
        return 0;
    if (follow && dev_symlink_redirect(path, devredirect))
        path = devredirect;
    /* /proc/<pid>/fd/N links point at the descriptor's target file.  Following
     * one must reach that file, not the bare symlink node -- systemd's
     * fd_reopen() reopens the chased O_PATH fd through this link and then reads
     * it, and an unfollowed node (ops->read == NULL) answers -E_INVAL. */
    static char procfd_a[MAX_CPUS][GNUOS_PATH_MAX];
    char       *procfdredirect = procfd_a[cpu_self()->id];
    if (follow && proc_fd_redirect(path, procfdredirect))
        path = procfdredirect;

    /* The dentry cache serves static-tree lookups without re-walking the
     * ext2 directory blocks; dynamic pseudo-filesystems refuse to be
     * cached inside dcache itself. */
    if (dcache_lookup(path, follow, out))
        return 0;
    if (!path || path[0] != '/')
        return -E_INVAL;

    /* One shared 4 KiB scratch per CPU for the route checks below: each
     * check only needs it synchronously.  Running six kmalloc(4096)/kfree
     * pairs on every resolve turned path resolution into heap churn, and
     * the first-fit allocator started failing those 4096 requests
     * randomly (open/stat ENOMEM).  All callers run in syscall context
     * under the BKL, so a function-local static is safe; it is per-CPU
     * anyway so a pre-empting context on another core cannot stomp it. */
    static char route_scratch[MAX_CPUS][GNUOS_PATH_MAX];
    char       *rel = route_scratch[cpu_self()->id];

    /* An explicit tmpfs mount shadows the pseudo filesystem it sits on.
     * Check it before kernfs so a mounted /dev/shm or /run wins over the
     * /dev devtmpfs root that otherwise owns the path. */
    {
        tmpfs_t *mfs = vfs_route_tmpfs_explicit(path, rel);
        if (mfs)
            return tmpfs_resolve(mfs, rel, out);
    }

    /* Every pseudo filesystem is reached through one shared tree layer.
     * -E_INVAL means no root covers this path, so the disk/tmpfs backends
     * below still get their chance. */
    {
        int kr = kernfs_resolve(path, out, follow);
        if (kr != -E_INVAL)
            return kr;
    }

    /* /dev is now served entirely by kernfs (kfn_dev_resolve), which exposes
     * /dev/shm and /dev/pts as directories so systemd can stat the mount
     * points before mounting on them.  An explicit tmpfs mount above wins. */

    /* An unmounted pseudo filesystem falls through to the ext2 image, whose
     * empty /proc, /sys and /dev directories exist only as mount points --
     * just like Linux before initramfs mounts procfs/sysfs/devtmpfs. */

    /* A mounted tmpfs shadows the ext2 image at its mount point, exactly as
     * /proc shadows the empty /proc directory the image carries. */
    {
        tmpfs_t *mfs = vfs_route_tmpfs(path, rel);
        int      r   = mfs ? tmpfs_resolve(mfs, rel, out) : 0;
        if (mfs)
            return r;
    }

    /* A disk-mounted ext2/ext4 volume shadows the root image below its
     * mount point.  The relative path is always '/'-rooted, which is what
     * ext2_lookup expects. */
    {
        int routed = fatfs_route(path, rel);
        int r      = routed ? fatfs_resolve(rel, out) : 0;
        if (routed)
            return r;
    }

    {
        int routed = iso9660_route(path, rel);
        int r      = routed ? iso9660_resolve(rel, out) : 0;
        if (routed)
            return r;
    }

    /* Every ext2 volume -- the root image and each mount point's own
     * instance -- resolves through the same route, so a mounted volume
     * shadows the root image below its mount point with no special case. */
    {
        ext2_fs_t *vol = NULL;
        if (!vfs_route_ext2(path, &vol, rel))
            return -E_NOENT;

        ext2_dirent_t ent;
        uint32_t      parent_ino = 0;
        int lok = ext2_lookup_ex(vol, rel, &ent, follow, &parent_ino);
        if (!lok)
            return -E_NOENT;

        ext2_tree_attach(vol, &ent, parent_ino, out);
        dcache_fill(path, follow, out); /* static tree: worth remembering */
        return 0;
    }
}

/* ---- ext2/ext4 persistent tree links ---------------------------------- */
static void fill_vfs_ext2(ext2_fs_t *fs, ext2_node_t *n, vfs_node_t *out)
{
    memset(out, 0, sizeof(*out));
    strncpy(out->name, n->ent.name, VFS_NAME_MAX - 1);
    out->name[VFS_NAME_MAX - 1] = 0;
    uint16_t m = (uint16_t)(n->ent.mode & 0xF000);
    out->kind  = (m == EXT2_S_IFDIR)   ? VFS_DIR
                 : (m == EXT2_S_IFLNK) ? VFS_SYMLINK
                                       : VFS_FILE;
    out->size  = n->ent.size;
    out->ops   = (out->kind == VFS_DIR) ? &g_dir_ops : &g_fs_ops;
    out->e2    = n->ent;
    out->mode  = n->ent.mode;
    out->uid   = n->ent.uid;
    out->gid   = n->ent.gid;
    out->priv  = n;
    out->vol   = fs;
    out->parent   = n->parent;
    out->children = n->children;
    out->sibling  = n->sibling;
}

int vfs_node_is_ext2(const vfs_node_t *node)
{
    return node && (node->ops == &g_fs_ops || node->ops == &g_dir_ops);
}

int ext2_tree_attach(ext2_fs_t *fs, const ext2_dirent_t *ent, uint32_t parent_ino,
                     vfs_node_t *out)
{
    if (!fs || !ent || !out)
        return -E_INVAL;

    uint32_t parent = parent_ino;
    if (!parent)
        parent = ext2_parent_ino(fs, ent->ino);

    ext2_node_t *n = ext2_node_get(fs, ent->ino, parent, ent->name);
    if (!n) {
        /* Out of memory for the pool: still produce a usable snapshot, just
         * without tree links. */
        memset(out, 0, sizeof(*out));
        strncpy(out->name, ent->name, VFS_NAME_MAX - 1);
        uint16_t m = (uint16_t)(ent->mode & 0xF000);
        out->kind  = (m == EXT2_S_IFDIR) ? VFS_DIR : (m == EXT2_S_IFLNK) ? VFS_SYMLINK : VFS_FILE;
        out->size  = ent->size;
        out->ops   = (out->kind == VFS_DIR) ? &g_dir_ops : &g_fs_ops;
        out->vol   = fs;
        out->e2    = *ent;
        out->mode  = ent->mode;
        out->uid   = ent->uid;
        out->gid   = ent->gid;
        return -E_NOMEM;
    }
    if (n->is_dir)
        ext2_node_ensure_children(n); /* one level only, never the whole volume */
    fill_vfs_ext2(fs, n, out);
    return 0;
}

int ext2_tree_parent(const vfs_node_t *node, vfs_node_t *out)
{
    ext2_node_t *n = node ? (ext2_node_t *)node->priv : NULL;
    if (!n || !n->parent || n->parent == n)
        return -E_NOENT; /* root has no parent, like tmpfs */
    fill_vfs_ext2(n->fs, n->parent, out);
    return 0;
}

int ext2_tree_child(const vfs_node_t *node, const char *name, vfs_node_t *out)
{
    ext2_node_t *n = node ? (ext2_node_t *)node->priv : NULL;
    if (!n || !name)
        return -E_INVAL;
    if (!n->is_dir)
        return -E_NOENT;
    ext2_node_ensure_children(n);
    for (ext2_node_t *c = n->children; c; c = c->sibling)
        if (strcmp(c->ent.name, name) == 0) {
            fill_vfs_ext2(n->fs, c, out);
            return 0;
        }
    return -E_NOENT;
}

/*
 * Fill a Linux-style struct stat.  We do not track timestamps, link counts
 * beyond 1/2, or real device numbers, so those read back as zero/one -- an
 * honest "unknown" beats a fabricated value.  The permission bits come from the
 * inode when present, else from the node kind's default.
 */
static vfs_file_t *get(int h); /* defined further down; needed by fstat/path */
static void        fill_stat(const vfs_node_t *n, lstat_t *st)
{
    memset(st, 0, sizeof(*st));

    uint32_t type, perms;
    switch (n->kind) {
    case VFS_DIR:
        type  = 0x4000;
        perms = 0755;
        break; /* S_IFDIR */
    case VFS_SYMLINK:
        type  = 0xA000;
        perms = 0777;
        break; /* S_IFLNK */
    case VFS_CHARDEV:
        type  = 0x2000;
        perms = 0600;
        break; /* S_IFCHR */
    case VFS_BLOCKDEV:
        type  = 0x6000;
        perms = 0660;
        break; /* S_IFBLK */
    case VFS_PIPE:
        type  = 0x1000;
        perms = 0600;
        break; /* S_IFIFO */
    case VFS_SOCKET:
        type  = 0xC000;
        perms = 0777;
        break; /* S_IFSOCK */
    default:
        type  = 0x8000;
        perms = 0644;
        break; /* S_IFREG */
    }
    if ((n->e2.mode & 0x0FFF) != 0)
        perms = n->e2.mode & 0x0FFF;
    /* Device nodes carry their mode/ownership in the node itself (from
     * the chrdev registry); the e2 snapshot only exists for ext2 files. */
    if (n->mode != 0)
        perms = n->mode & 0777;

    st->st_dev   = 1; /* one mounted volume */
    st->st_ino   = n->e2.ino;
    st->st_nlink = (n->kind == VFS_DIR) ? 2 : 1;
    st->st_mode  = type | perms;
    /* Use the 32-bit node owner, not the e2 on-disk 16-bit snapshot: resolve()
     * already zero-extends the ext2 low half into n->uid/n->gid, and device
     * nodes carry their owner only in the node itself. */
    st->st_uid   = n->uid;
    st->st_gid   = n->gid;
    st->st_rdev  = (n->kind == VFS_CHARDEV || n->kind == VFS_BLOCKDEV) ? n->rdev : 0;
    /* tmpfs files report their live size: the vfs_node copy is frozen at
     * open time but ftruncate moves the real one (see tmpfs_file_size). */
    st->st_size    = (n->kind == VFS_FILE && tmpfs_is_file_node(n)) ? tmpfs_file_size(n) : n->size;
    st->st_blksize = 4096;
    st->st_blocks  = (st->st_size + 511) / 512;
}

int vfs_stat_linux(const char *path, lstat_t *st, int follow)
{
    vfs_node_t n;
    int        r = resolve(path, &n, follow);
    if (r < 0)
        return r;
    fill_stat(&n, st);
    return 0;
}

int vfs_fstat(int h, lstat_t *st)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    fill_stat(&f->node, st);
    return 0;
}

/*
 * Pack one musl struct dirent into `p` at `off`, or report that it does not
 * fit.  Returns the record length, or 0 when the caller should stop.  Linux
 * pads every record out to eight bytes and d_off is a cookie pointing just
 * past the entry, which is what a rewinddir-free reader walks by.
 */
static uint32_t emit_dirent(uint8_t *p, uint64_t off, uint32_t len, uint64_t ino, const char *name,
                            uint8_t dt)
{
    uint32_t nl = 0;
    while (nl < 255 && name[nl])
        nl++;
    uint32_t reclen = 19 + nl + 1; /* d_ino+d_off+d_reclen+d_type+name+NUL */
    reclen          = (reclen + 7) & ~7u;

    if (off + reclen > len)
        return 0;

    uint64_t doff = off + reclen;
    uint16_t rl   = (uint16_t)reclen;

    memcpy(p + off + 0, &ino, 8);
    memcpy(p + off + 8, &doff, 8);
    memcpy(p + off + 16, &rl, 2);
    memcpy(p + off + 18, &dt, 1);
    for (uint32_t i = 0; i < nl; i++)
        p[off + 19 + i] = (uint8_t)name[i];
    p[off + 19 + nl] = 0;
    return reclen;
}

/* The tmpfs half of getdents64: enumerate the in-memory tree by index. */
static int64_t tmpfs_getdents64(vfs_file_t *f, void *buf, uint32_t len)
{
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(f->path, rel);
    if (!fs)
        return -E_NOENT;

    uint8_t *p   = (uint8_t *)buf;
    uint64_t off = 0;

    for (;;) {
        char    name[VFS_NAME_MAX];
        uint8_t dt;
        if (tmpfs_readdir(fs, rel, (uint32_t)f->pos, name, &dt) < 0)
            break;

        uint32_t rec = emit_dirent(p, off, len, f->pos + 1, name, dt);
        if (!rec)
            break; /* buffer full: pos stays, caller retries */
        off += rec;
        f->pos++;
    }

    return (int64_t)off;
}

/* One enumerator for every pseudo filesystem: kernfs routes the path to the
 * owning generator and fills the parent/children cache as it walks. */
static int64_t kernfs_getdents64(vfs_file_t *f, void *buf, uint32_t len)
{
    char rel[GNUOS_PATH_MAX];
    if (!kernfs_route(f->path, rel))
        return -E_INVAL;
    uint8_t *p   = (uint8_t *)buf;
    uint64_t off = 0;
    for (;;) {
        char    name[VFS_NAME_MAX];
        uint8_t dt;
        int     rr = kernfs_readdir(f->path, (uint32_t)f->pos, name, &dt);
        if (rr == -E_INVAL)
            return -E_INVAL; /* the owning generator declined: try tmpfs/disk */
        if (rr < 0)
            break;
        uint32_t rec = emit_dirent(p, off, len, f->pos + 1, name, dt);
        if (!rec)
            break;
        off += rec;
        f->pos++;
    }
    return (int64_t)off;
}

/*
 * getdents64(217).  Emits musl's struct dirent records one variable-length
 * entry at a time and advances the open file's read position by the number of
 * directory entries handed back, so repeated calls walk the whole directory.
 * The toy userland's read()-into-gdirent path is untouched: a directory
 * descriptor is used one way or the other, never both.
 */
int64_t vfs_dir_getdents64(int h, void *buf, uint32_t len)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    if (f->node.kind != VFS_DIR)
        return -E_NOTDIR;

    /* An explicit tmpfs mount shadows the pseudo filesystem below it. */
    {
        char *mrel = kmalloc(GNUOS_PATH_MAX);
        if (!mrel)
            return -E_NOMEM;
        tmpfs_t *mfs = vfs_route_tmpfs_explicit(f->path, mrel);
        kfree(mrel);
        if (mfs)
            return tmpfs_getdents64(f, buf, len);
    }

    /* All pseudo filesystems share the kernfs enumerator. */
    {
        int64_t r = kernfs_getdents64(f, buf, len);
        if (r != -E_INVAL)
            return r;
    }

    /* Unmounted pseudo filesystems are empty mount-point directories in the
     * ext2 image, enumerated by the disk path at the end of this function. */

    /* The tmpfs root fallback is enumerated the same way: by index. */
    {
        char *mrel = kmalloc(GNUOS_PATH_MAX);
        if (!mrel)
            return -E_NOMEM;
        tmpfs_t *mfs = vfs_route_tmpfs(f->path, mrel);
        int      r   = mfs ? tmpfs_getdents64(f, buf, len) : 0;
        kfree(mrel);
        if (mfs)
            return r;
    }

    /* The volume whose directory this is -- whichever mount the descriptor
     * was opened through. */
    ext2_fs_t    *walk_fs  = node_vol(&f->node);
    ext2_dir_t    d;
    ext2_dirent_t e;
    ext2_opendir(walk_fs, f->node.e2.ino, &d);

    uint8_t *p       = (uint8_t *)buf;
    uint64_t off     = 0;
    uint32_t total   = 0; /* logical entry index: ".", "..", then real */
    uint32_t emitted = 0;

    /* getdents64 must report "." and ".." even though ext2_readdir skips
     * them; every reader expects them.  The skip below honours a non-zero
     * f->pos so a rewind-free walk still resumes correctly. */
    const char dot[] = ".", dotdot[] = "..";
    uint32_t   parent = ext2_parent_ino(walk_fs, f->node.e2.ino);

    if (total++ >= f->pos) {
        uint32_t rec = emit_dirent(p, off, len, f->node.e2.ino, dot, DT_DIR);
        if (!rec)
            return (int64_t)off;
        off += rec;
        emitted++;
    }
    if (total++ >= f->pos) {
        uint32_t rec = emit_dirent(p, off, len, parent, dotdot, DT_DIR);
        if (!rec)
            return (int64_t)off;
        off += rec;
        emitted++;
    }

    while (ext2_readdir(&d, &e)) {
        if (total++ < f->pos)
            continue; /* reported in a previous call */

        uint32_t rec = emit_dirent(p, off, len, e.ino, e.name, ext2_is_dir(&e) ? DT_DIR : DT_REG);
        if (!rec)
            break; /* buffer full: keep pos, return what we have */

        off += rec;
        emitted++;
    }

    f->pos += emitted;
    return (int64_t)off;
}

int vfs_stat(const char *path, uint64_t *size, int *kind)
{
    vfs_node_t n;
    int        r = resolve(path, &n, 1);
    if (r < 0)
        return r;

    if (size)
        *size = n.size;
    if (kind)
        *kind = n.kind;
    return 0;
}

/* ---- permission gate for directory mutation ----------------------------
 *
 * Creating or removing a name changes the *parent* directory, so that is
 * where the write bit has to be, not on the file.  The sticky bit (01000, as
 * on /tmp) narrows it further: there, only the owner of a file -- or of the
 * directory, or root -- may take it away, which is what stops one user from
 * deleting another's scratch files.
 */
static void creator_from_caller(ext2_fs_t *vol) /* needs proc_current */
{
    proc_t *p = proc_current();
    ext2_set_creator(vol, p ? p->euid : 0, p ? p->egid : 0);
}

/* Route a modifying operation: which volume owns `abs', and where inside it.
 * Returns the volume or NULL when the path is on no ext2 volume at all (a
 * tmpfs/cgroup path is handled by its own branch long before this). */
static ext2_fs_t *vol_for_write(const char *abs, char *rel)
{
    ext2_fs_t *vol = NULL;
    if (!vfs_route_ext2(abs, &vol, rel))
        return NULL;
    return vol;
}

static void parent_path(const char *abs, char *out)
{
    int last = 0, i;
    for (i = 0; abs[i] && i < GNUOS_PATH_MAX - 1; i++)
        if (abs[i] == '/')
            last = i;
    if (last == 0) {
        out[0] = '/';
        out[1] = 0;
        return;
    }
    for (i = 0; i < last; i++)
        out[i] = abs[i];
    out[last] = 0;
}

/* May the caller add or drop a name in the directory that holds `path`?
 * `victim` is the file about to disappear, or NULL for a create. */
static int may_mutate_dir(const char *path, const char *victim)
{
    proc_t *p = proc_current();
    if (!p)
        return 0; /* kernel-internal: allowed */

    char dir[GNUOS_PATH_MAX];
    parent_path(path, dir);

    uint32_t duid, dgid, dmode;
    int      ddir;
    if (vfs_owner(dir, &duid, &dgid, &dmode, &ddir, 1) < 0)
        return 0; /* let the real call report it */

    if (!proc_permitted(dmode, duid, dgid, 2 | 1, ddir))
        return -E_ACCES;

    if (victim && (dmode & 01000) && p->euid != 0 && p->euid != duid) {
        uint32_t fuid, fgid, fmode;
        int      fdir;
        if (vfs_owner(victim, &fuid, &fgid, &fmode, &fdir, 0) == 0 && p->euid != fuid)
            return -E_PERM;
    }
    return 0;
}

/* Parent directory of an absolute path, in a caller-supplied buffer: the
 * path up to (not including) the last '/', or "/" when there is no deeper
 * component.  Static-buffered rather than allocated: the fire path runs on
 * every namespace mutation, where a kmalloc failure must not change what
 * the caller observes. */
static const char *dirname_of(const char *path)
{
    static char buf[GNUOS_PATH_MAX];
    if (!path || path[0] != '/')
        return "/";
    /* Manual last-'/' scan: kstring.h does not declare strrchr and an
     * implicit int return would truncate the pointer on x86-64. */
    const char *slash = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            slash = p;
    if (!slash || slash == path)
        return "/";
    size_t n = (size_t)(slash - path);
    if (n >= sizeof buf)
        n = sizeof buf - 1;
    memcpy(buf, path, n);
    buf[n] = 0;
    return buf;
}

int vfs_unlink(const char *path)
{
    dcache_flush(); /* namespace or metadata is about to change */
    /* /dev/shm holds real tmpfs files; shm_unlink() must be able to remove
     * them even though other /dev paths are synthetic device nodes. */
    if (strncmp(path, "/dev/", 5) == 0 && strncmp(path, "/dev/shm/", 9) != 0) {
        /* A link that exists only in the symlink table is removable; leaving
         * the entry behind would keep readlink() answering for a name that
         * no longer exists.  Everything else under /dev is a device node. */
        int dr = vfs_dev_symlink_remove(path);
        return dr == -E_NOENT ? -E_PERM : dr;
    }
    int g = may_mutate_dir(path, path);
    if (g < 0)
        return g;
    /* cgroupfs files cannot be unlinked; the control files are part of the
     * hierarchy's shape, not directory entries. */
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return -E_PERM;
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (fs)
        return tmpfs_unlink(fs, rel);
    char       vrel[GNUOS_PATH_MAX];
    ext2_fs_t *vol = vol_for_write(path, vrel);
    if (!vol)
        return -E_NOENT;
    int r = fs_errno(ext2_unlink(vol, vrel));
    if (r == 0) {
        inotify_event_fire(path, IN_DELETE, 0);
        /* The parent directory changed too: fire IN_DELETE on every parent
         * prefix that ends at a '/' boundary, which is what directory
         * watches match against. */
        inotify_event_fire(dirname_of(path), IN_DELETE, 0);
    }
    return r;
}

/* AF_UNIX bind() materialises a VFS_SOCKET node in tmpfs so that chmod(2),
 * stat(2) and unlink(2) work on bound pathname sockets (/tmp/dbus-*, libICE's
 * /tmp/.ICE-unix/NNNN, ...).  Mirrors the O_CREAT path in vfs_file_open().
 *
 * Returns 1 when a node was actually created, 0 when there is no tmpfs home
 * for the path (or the create could not be completed) and the in-kernel bind
 * is still valid, or a negative errno for a genuine name collision.  Only a
 * positive return means unix_close() has a node to remove. */
int vfs_socket_bind(const char *path, uint32_t mode)
{
    dcache_flush(); /* namespace or metadata is about to change */
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (!fs)
        return 0; /* no tmpfs mount for this path -- no VFS node to create */
    int c = tmpfs_create_socket(fs, rel, mode);
    if (c == -E_EXIST)
        return -E_ADDRINUSE; /* the name is taken: Linux fails bind() */
    if (c < 0)
        return 0; /* missing parent / pool full: keep the in-kernel bind */
    inotify_event_fire(path, IN_CREATE, 0);
    inotify_event_fire(dirname_of(path), IN_CREATE, 0);
    return 1;
}

void vfs_socket_unbind(const char *path)
{
    uint64_t size;
    int      kind;
    /* Only remove the exact VFS_SOCKET node we created.  User space may have
     * unlink(2)'d it already, or replaced the name with a regular file or a
     * directory -- neither should be deleted by a socket close(). */
    if (vfs_stat(path, &size, &kind) < 0 || kind != VFS_SOCKET)
        return;
    if (vfs_unlink(path) == 0) {
        /* tmpfs_unlink() does not emit IN_DELETE (the ext2 branch does);
         * mirror the IN_CREATE fired by vfs_socket_bind(). */
        inotify_event_fire(path, IN_DELETE, 0);
        inotify_event_fire(dirname_of(path), IN_DELETE, 0);
    }
}

/*
 * rmdir(84).  The ext2 layer already knows how to remove a directory (see
 * ext2_unlink's isdir branch: it refuses a non-empty one with ENOTEMPTY and
 * drops the parent's ".." link), so this is just the VFS guard that rejects a
 * regular file the way POSIX requires -- unlink(2) is the call for those.
 */
int vfs_rmdir(const char *path)
{
    dcache_flush(); /* namespace or metadata is about to change */
    if (strncmp(path, "/dev/", 5) == 0)
        return -E_PERM;
    int g = may_mutate_dir(path, path);
    if (g < 0)
        return g;
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return cgfs_rmdir(crel);
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (fs)
        return tmpfs_rmdir(fs, rel);

    vfs_node_t n;
    int        r = resolve(path, &n, 0);
    if (r < 0)
        return r;
    if (n.kind != GK_DIR)
        return -E_NOTDIR;
    char       vrel[GNUOS_PATH_MAX];
    ext2_fs_t *vol = vol_for_write(path, vrel);
    if (!vol)
        return -E_NOENT;
    r = fs_errno(ext2_unlink(vol, vrel));
    if (r == 0) {
        uint32_t mask = IN_DELETE | IN_ISDIR;
        inotify_event_fire(path, mask, 0);
        inotify_event_fire(dirname_of(path), mask, 0);
    }
    return r;
}

int vfs_mkdir(const char *path)
{
    dcache_flush(); /* namespace or metadata is about to change */
    if (strncmp(path, "/dev/", 5) == 0)
        return -E_PERM;
    int g = may_mutate_dir(path, NULL);
    if (g < 0)
        return g;
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return cgfs_mkdir(crel);
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (fs)
        return tmpfs_mkdir(fs, rel, 0755);
    char       vrel[GNUOS_PATH_MAX];
    ext2_fs_t *vol = vol_for_write(path, vrel);
    if (!vol)
        return -E_NOENT;
    creator_from_caller(vol);
    int r = fs_errno(ext2_create(vol, vrel, 1, NULL));
    if (r == 0) {
        inotify_event_fire(path, IN_CREATE | IN_ISDIR, 0);
        inotify_event_fire(dirname_of(path), IN_CREATE | IN_ISDIR, 0);
    }
    return r;
}

int vfs_symlink(const char *target, const char *path)
{
    if (strncmp(path, "/dev/", 5) == 0)
        return vfs_dev_symlink(path, target);
    int g = may_mutate_dir(path, NULL);
    if (g < 0)
        return g;
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return -E_PERM; /* cgroupfs has no symlinks */
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (fs) {
        int r = tmpfs_symlink(fs, target, rel);
        if (r == 0) {
            inotify_event_fire(path, IN_CREATE, 0);
            inotify_event_fire(dirname_of(path), IN_CREATE, 0);
        }
        return r;
    }
    char       vrel[GNUOS_PATH_MAX];
    ext2_fs_t *vol = vol_for_write(path, vrel);
    if (!vol)
        return -E_NOENT;
    creator_from_caller(vol);
    int r = fs_errno(ext2_symlink(vol, target, vrel));
    if (r == 0) {
        inotify_event_fire(path, IN_CREATE, 0);
        inotify_event_fire(dirname_of(path), IN_CREATE, 0);
    }
    return r;
}

int vfs_link(const char *oldpath, const char *newpath)
{
    dcache_flush(); /* namespace or metadata is about to change */
    if (strncmp(oldpath, "/dev/", 5) == 0 || strncmp(newpath, "/dev/", 5) == 0)
        return -E_PERM;
    int g = may_mutate_dir(newpath, NULL);
    if (g < 0)
        return g;
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(oldpath, crel) || vfs_route_cgroup(newpath, crel))
        return -E_PERM; /* cgroupfs has no hard links */
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(newpath, rel);
    if (fs)
        return -E_OPNOTSUPP; /* tmpfs has no inode sharing */
    char       orel[GNUOS_PATH_MAX], nrel[GNUOS_PATH_MAX];
    ext2_fs_t *ovol = vol_for_write(oldpath, orel);
    ext2_fs_t *nvol = vol_for_write(newpath, nrel);
    if (!ovol || !nvol)
        return -E_NOENT;
    if (ovol != nvol)
        return -E_XDEV; /* a hard link cannot cross volumes, as on Linux */
    int r = fs_errno(ext2_link(ovol, orel, nrel));
    if (r == 0) {
        inotify_event_fire(newpath, IN_CREATE, 0);
        inotify_event_fire(dirname_of(newpath), IN_CREATE, 0);
    }
    return r;
}

/* statfs(2)/fstatfs(2).  GNOS has one real filesystem (the ext2 root) plus
 * tmpfs and kernfs-backed pseudo filesystems; each reports its own Linux
 * f_type magic so user space can identify what is mounted where. */
int vfs_statfs(const char *path, void *out)
{
    if (!out)
        return -E_NOENT;

    kstatfs_t *st = (kstatfs_t *)out;
    memset(st, 0, sizeof *st);

    /* A tmpfs mount reports its configured size (size= mount option, capped
     * by the shared arena).  Longest-prefix match, like the route checks. */
    if (path && path[0] == '/') {
        int best = -1, bestlen = -1;
        for (int i = 0; i < g_mount_count; i++) {
            if (g_mounts[i].type != MT_TMPFS || !g_mounts[i].fs)
                continue;
            const char *m = g_mounts[i].mnt;
            int ml = (int)strlen(m);
            if ((strcmp(path, m) == 0 ||
                 (strncmp(path, m, ml) == 0 && path[ml] == '/')) && ml > bestlen) {
                best = i;
                bestlen = ml;
            }
        }
        if (best >= 0) {
            uint64_t blocks = 0, bfree = 0;
            tmpfs_statfs(g_mounts[best].fs, &blocks, &bfree);
            /* Was 0x858458f6 -- RAMFS_MAGIC, not TMPFS_MAGIC -- so the same
             * filesystem reported two different magics depending on which
             * branch answered.  coreutils keys its "tmpfs" label off this. */
            st->f_type   = TMPFS_MAGIC;
            st->f_bsize  = 1024;
            st->f_frsize = 1024;
            st->f_blocks = blocks;
            st->f_bfree  = bfree;
            st->f_bavail = bfree;
            st->f_namelen = VFS_NAME_MAX - 1;
            return 0;
        }
    }

    /* Kernfs-backed pseudo filesystems.  Checked before the tmpfs-root
     * fallback so a mounted /proc or /sys still identifies itself when the
     * real root itself lives on tmpfs. */
    if (path && path[0] == '/') {
        char      rel[GNUOS_PATH_MAX];
        kernfs_t *kfs = kernfs_route(path, rel);
        if (kfs) {
            uint32_t magic = 0;
            if (strcmp(kfs->prefix, "/proc") == 0)
                magic = PROC_SUPER_MAGIC;
            else if (strcmp(kfs->prefix, "/sys/fs/cgroup") == 0)
                magic = CGROUP2_SUPER_MAGIC;
            else if (strcmp(kfs->prefix, "/sys/kernel/security") == 0)
                magic = SECURITYFS_MAGIC;
            else if (strcmp(kfs->prefix, "/sys/fs/smackfs") == 0)
                magic = SMACKFS_MAGIC;
            else if (strcmp(kfs->prefix, "/sys/fs/pstore") == 0)
                magic = PSTORE_MAGIC;
            else if (strcmp(kfs->prefix, "/sys/fs/bpf") == 0)
                magic = BPF_FS_MAGIC;
            else if (strcmp(kfs->prefix, "/sys") == 0)
                magic = SYSFS_MAGIC;
            else if (strcmp(kfs->prefix, "/debug") == 0)
                magic = DEBUGFS_MAGIC;
            else if (strcmp(kfs->prefix, "/dev/pts") == 0)
                magic = DEVPTS_SUPER_MAGIC;
            else if (strcmp(kfs->prefix, "/dev") == 0)
                magic = TMPFS_MAGIC; /* devtmpfs is tmpfs-backed on Linux */
            if (magic) {
                st->f_type    = magic;
                st->f_bsize   = 4096;
                st->f_frsize  = 4096;
                st->f_namelen = VFS_NAME_MAX - 1;
                return 0;
            }
        }
    }

    /* tmpfs first, root instance included: after a pivot onto tmpfs, statfs("/")
     * has to describe the RAM filesystem, not the ext2 volume that used to be
     * there. */
    {
        char     rel[GNUOS_PATH_MAX];
        tmpfs_t *tfs = path ? vfs_route_tmpfs(path, rel) : g_root_tfs;
        if (tfs) {
            uint64_t tb = 0, tbf = 0; /* blocks, blocks-free (1 KiB units) */
            tmpfs_statfs(tfs, &tb, &tbf);
            /* tmpfs_statfs counts 1 KiB blocks; claiming f_bsize 4096 next to
             * those counts overstated every tmpfs by 4x. */
            st->f_type    = TMPFS_MAGIC;
            st->f_bsize   = 1024;
            st->f_frsize  = 1024;
            st->f_blocks  = tb;
            st->f_bfree   = tbf;
            st->f_bavail  = tbf;
            st->f_files   = 0;
            st->f_ffree   = 0;
            st->f_namelen = VFS_NAME_MAX - 1;
            return 0;
        }
    }

    ext2_fs_t *vol = NULL;
    {
        char rel[GNUOS_PATH_MAX];
        if (path && !vfs_route_ext2(path, &vol, rel))
            return -E_NOENT;
    }
    if (!vol) /* path == NULL: the caller asked for the root filesystem */
        vol = g_root_fs;

    uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0;
    ext2_usage(vol, &blocks, &bfree, &files, &ffree);

    st->f_type    = EXT2_SUPER_MAGIC;
    st->f_bsize   = vol->block_size;
    st->f_frsize  = vol->block_size;
    st->f_blocks  = blocks;
    st->f_bfree   = bfree;
    st->f_bavail  = bfree;
    st->f_files   = files;
    st->f_ffree   = ffree;
    st->f_namelen = 255;
    return 0;
}

int vfs_is_mount_root(const char *path)
{
    if (!path || path[0] != '/')
        return 0;
    if (strcmp(path, "/") == 0)
        return 1;
    for (int i = 0; i < g_mount_count; i++) {
        if (mount_is_detached(i))
            continue;
        if (strcmp(g_mounts[i].mnt, path) == 0)
            return 1;
    }
    return kernfs_mounted(path);
}

int vfs_readlink(const char *path, char *buf, uint32_t cap)
{
    /* 与 resolve() 一样先走 MT_BIND 重定向：在 chroot / pivot_root 沙箱里，
     * /proc 可能挂载在 <chroot>/proc（bind 自 /proc），用户 readlink
     * "/proc/self/fd/N" 转成全局路径后是 <chroot>/proc/self/fd/N，必须先
     * 重定向回源路径 /proc/self/fd/N 再匹配 procfs。 */
    if (path) {
        static char bind_rl[MAX_CPUS][GNUOS_PATH_MAX];
        static char bind_rl_scr[MAX_CPUS][GNUOS_PATH_MAX];
        int cid = cpu_self()->id % MAX_CPUS;
        if (bind_redirect(path, bind_rl[cid], bind_rl_scr[cid]))
            path = bind_rl[cid];
        {
            static char pmrl[MAX_CPUS][GNUOS_PATH_MAX];
            if (route_pseudo_mount_prefix(path, pmrl[cid]))
                path = pmrl[cid];
        }
    }
    if (strncmp(path, "/dev/", 5) == 0) {
        for (int i = 0; i < g_dev_symlink_count; i++)
            if (strcmp(g_dev_symlinks[i].path, path) == 0) {
                size_t n = strlen(g_dev_symlinks[i].target);
                if (n >= cap)
                    n = cap - 1;
                memcpy(buf, g_dev_symlinks[i].target, n);
                buf[n] = 0;
                return (int)n;
            }
        return -E_INVAL;
    }

    /* procfs owns every link under /proc, and its readlink has to work even
     * though the node is not on a mount: /proc/self/fd/N (libc's ttyname())
     * and /proc/self/exe (llvm::sys::fs::getMainExecutable, apk.static's
     * re-exec).  Letting these fall through to ext2_readlink returned
     * ENOENT, which made clang compute an empty executable path and every
     * spawned job exec "/" with EACCES.  ("/proc" itself, and not
     * "/procfoo": check the boundary character.) */
    if (strncmp(path, "/proc", 5) == 0 && (path[5] == '\0' || path[5] == '/'))
        return procfs_readlink(path, buf, cap);

    /* /sys links (subsystem, device, class, /sys/dev/char/<maj:min>) answer
     * with the tree-relative target the kobject layer computes. */
    if (strncmp(path, "/sys", 4) == 0 && (path[4] == '\0' || path[4] == '/'))
        return sysfs_readlink(path, buf, cap);

    /* tmpfs first: vfs_symlink() has always been willing to create a link on
     * a tmpfs, so reading one back has to work too -- otherwise `ln -s`
     * succeeds and `readlink` comes back empty. */
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *tfs = vfs_route_tmpfs(path, rel);
    if (tfs)
        return tmpfs_readlink(tfs, rel, buf, cap);

    if (!g_root_ok)
        return -E_NOENT;
    /* ext2_readlink returns the target length (>= 0) on success and a
     * negative EXT2_ code on failure.  Do NOT run the length through
     * fs_errno -- it would map a positive length to -E_INVAL. */
    char       vrel[GNUOS_PATH_MAX];
    ext2_fs_t *vol = vol_for_write(path, vrel);
    if (!vol)
        return -E_INVAL;
    int r = ext2_readlink(vol, vrel, buf, cap);
    return r < 0 ? fs_errno(r) : r;
}

int vfs_rename(const char *src, const char *dst)
{
    dcache_flush(); /* namespace or metadata is about to change */
    if (strncmp(src, "/dev/", 5) == 0 || strncmp(dst, "/dev/", 5) == 0)
        return -E_PERM;
    /* cgroup names are fixed by the hierarchy; rename is refused (Linux
     * answers EPERM here too). */
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(src, crel) || vfs_route_cgroup(dst, crel))
        return -E_PERM;

    /* A rename removes a name from one directory and adds one to another, so
     * both parents have to allow it. */
    int g = may_mutate_dir(src, src);
    if (g < 0)
        return g;
    g = may_mutate_dir(dst, NULL);
    if (g < 0)
        return g;

    /* rename(2) is defined to fail across filesystems, and coreutils leans on
     * that: mv catches EXDEV and falls back to copy-then-unlink.  Routing both
     * paths first and comparing the instances is what makes the distinction --
     * before this, every rename went to ext2, so `mv` on a tmpfs failed with a
     * bare ENOENT that mv had no fallback for. */
    char       srel[GNUOS_PATH_MAX], drel[GNUOS_PATH_MAX];
    ext2_fs_t *svol, *dvol;
    tmpfs_t *sfs = vfs_route_tmpfs(src, srel);
    tmpfs_t *dfs = vfs_route_tmpfs(dst, drel);
    if (sfs != dfs)
        return -E_XDEV;
    if (sfs) {
        int r = tmpfs_rename(sfs, srel, drel);
        if (r == 0) {
            /* One atomic op, two observations: MOVED_FROM on the old name
             * and MOVED_TO on the new, sharing a cookie the way Linux
             * watchers correlate a rename pair. */
            uint32_t cookie = 0;
            inotify_event_fire(src, IN_MOVED_FROM, cookie);
            inotify_event_fire(dst, IN_MOVED_TO, cookie);
            inotify_event_fire(dirname_of(src), IN_MOVED_FROM, cookie);
            inotify_event_fire(dirname_of(dst), IN_MOVED_TO, cookie);
        }
        return r;
    }

    svol = vol_for_write(src, srel);
    dvol = vol_for_write(dst, drel);
    if (!svol || !dvol)
        return -E_NOENT;
    if (svol != dvol)
        return -E_XDEV; /* cross-volume rename needs copy -- not done here */
    int r = fs_errno(ext2_rename(svol, srel, drel));
    if (r == 0) {
        uint32_t cookie = 0;
        inotify_event_fire(src, IN_MOVED_FROM, cookie);
        inotify_event_fire(dst, IN_MOVED_TO, cookie);
        inotify_event_fire(dirname_of(src), IN_MOVED_FROM, cookie);
        inotify_event_fire(dirname_of(dst), IN_MOVED_TO, cookie);
    }
    return r;
}

/*
 * truncate(2)/ftruncate(2).  Both filesystems grow into a hole and zero on
 * the way down; see ext2_setsize() and tmpfs_setsize() for why the zeroing is
 * not optional.
 */
int vfs_truncate(const char *path, uint64_t len)
{
    dcache_flush(); /* namespace or metadata is about to change */
    /* /dev/shm is a tmpfs mount, not a synthetic device, so truncating a
     * shared-memory file must reach the tmpfs routing below. */
    if (strncmp(path, "/dev/", 5) == 0 && strncmp(path, "/dev/shm/", 9) != 0)
        return -E_INVAL;

    /* Control files have no size to truncate. */
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return -E_PERM;

    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (fs)
        return tmpfs_setsize(fs, rel, len);

    if (!g_root_ok)
        return -E_NOENT;

    vfs_node_t node;
    int        r = resolve(path, &node, 1);
    if (r < 0)
        return r;
    if (node.kind == VFS_DIR)
        return -E_ISDIR;
    if (node.kind != VFS_FILE)
        return -E_INVAL;

    return fs_errno(ext2_setsize(node_vol(&node), &node.e2, len));
}

/* ---- open-file table -------------------------------------------------- */
static vfs_file_t *get(int h)
{
    if (h < 0 || h >= VFS_MAX_FILES || g_files[h].refs <= 0)
        return NULL;
    return &g_files[h];
}

static int slot_alloc(void)
{
    for (int h = 0; h < VFS_MAX_FILES; h++)
        if (!g_files[h].refs)
            return h;
    return -E_MFILE;
}

/* Public path → node resolution (mm/swap.c uses it to find /swapfile). */
int vfs_resolve_node(const char *path, vfs_node_t *out, int follow)
{
    return resolve(path, out, follow);
}

int vfs_file_open(const char *path, int flags)
{
    vfs_node_t node;
    int        r = resolve(path, &node, 1);

    if (r == -E_NOENT && (flags & O_CREAT)) {
        /* Nothing may be created on a cgroup mount: the files are part of
         * the hierarchy, not directory entries. */
        char crel[GNUOS_PATH_MAX];
        if (vfs_route_cgroup(path, crel))
            return -E_PERM;
        char     rel[GNUOS_PATH_MAX];
        tmpfs_t *fs = vfs_route_tmpfs(path, rel);
        if (fs) {
            int c = tmpfs_create_file(fs, rel, 0644);
            if (c < 0)
                return c;
            inotify_event_fire(path, IN_CREATE, 0);
            inotify_event_fire(dirname_of(path), IN_CREATE, 0);
            r = resolve(path, &node, 1);
        } else {
            char       vrel[GNUOS_PATH_MAX];
            ext2_fs_t *vol = vol_for_write(path, vrel);
            if (!vol)
                return -E_NOENT; /* no volume covers the path: ENOTDIR-ish */
            creator_from_caller(vol);
            int c = ext2_create(vol, vrel, 0, NULL);
            if (c != EXT2_OK)
                return fs_errno(c);
            inotify_event_fire(path, IN_CREATE, 0);
            inotify_event_fire(dirname_of(path), IN_CREATE, 0);
            r = resolve(path, &node, 1);
        }
    }
    if (r < 0)
        return r;

    /* Real owner/group/other permission check against the caller's
     * effective ids.  Root is exempt; O_TRUNC counts as a write.  Nodes
     * with no recorded mode (pipes, anon fds) are not checked here. */
    {
        int want;
        switch (flags & 3 /* O_ACCMODE */) {
        case 1:
            want = 2;
            break; /* O_WRONLY */
        case 2:
            want = 6;
            break; /* O_RDWR   */
        default:
            want = 4;
            break; /* O_RDONLY */
        }
        if (flags & O_TRUNC)
            want |= 2;

        proc_t *p = proc_current();
        if (p && node.mode != 0 && p->euid != 0) {
            uint32_t shift;
            if (p->euid == node.uid)
                shift = 6; /* owner bits */
            else if (p->egid == node.gid)
                shift = 3; /* group bits */
            else
                shift = 0; /* other bits */
            if (((node.mode >> shift) & 7 & want) != want)
                return -E_ACCES;
        }
    }

    if ((flags & O_TRUNC) && node.kind == VFS_FILE && node.size) {
        char     trel[GNUOS_PATH_MAX];
        tmpfs_t *tfs = vfs_route_tmpfs(path, trel);
        if (tfs)
            tmpfs_truncate(tfs, trel);
        else
            ext2_truncate(node_vol(&node), &node.e2);
        node.size = 0;
    }

    /* cgroup device filter: a cgroup with a BPF_PROG_TYPE_CGROUP_DEVICE
     * program attached votes on every device node its tasks open.  No
     * program anywhere (the normal case) costs one branch. */
    if (node.kind == VFS_CHARDEV || node.kind == VFS_BLOCKDEV) {
        int br = bpf_device_guard(&node, path, flags);
        if (br < 0)
            return br;
    }

    /* The fd is about to hold a reference on this node.  For a tmpfs file
     * that is what keeps an unlinked shared-memory object alive. */
    tmpfs_retain(&node);

    int h = slot_alloc();
    if (h < 0)
        return h;

    g_files[h].refs  = 1;
    g_files[h].node  = node;
    g_files[h].pos   = (flags & O_APPEND) ? node.size : 0;
    g_files[h].flags = flags;
    strncpy(g_files[h].path, path, VFS_PATH_MAX - 1);
    g_files[h].path[VFS_PATH_MAX - 1] = 0;
    /* Resolve the mount id once, while the path is still in hand, so a later
     * statx(STATX_MNT_ID) / fdinfo read reports the mount this descriptor was
     * opened under -- not whatever mount happens to cover the path now. */
    g_files[h].mnt_id = vfs_mount_id_for_path(path);

    /* A FIFO's ends are counted by descriptors, not by its creator: mkfifo()
     * leaves both at zero, exactly like a FIFO nobody has opened yet, so a
     * read end with no writer sees EOF instead of blocking forever and a
     * write end with no reader gets SIGPIPE.  This is the only place that
     * can add an end; vfs_file_unref() takes it off again. */
    if (g_files[h].node.kind == VFS_PIPE && g_files[h].node.priv) {
        pipe_t *pp = (pipe_t *)g_files[h].node.priv;
        if (pp->named)
            pp->fds++;
        if (pipe_holds_wr(flags))
            pp->writers++;
        if (pipe_holds_rd(flags))
            pp->readers++;
    }

    /* Per-open-file state (DRM's struct drm_file): created against the
     * file table's own node copy so two opens of /dev/dri/card0 never share
     * a handle table or event queue.  A failure releases the slot. */
    if (g_files[h].node.ops && g_files[h].node.ops->open) {
        int r = g_files[h].node.ops->open(&g_files[h].node);
        if (r < 0) {
            g_files[h].refs = 0;
            return r;
        }
    }
    return h;
}

const char *vfs_file_path(int h)
{
    vfs_file_t *f = get(h);
    return f ? f->path : NULL;
}

/* Read `len` bytes from fd at `off` into kernel `buf`; returns the byte
 * count (<= len), 0 at EOF, or a negative errno.  Used by mmap of regular
 * files so the kernel can populate the mapping with the file's contents. */
int vfs_pread_fd(int h, uint64_t off, void *buf, uint32_t len)
{
    const vfs_node_t *n = vfs_file_node(h);
    if (!n)
        return -E_BADF;
    return (int)fs_node_read((vfs_node_t *)n, off, buf, len);
}

/* The opening path of the current process's descriptor `fd`, for procfs's
 * /proc/self/fd links: musl's ttyname() resolves the fd it was handed by
 * reading the link and stat()ing both ends.  Returns 0 and fills buf, or a
 * negative errno. */
int vfs_path_of_fd(int fd, char *buf, uint32_t cap)
{
    proc_t *p = proc_current();
    if (!p || fd < 0 || fd >= PROC_MAX_FD || p->files->fds[fd] < 0)
        return -E_BADF;

    const char *path = vfs_file_path(p->files->fds[fd]);
    if (!path)
        return -E_INVAL;
    size_t l = strlen(path);
    if (l >= cap)
        return -E_NOSPC;
    memcpy(buf, path, l + 1);
    return (int)l;
}

const vfs_ops_t *vfs_file_ops(int h)
{
    vfs_file_t *f = get(h);
    return f ? f->node.ops : NULL;
}

const vfs_node_t *vfs_file_node(int h)
{
    vfs_file_t *f = get(h);
    return f ? &f->node : NULL;
}

int vfs_file_flags(int h)
{
    vfs_file_t *f = get(h);
    return f ? f->flags : 0;
}

void vfs_file_setfl(int h, int nonblock)
{
    vfs_file_t *f = get(h);
    if (!f)
        return;
    f->flags = (f->flags & ~O_NONBLOCK) | (nonblock ? O_NONBLOCK : 0);
}

int vfs_chmod(const char *path, uint32_t mode)
{
    dcache_flush(); /* namespace or metadata is about to change */
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return -E_PERM; /* cgroupfs modes are fixed */

    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *fs = vfs_route_tmpfs(path, rel);
    if (fs)
        return tmpfs_chmod(fs, rel, mode);

    vfs_node_t n;
    int        r = resolve(path, &n, 1);
    if (r < 0)
        return r;

    /* Device nodes and pipes have no inode to write the bits back to; report
     * success anyway, because the caller only ever loosens permissions we do
     * not enforce in the first place. */
    if (!n.e2.ino)
        return 0;

    return fs_errno(ext2_chmod(node_vol(&n), &n.e2, (uint16_t)mode));
}

/*
 * chown(2)/lchown(2).  Only root may hand a file to another user; a plain
 * owner may at most move it between groups it is a member of, and that check
 * lives in the syscall layer where the credentials are.  Here we only refuse
 * what the filesystem cannot express.
 */
int vfs_chown(const char *path, uint32_t uid, uint32_t gid, int follow)
{
    dcache_flush(); /* namespace or metadata is about to change */
    char crel[GNUOS_PATH_MAX];
    if (vfs_route_cgroup(path, crel))
        return -E_PERM; /* cgroupfs keeps no owners */

    char rel[GNUOS_PATH_MAX];
    if (vfs_route_tmpfs(path, rel))
        return 0; /* tmpfs keeps no owner; accept and forget */

    vfs_node_t n;
    int        r = resolve(path, &n, follow);
    if (r < 0)
        return r;

    if (!n.e2.ino)
        return 0; /* device node or pipe: nothing to write back to */

    return fs_errno(ext2_chown(node_vol(&n), &n.e2, uid, gid));
}

int vfs_fchown(int h, uint32_t uid, uint32_t gid)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    if (!f->node.e2.ino)
        return 0;
    return fs_errno(ext2_chown(node_vol(&f->node), &f->node.e2, uid, gid));
}

/*
 * Report a path's owner and permission bits without building a whole stat.
 * The permission checks in the syscall layer call this on the parent
 * directory as well as on the file itself, so it has to be cheap.
 */
int vfs_owner(const char *path, uint32_t *uid, uint32_t *gid, uint32_t *mode, int *is_dir,
              int follow)
{
    char     rel[GNUOS_PATH_MAX];
    tmpfs_t *tfs = vfs_route_tmpfs(path, rel);
    if (tfs) {
        /* tmpfs keeps no owner and is world-writable scratch space by design
         * (/tmp, /run, /dev/shm), so the only thing worth looking up is
         * whether the name exists and whether it is a directory. */
        vfs_node_t tn;
        if (tmpfs_resolve(tfs, rel, &tn) < 0)
            return -E_NOENT;
        if (uid)
            *uid = 0;
        if (gid)
            *gid = 0;
        if (mode)
            *mode = 0777;
        if (is_dir)
            *is_dir = (tn.kind == VFS_DIR);
        return 0;
    }

    vfs_node_t n;
    int        r = resolve(path, &n, follow);
    if (r < 0)
        return r;

    if (uid)
        *uid = n.e2.uid;
    if (gid)
        *gid = n.e2.gid;
    if (is_dir)
        *is_dir = (n.kind == VFS_DIR);

    if (mode) {
        uint32_t m = n.e2.mode & 0x0FFF;
        if (!n.e2.ino)
            /* A disk is not world-writable even on a system with no security
             * boundary to speak of: handing every process the raw block
             * device makes every file permission below it decorative. */
            m = (n.kind == VFS_BLOCKDEV) ? 0660 : (n.kind == VFS_CHARDEV) ? 0666 : 0777; /* pipe */
        else if (m == 0)
            m = (n.kind == VFS_DIR) ? 0755 : 0644;
        *mode = m;
    }
    return 0;
}

/* Stamp newly created inodes with this owner (see ext2_set_creator). */
/* ---- multi-volume self-test -------------------------------------------
 *
 * Runs at boot, after the root image is mounted.  It mounts the *same* image
 * a second time at /tmp, which is exactly the case that proves routing: the
 * root volume's /tmp is an empty directory, so "/tmp/bin" can only resolve if
 * the lookup went through the second instance.  Then it drives pivot_root
 * through the four refusals and one real swing, restoring the mount table
 * afterwards so the boot sequence sees the namespace it started with.
 *
 * Honest limits: both volumes share one buffer, so this cannot show that a
 * write lands in only one of them (image-mode ext2 has no block cache, both
 * instances read the live bytes).  What it does show is the routing, the
 * per-node volume stamp, the swing and the refusals.
 */
int vfs_selftest(void)
{
    if (!g_root_ok || !g_boot_fs.img || !g_boot_fs.img_size) {
        dbg_puts("VFS: multi-volume self-test SKIP (no root image)\r\n");
        return -1;
    }

    int ok = 1;
    int r  = vfs_mount_image("/tmp", g_boot_fs.img, g_boot_fs.img_size);
    if (r < 0) {
        dbg_puts("VFS: multi-volume self-test SKIP (mount failed)\r\n");
        return -1;
    }
    ext2_fs_t *vol2 = g_mounts[g_mount_count - 1].e2;

    /* 1. routing: /tmp is empty on the boot volume, so /tmp/bin only exists
     *    through the second instance. */
    vfs_node_t n;
    if (resolve("/tmp/bin", &n, 1) < 0 || node_vol(&n) != vol2)
        ok = 0;
    /* 2. the boot volume is untouched by that: /bin still belongs to it. */
    if (resolve("/bin", &n, 1) < 0 || node_vol(&n) != &g_boot_fs)
        ok = 0;

    /* 3. refusals. */
    if (vfs_pivot_root("/bin", "/bin/tmp") != -E_INVAL)   /* not a mount point */
        ok = 0;
    if (vfs_pivot_root("/tmp", "/bin") != -E_INVAL)       /* put_old outside */
        ok = 0;
    if (vfs_pivot_root("/tmp", "/tmp/nope") != -E_NOTDIR) /* not a directory */
        ok = 0;
    if (vfs_pivot_root("/", "/tmp") != -E_INVAL)          /* already the root */
        ok = 0;

    /* 4. the real swing, then put the namespace back exactly as it was. */
    static gfs_mount_t saved[MAX_MOUNTS]; /* 68 KiB: static, not stack */
    int                saved_count = g_mount_count;
    ext2_fs_t  *saved_root  = g_root_fs;
    memcpy(saved, g_mounts, sizeof(saved[0]) * (size_t)saved_count);

    if (vfs_pivot_root("/tmp", "/tmp/bin") < 0) {
        ok = 0;
    } else {
        if (g_root_fs != vol2)
            ok = 0;
        /* the old tree is now the mount at /bin, so /bin/boot-marker-free
         * lookups still work and resolve through the boot instance */
        if (resolve("/", &n, 1) < 0 || node_vol(&n) != vol2)
            ok = 0;
    }
    memcpy(g_mounts, saved, sizeof(saved[0]) * (size_t)saved_count);
    g_mount_count = saved_count;
    g_root_fs     = saved_root;
    dcache_flush();

    /* 5. a write through the mount: created relative to vol2's root, so it
     *    must show up at /tmp/probe and nowhere the root volume can serve
     *    from a *different* directory. */
    int fd = vfs_file_open("/tmp/probe", O_CREAT | O_WRONLY);
    if (fd < 0) {
        ok = 0;
    } else {
        vfs_file_unref(fd);
        if (resolve("/tmp/probe", &n, 1) < 0 || node_vol(&n) != vol2)
            ok = 0;
    }

    /* the probe file lived on the shared image buffer: take it back out so the
     * rest of the boot sees the filesystem it started with */
    vfs_unlink("/tmp/probe");

    /* 6. unmount frees the instance and gives /tmp back to the root volume. */
    if (vfs_umount("/tmp") < 0)
        ok = 0;
    if (resolve("/tmp/bin", &n, 1) >= 0)
        ok = 0; /* would mean the mount survived */

    /* 7. the same swing, but onto a tmpfs -- the RAM-root case.  The proof is
     *    a write that must land in RAM and must *not* appear on the ext2 boot
     *    volume, plus the old tree staying reachable under put_old. */
    if (vfs_mount_tmpfs("/mnt") < 0) {
        ok = 0;
    } else {
        tmpfs_t *tfs = g_mounts[g_mount_count - 1].fs;
        if (vfs_mkdir("/mnt/old") < 0)
            ok = 0;

        memcpy(saved, g_mounts, sizeof(saved[0]) * (size_t)g_mount_count);
        saved_count  = g_mount_count;
        saved_root   = g_root_fs;
        tmpfs_t *saved_tfs = g_root_tfs;

        if (vfs_pivot_root("/mnt", "/mnt/old") < 0) {
            ok = 0;
        } else {
            int fd = vfs_file_open("/fresh", O_CREAT | O_WRONLY);
            if (fd < 0) {
                ok = 0;
            } else {
                vfs_file_unref(fd);
                ext2_dirent_t de;
                if (resolve("/fresh", &n, 1) < 0)
                    ok = 0;
                if (ext2_lookup_ex(&g_boot_fs, "/fresh", &de, 1, NULL))
                    ok = 0; /* it leaked onto the disk volume: not a real root */
            }
            if (g_root_tfs != tfs)
                ok = 0;
            if (resolve("/old/bin", &n, 1) < 0)
                ok = 0; /* the old root is not reachable at put_old */
            vfs_unlink("/fresh");
        }

        memcpy(g_mounts, saved, sizeof(saved[0]) * (size_t)saved_count);
        g_mount_count = saved_count;
        g_root_fs     = saved_root;
        g_root_tfs    = saved_tfs;
        dcache_flush();
        vfs_umount("/mnt");
    }

    dbg_puts("VFS: multi-volume self-test ");
    dbg_puts(ok ? "PASS (route/write/pivot/refuse/umount/tmpfs-root)\r\n" : "FAIL\r\n");

    /* The mount API runs after the tree is back to its boot shape, so it can
     * use /tmp as a scratch mount point without inheriting test residue. */
    int api_ok = vfs_mount_api_selftest();
    dbg_puts("VFS: mount-API self-test ");
    dbg_puts(api_ok ? "PASS (fsopen/fsconfig/fsmount/move_mount/registry/sync)\r\n" : "FAIL\r\n");

    /* devtmpfs: the device table grows past the old 128-entry array, the
     * /dev symlink table grows past the old 32 slots and gives them back on
     * removal, and a tree-walk child of /dev carries the device's own rdev
     * and driver ops (not the kernfs placeholder). */
    int dev_ok = 1;
    if (dev_table_reserve(300) < 0 || g_dev_cap < 300)
        dev_ok = 0;

    int links_before = g_dev_symlink_count;
    for (int i = 0; i < 40; i++) {
        char p[32];
        memcpy(p, "/dev/zzlnk", 10);
        p[10] = (char)('0' + i / 10);
        p[11] = (char)('0' + i % 10);
        p[12] = 0;
        if (vfs_dev_symlink(p, "/tmp") < 0)
            dev_ok = 0;
    }
    if (g_dev_symlink_count < links_before + 40)
        dev_ok = 0;
    for (int i = 0; i < 40; i++) {
        char p[32];
        memcpy(p, "/dev/zzlnk", 10);
        p[10] = (char)('0' + i / 10);
        p[11] = (char)('0' + i % 10);
        p[12] = 0;
        if (vfs_dev_symlink_remove(p) < 0)
            dev_ok = 0;
    }
    if (g_dev_symlink_count != links_before)
        dev_ok = 0;

    vfs_node_t droot, ddirect, dwalk;
    if (resolve("/dev", &droot, 1) == 0 && resolve("/dev/null", &ddirect, 1) == 0 &&
        vfs_node_child(&droot, "null", &dwalk) == 0) {
        if (dwalk.kind != ddirect.kind || dwalk.rdev != ddirect.rdev ||
            dwalk.ops != ddirect.ops)
            dev_ok = 0;
    } else {
        dev_ok = 0;
    }
    dbg_puts("VFS: devtmpfs self-test ");
    dbg_puts(dev_ok ? "PASS (heap registry/heap symlinks/kernfs device metadata)\r\n"
                    : "FAIL\r\n");

    return (ok && api_ok && dev_ok) ? 0 : -E_INVAL;
}

void vfs_set_creator(uint32_t uid, uint32_t gid)
{
    /* Every volume, not just the root: a file created on a mount point has
     * to be owned by the caller too, and each instance carries its own
     * stamp. */
    ext2_set_creator(g_root_fs, uid, gid);
    for (int i = 0; i < g_mount_count; i++)
        if (g_mounts[i].type == MT_EXT2 && g_mounts[i].e2)
            ext2_set_creator(g_mounts[i].e2, uid, gid);
}

int vfs_anon_open(int kind, const vfs_ops_t *ops, void *priv, int flags)
{
    int h = slot_alloc();
    if (h < 0)
        return h;

    memset(&g_files[h], 0, sizeof(g_files[h]));
    g_files[h].refs  = 1;
    g_files[h].flags = flags;
    strncpy(g_files[h].node.name, "anon", VFS_NAME_MAX - 1);
    g_files[h].node.kind = kind;
    g_files[h].node.ops  = ops;
    g_files[h].node.priv = priv;
    return h;
}

/* Give an anonymous node a size.  Its owner knows how large the object is
 * (a dma-buf, say) and fstat(2) has to report it; the node starts at zero
 * because vfs_anon_open() has no way to know. */
int vfs_anon_set_size(int h, uint64_t size)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    f->node.size = size;
    return 0;
}

int vfs_pipe(int *read_handle, int *write_handle)
{
    pipe_t *p = NULL;
    for (int i = 0; i < VFS_MAX_PIPES; i++) {
        if (!g_pipes[i].used) {
            p = &g_pipes[i];
            break;
        }
    }
    if (!p)
        return -E_NOMEM;

    /* Both ends must be reservable, or neither is. */
    int rh = slot_alloc();
    if (rh < 0)
        return rh;
    g_files[rh].refs = 1; /* claim it while we look again */

    int wh = slot_alloc();
    if (wh < 0) {
        g_files[rh].refs = 0;
        return wh;
    }

    p->used    = 1;
    p->named   = 0;
    p->readers = 1;
    p->writers = 1;
    p->head = p->tail = p->count = 0;

    for (int k = 0; k < 2; k++) {
        int h = k ? wh : rh;
        memset(&g_files[h], 0, sizeof(g_files[h]));
        g_files[h].refs  = 1;
        g_files[h].flags = k ? O_WRONLY : O_RDONLY;
        strncpy(g_files[h].node.name, "pipe", VFS_NAME_MAX - 1);
        g_files[h].node.kind = VFS_PIPE;
        g_files[h].node.ops  = &g_pipe_ops;
        g_files[h].node.priv = p;
    }

    *read_handle  = rh;
    *write_handle = wh;
    return 0;
}

/* read()/write() on a socket are recvfrom()/sendto() with no address; the
 * socket index rides in node.priv, which is why sock.c can implement these
 * two without ever seeing the open-file table. */
static const vfs_ops_t g_sock_ops = {.read = sock_node_read, .write = sock_node_write};

int vfs_socket(int sock_index)
{
    int h = slot_alloc();
    if (h < 0)
        return h;

    memset(&g_files[h], 0, sizeof(g_files[h]));
    g_files[h].refs  = 1;
    g_files[h].flags = O_RDWR;
    strncpy(g_files[h].node.name, "socket", VFS_NAME_MAX - 1);
    g_files[h].node.kind = VFS_SOCKET;
    g_files[h].node.ops  = &g_sock_ops;
    g_files[h].node.priv = (void *)(uintptr_t)sock_index;
    return h;
}

int vfs_file_sock(int h)
{
    vfs_file_t *f = get(h);
    if (!f || f->node.kind != VFS_SOCKET)
        return -1;
    return (int)(uintptr_t)f->node.priv;
}

/* Which ends of a pipe_t does this descriptor hold?  fcntl(F_SETFL) folds
 * O_NONBLOCK into f->flags, so only the access-mode bits may be compared.
 * O_RDWR holds both ends -- that is how systemd opens /run/initctl. */
static int pipe_holds_rd(int flags) { return (flags & 3) != O_WRONLY; }
static int pipe_holds_wr(int flags) { return (flags & 3) != O_RDONLY; }

void vfs_file_ref(int h)
{
    vfs_file_t *f = get(h);
    if (!f)
        return;

    f->refs++;
    if (f->node.kind == VFS_PIPE) {
        pipe_t *p = (pipe_t *)f->node.priv;
        if (pipe_holds_wr(f->flags))
            p->writers++;
        if (pipe_holds_rd(f->flags))
            p->readers++;
    }
}

void vfs_file_unref(int h)
{
    vfs_file_t *f = get(h);
    if (!f)
        return;

    /* The last descriptor onto a socket closes it -- and for TCP that is not
     * a bookkeeping detail, it is what sends the FIN.  A negative priv is
     * an AF_UNIX socket (index -2 - priv); see unix.c. */
    if (f->node.kind == VFS_SOCKET) {
        if (--f->refs <= 0) {
            f->refs = 0;
            int s   = (int)(uintptr_t)f->node.priv;
            if (s <= -1000)
                nl_close(-1000 - s); /* AF_NETLINK: net/netlink */
            else if (s < 0)
                unix_close(-2 - s);
            else
                sock_close(s);
        }
        return;
    }

    if (f->node.kind == VFS_PIPE) {
        pipe_t *p = (pipe_t *)f->node.priv;

        /* Closing an end is a condition change a sleeper is watching for --
         * EOF for a blocked reader, EPIPE for a blocked writer (a writer
         * closing is precisely the EOF wakeup g_spawn()/dbus wait for on
         * their close-on-exec error pipe after a successful execve()).  The
         * counter bump and the wake therefore happen under the same lock the
         * sleeper parks under; a bare sched_wake_reason() here could land on
         * a task that had not published PROC_BLOCKED yet and be dropped.
         * The counters are read under the same lock by both pipe hooks. */
        spin_lock_irq(&g_proc_lock);
        if (pipe_holds_wr(f->flags) && p->writers > 0)
            p->writers--;
        if (pipe_holds_rd(f->flags) && p->readers > 0)
            p->readers--;
        sched_wake_reason_locked(WAIT_PIPE);
        spin_unlock_irq(&g_proc_lock);

        if (--f->refs <= 0) {
            f->refs = 0;
            /* An anonymous pipe exists only as long as its descriptors do,
             * so the last close may force the counter down and hand the
             * buffer back to the pool.
             *
             * A named FIFO must not be treated that way.  Its directory
             * entry outlives every descriptor, and recycling the buffer here
             * is not a bookkeeping slip: readers == writers == 0 makes
             * vfs_fifo_alloc()/vfs_pipe() hand this exact pipe_t to an
             * unrelated pipe(2), so /run/initctl and a shell pipeline would
             * then share one head/tail/count.  Only tmpfs node_free() ->
             * vfs_fifo_free() frees a named FIFO. */
            if (!p->named) {
                if (pipe_holds_wr(f->flags))
                    p->writers = 0;
                if (pipe_holds_rd(f->flags))
                    p->readers = 0;
                if (p->readers == 0 && p->writers == 0)
                    p->used = 0;
            } else if (--p->fds <= 0 && p->zombie) {
                /* Last description on an unlinked FIFO: the buffer can go
                 * back to the pool now. */
                p->fds = 0;
                p->zombie = 0;
                p->used = 0;
                p->named = 0;
                p->readers = p->writers = 0;
                p->head = p->tail = p->count = 0;
            }
        }
        return;
    }

    /* An anonymous node (memfd/eventfd/epoll) lives only as long as its
     * descriptors do; the last close runs the owner's release hook, which
     * frees the backing store.  Nothing is woken here -- any sleeper was
     * waiting on the node's own event channel, not on this refcount. */
    if (f->node.kind == VFS_ANON) {
        if (--f->refs <= 0) {
            f->refs = 0;
            if (f->node.ops && f->node.ops->release)
                f->node.ops->release(&f->node);
            if (f->node.ops && f->node.ops->close)
                f->node.ops->close(&f->node);
        }
        return;
    }

    if (--f->refs <= 0) {
        f->refs = 0;
        /* Char/block devices with per-open state (DRM) undo open() here. */
        if (f->node.ops && f->node.ops->close)
            f->node.ops->close(&f->node);
    }
}

int32_t vfs_file_read(int h, void *buf, uint32_t len)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    if ((f->flags & 3) == O_WRONLY)
        return -E_BADF;
    if (!f->node.ops || (!f->node.ops->read && !f->node.ops->read_f))
        return -E_INVAL;

    /* Files, directories and disks have a position; a character device, a
     * pipe and a socket are streams, and advancing an offset on them would be
     * inventing a number nobody can use.  Streams that care about O_NONBLOCK
     * (pipes today) get the descriptor's flags through read_f. */
    int32_t n = f->node.ops->read_f
                    ? f->node.ops->read_f(&f->node, f->pos, buf, len, f->flags)
                    : f->node.ops->read(&f->node, f->pos, buf, len);
    if (n > 0 &&
        (f->node.kind == VFS_FILE || f->node.kind == VFS_DIR || f->node.kind == VFS_BLOCKDEV ||
         (f->node.kind == VFS_ANON && f->node.ops->truncate)))
        f->pos += (uint32_t)n;
    return n;
}

int32_t vfs_file_write(int h, const void *buf, uint32_t len)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    if ((f->flags & 3) == O_RDONLY)
        return -E_BADF;
    /* MS_RDONLY remount: refuse writes to path-backed files on a ro mount.
     * Pipes/sockets/anon nodes are streams and never path-mounted ro. */
    if (f->node.kind == VFS_FILE && f->path[0] && vfs_path_is_ro(f->path))
        return -E_ROFS;
    if (!f->node.ops || (!f->node.ops->write && !f->node.ops->write_f))
        return -E_INVAL;

    int32_t n = f->node.ops->write_f
                    ? f->node.ops->write_f(&f->node, f->pos, buf, len, f->flags)
                    : f->node.ops->write(&f->node, f->pos, buf, len);
    if (n > 0 &&
        (f->node.kind == VFS_FILE || f->node.kind == VFS_DIR ||
         (f->node.kind == VFS_ANON && f->node.ops->truncate))) {
        f->pos += (uint32_t)n;
        if (f->pos > f->node.size)
            f->node.size = f->pos;
        /* IN_MODIFY goes to watches on the file's path and its parent
         * directory, with the byte count riding the mask's low bits --
         * Linux does not overload the mask that way, but the name-only
         * event is what watchers actually match on. */
        inotify_event_fire(f->path, IN_MODIFY, 0);
        inotify_event_fire(dirname_of(f->path), IN_MODIFY, 0);
    } else if (n > 0 && f->node.kind == VFS_BLOCKDEV) {
        /* A disk advances but never grows: its size is the hardware's. */
        f->pos += (uint32_t)n;
    }
    return n;
}

/* pread/pwrite differ from read/write in exactly one way -- the position is
 * an argument instead of state -- so they share the permission and ops checks
 * and then decline to touch f->pos.  A pipe or socket is refused rather than
 * silently served from offset 0: a caller that passes an offset is asking for
 * random access, and answering a stream read instead would be a wrong answer
 * dressed up as a right one.  A character device is *not* refused: /dev/fb0
 * and /dev/mem are addressable, and pread is the natural way to reach into
 * them. */
static int32_t pio_check(vfs_file_t *f)
{
    if (!f)
        return -E_BADF;
    if (f->node.kind == VFS_PIPE || f->node.kind == VFS_SOCKET)
        return -E_SPIPE;
    return 0;
}

int32_t vfs_file_pread(int h, void *buf, uint32_t len, uint64_t off)
{
    vfs_file_t *f = get(h);
    int32_t     e = pio_check(f);
    if (e != 0)
        return e;
    if ((f->flags & 3) == O_WRONLY)
        return -E_BADF;
    if (!f->node.ops || !f->node.ops->read)
        return -E_INVAL;
    return f->node.ops->read(&f->node, off, buf, len);
}

int32_t vfs_file_pwrite(int h, const void *buf, uint32_t len, uint64_t off)
{
    vfs_file_t *f = get(h);
    int32_t     e = pio_check(f);
    if (e != 0)
        return e;
    if ((f->flags & 3) == O_RDONLY)
        return -E_BADF;
    if (f->node.kind == VFS_FILE && f->path[0] && vfs_path_is_ro(f->path))
        return -E_ROFS;
    if (!f->node.ops || !f->node.ops->write)
        return -E_INVAL;

    int32_t n = f->node.ops->write(&f->node, off, buf, len);
    /* The offset does not move, but the file can still have grown, and a
     * later fstat() has to see that. */
    if (n > 0 && f->node.kind == VFS_FILE && off + (uint32_t)n > f->node.size)
        f->node.size = off + (uint32_t)n;
    return n;
}

int64_t vfs_file_seek(int h, int64_t off, int whence)
{
    vfs_file_t *f = get(h);
    if (!f)
        return -E_BADF;
    if (f->node.kind == VFS_PIPE || f->node.kind == VFS_SOCKET)
        return -E_INVAL;
    /* eventfd/timerfd/pidfd 等流式匿名描述符不可 seek；memfd 有 truncate 回调，可 seek。 */
    if (f->node.kind == VFS_ANON && (!f->node.ops || !f->node.ops->truncate))
        return -E_INVAL;
    /* A char device may opt into seeking (e.g. /dev/cpu/N/cpuid uses the
     * offset to select a leaf).  Without the hook it stays unseekable.
     * SEEK_END has no meaning here; SEEK_CUR is resolved against f->pos so
     * the hook only ever sees an absolute target. */
    if (f->node.kind == VFS_CHARDEV) {
        if (!f->node.ops || !f->node.ops->seek || whence == 2)
            return -E_INVAL;
        int64_t base = (whence == 1) ? (int64_t)f->pos : 0;
        if (base + off < 0)
            return -E_INVAL;
        int64_t r = f->node.ops->seek(&f->node, base + off, 0);
        if (r >= 0)
            f->pos = (uint64_t)r;
        return r;
    }
    /* VFS_BLOCKDEV falls through on purpose: a disk is addressable, and
     * f->node.size holds its capacity, so SEEK_END is meaningful too. */

    int64_t base;
    switch (whence) {
    case 0:
        base = 0;
        break; /* SEEK_SET */
    case 1:
        base = (int64_t)f->pos;
        break; /* SEEK_CUR */
    case 2:
        base = (int64_t)f->node.size;
        break; /* SEEK_END */
    default:
        return -E_INVAL;
    }
    if (base + off < 0)
        return -E_INVAL;
    f->pos = (uint64_t)(base + off);
    return (int64_t)f->pos;
}

/* The node kind backing a handle -- used by poll(7)/ppoll(271) to decide
 * whether a descriptor is readable without having to open it. */
uint8_t vfs_file_kind(int h)
{
    vfs_file_t *f = get(h);
    return f ? f->node.kind : 0;
}

/* True when a read on a pipe handle would not block: either bytes are
 * buffered, or the write end has been closed (EOF). */
int vfs_pipe_readable(int h)
{
    vfs_file_t *f = get(h);
    if (!f || f->node.kind != VFS_PIPE)
        return 0;
    pipe_t *p = (pipe_t *)f->node.priv;
    if (p->count > 0)
        return 1;
    if (p->writers == 0)
        return 1; /* read end of a closed pipe => EOF */
    return 0;
}

/* True when a write on a pipe handle would not block: either there is room in
 * the buffer, or the read end is gone (EPIPE arrives immediately, it is not a
 * wait).  poll(2) needs this to report POLLOUT honestly; before it existed the
 * pipe branch reported POLLIN only and never asked to be woken, so a write
 * into a pipe somebody was polling produced no wakeup at all. */
int vfs_pipe_writable(int h)
{
    vfs_file_t *f = get(h);
    if (!f || f->node.kind != VFS_PIPE)
        return 0;
    pipe_t *p = (pipe_t *)f->node.priv;
    return p->count < VFS_PIPE_CAP || p->readers == 0;
}

int vfs_read_all(const char *path, void *buf, uint32_t cap, uint32_t *out_size)
{
    int h = vfs_file_open(path, O_RDONLY);
    if (h < 0)
        return 0;

    uint32_t total = 0;
    while (total < cap) {
        int32_t n = vfs_file_read(h, (uint8_t *)buf + total, cap - total);
        if (n <= 0)
            break;
        total += (uint32_t)n;
    }

    /* Filling the buffer exactly is ambiguous: the file may have ended there,
     * or there may be more. Probe one further byte to tell the two apart.
     * Silently returning a short read would hand the caller a truncated image
     * that then fails much later as a malformed ELF. */
    int truncated = 0;
    if (total == cap) {
        uint8_t probe;
        truncated = vfs_file_read(h, &probe, 1) > 0;
    }
    vfs_file_unref(h);

    if (truncated) {
        dbg_puts("VFS: ");
        dbg_puts(path);
        dbg_puts(" is larger than the ");
        dbg_puts_dec(cap);
        dbg_puts(" byte read buffer\n");
        return 0;
    }

    if (out_size)
        *out_size = total;
    return total > 0;
}

/* ---- open_tree(2) mount handles --------------------------------------- */
typedef struct {
    uint64_t mount_id;
} mountfd_t;

static void mountfd_release(vfs_node_t *n)
{
    mountfd_t *m = (mountfd_t *)n->priv;
    if (!m)
        return;
    int idx = mount_by_id(m->mount_id);
    if (idx >= 0 && g_mounts[idx].refs > 0)
        g_mounts[idx].refs--;
    kfree(m);
}

static const vfs_ops_t g_mountfd_ops = {
    .release = mountfd_release,
};

/* Find the mount id covering `abs` (longest prefix); "/" maps to the
 * synthetic root id.  Returns the id (always >= 1). */
uint64_t vfs_mount_id_for_path(const char *abs)
{
    uint64_t best_id = GNOS_ROOT_MOUNT_ID;
    int      bestlen = -1;
    for (int i = 0; i < g_mount_count; i++) {
        const char *m = g_mounts[i].mnt;
        int ml = (int)strlen(m);
        if ((strcmp(abs, m) == 0 ||
             (strncmp(abs, m, ml) == 0 && abs[ml] == '/')) && ml > bestlen) {
            bestlen = ml;
            best_id = g_mounts[i].id;
        }
    }
    return best_id;
}

int vfs_open_tree_handle(const char *abs, uint32_t flags)
{
    if (!abs || abs[0] != '/')
        return -E_INVAL;
    if (flags & ~(OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC))
        return -E_INVAL;

    vfs_node_t probe;
    int r = resolve(abs, &probe, 1);
    if (r < 0)
        return r;

    uint64_t id = vfs_mount_id_for_path(abs);
    if (flags & OPEN_TREE_CLONE) {
        /* Clone: allocate a new mount entry aliasing the same payload so the
         * handle is a distinct mount object.  Static/shared instances cannot
         * be deep-copied, so this aliases like Linux's OPEN_TREE_CLONE. */
        if (g_mount_count >= MAX_MOUNTS)
            return -E_NFILE;
        int src = (id == GNOS_ROOT_MOUNT_ID) ? -1 : mount_by_id(id);
        int dst = g_mount_count++;
        memset(&g_mounts[dst], 0, sizeof(g_mounts[dst]));
        if (src >= 0) {
            g_mounts[dst]         = g_mounts[src];
            g_mounts[dst].id      = g_next_mount_id++;
            g_mounts[dst].parent_id = id;
            g_mounts[dst].refs    = 1;
        } else {
            /* cloning the root: no payload, just a synthetic child mount */
            strncpy(g_mounts[dst].mnt, "/", GNUOS_PATH_MAX - 1);
            g_mounts[dst].type    = MT_BIND; /* harmless inert type */
            g_mounts[dst].id      = g_next_mount_id++;
            g_mounts[dst].parent_id = GNOS_ROOT_MOUNT_ID;
            g_mounts[dst].refs    = 1;
        }
        id = g_mounts[dst].id;
        dcache_flush();
    } else {
        int idx = (id == GNOS_ROOT_MOUNT_ID) ? -1 : mount_by_id(id);
        if (idx >= 0)
            g_mounts[idx].refs++;
    }

    mountfd_t *m = kmalloc(sizeof(*m));
    if (!m)
        return -E_NOMEM;
    m->mount_id = id;
    int h = vfs_anon_open(VFS_ANON, &g_mountfd_ops, m, O_RDONLY);
    if (h < 0) {
        kfree(m);
        return h;
    }
    /* fstat on the fd should look like a directory (the mount root). */
    g_files[h].node.kind = VFS_DIR;
    g_files[h].node.mode = 0755;
    strncpy(g_files[h].node.name, "/", VFS_NAME_MAX - 1);
    return h;
}

/* ---- move_mount(2) support -------------------------------------------- */
uint64_t vfs_mountfd_id(int h)
{
    if (h < 0)
        return 0;
    const vfs_node_t *n = vfs_file_node(h);
    if (!n || n->ops != &g_mountfd_ops || !n->priv)
        return 0;
    return ((mountfd_t *)n->priv)->mount_id;
}

int vfs_move_mount(uint64_t id, const char *to)
{
    if (id == GNOS_ROOT_MOUNT_ID || !to || to[0] != '/')
        return -E_INVAL;

    int idx = mount_by_id(id);
    if (idx < 0)
        return -E_NOENT; /* stale mount-fd (its mount was unmounted) */

    vfs_node_t probe;
    int r = resolve(to, &probe, 1);
    if (r < 0)
        return r; /* mount target must exist */

    for (int i = 0; i < g_mount_count; i++)
        if (i != idx && strcmp(g_mounts[i].mnt, to) == 0)
            return -E_EXIST; /* don't silently stack on an occupied mount point */

    /* Parent mount of the new location: the mount covering the target's
     * parent directory.  "/" itself has the synthetic root as parent. */
    static char parent[MAX_CPUS][GNUOS_PATH_MAX];
    char       *pp = parent[cpu_self()->id];
    size_t      len = strlen(to);
    while (len > 1 && to[len - 1] == '/')
        len--;
    const char *slash = NULL;
    for (size_t i = len; i > 0; i--)
        if (to[i - 1] == '/') {
            slash = to + i - 1;
            break;
        }
    if (!slash || slash == to)
        pp[0] = '/', pp[1] = 0;
    else {
        size_t pl = (size_t)(slash - to);
        if (pl >= GNUOS_PATH_MAX - 1)
            return -E_NAMETOOLONG;
        memcpy(pp, to, pl);
        pp[pl] = 0;
    }

    strncpy(g_mounts[idx].mnt, to, GNUOS_PATH_MAX - 1);
    g_mounts[idx].mnt[GNUOS_PATH_MAX - 1] = 0;
    g_mounts[idx].parent_id = vfs_mount_id_for_path(pp);
    dcache_flush(); /* paths below the old and new mount points were cached */
    return 0;
}

/* ---- live ext2 volumes (for sync(2)) -----------------------------------
 *
 * sync(2) has to find every mounted volume, and "every volume" cannot mean
 * "walk the current namespace's mount table": another mount namespace may hold
 * volumes this one has never heard of, and the root volume itself is not an
 * entry in any table.  So the volumes register themselves here at mount time
 * and leave on free.  A small fixed array, because MAX_MOUNTS caps a namespace
 * and the array is only a work list for sync -- running out means sync misses a
 * volume, which is worth a hard limit rather than a silent skip.
 */
#define MAX_LIVE_VOLUMES 16
static ext2_fs_t *g_live_vols[MAX_LIVE_VOLUMES];

static void vol_register(ext2_fs_t *fs)
{
    if (!fs)
        return;
    for (int i = 0; i < MAX_LIVE_VOLUMES; i++)
        if (g_live_vols[i] == fs)
            return;
    for (int i = 0; i < MAX_LIVE_VOLUMES; i++)
        if (!g_live_vols[i]) {
            g_live_vols[i] = fs;
            return;
        }
}

static void vol_unregister(ext2_fs_t *fs)
{
    for (int i = 0; i < MAX_LIVE_VOLUMES; i++)
        if (g_live_vols[i] == fs)
            g_live_vols[i] = NULL;
}

int vfs_sync_all(void)
{
    int rc = 0;
    for (int i = 0; i < MAX_LIVE_VOLUMES; i++)
        if (g_live_vols[i] && ext2_sync(g_live_vols[i]) < 0)
            rc = -E_IO;
    /* Whatever the filesystems did not claim (device nodes, image-mode mounts
     * hold no pagecache pages keyed by a volume) still goes out. */
    if (pagecache_flush_all() < 0)
        rc = -E_IO;
    return rc;
}

/* fsync(2): the volume behind this handle.  A tmpfs write needs no flush --
 * the file *is* the storage -- and a character/block node has no filesystem
 * buffering of its own, so both answer 0 like Linux does. */
int vfs_sync_file(int h)
{
    const vfs_node_t *n = vfs_file_node(h);
    if (!n)
        return -E_BADF;
    if (n->kind != VFS_FILE && n->kind != VFS_DIR && n->kind != VFS_SYMLINK)
        return 0;
    if (!n->vol)
        return 0; /* tmpfs / kernfs: nothing below this layer */
    return ext2_sync((ext2_fs_t *)n->vol) < 0 ? -E_IO : 0;
}

/* syncfs(2): the whole volume that `h` lives on. */
int vfs_sync_fs_of(int h)
{
    const vfs_node_t *n = vfs_file_node(h);
    if (!n)
        return -E_BADF;
    if (!n->vol) {
        /* Still legal: syncfs on a tmpfs fd has nothing to write. */
        pagecache_flush_all();
        return 0;
    }
    return ext2_sync((ext2_fs_t *)n->vol) < 0 ? -E_IO : 0;
}

/* ---- filesystem type registry ------------------------------------------
 *
 * mount(2) used to be a chain of strcmp in the syscall layer, and that chain is
 * the reason fsopen/fsconfig/fsmount could not be implemented: those calls need
 * a *type object* to open a context on, and a strcmp chain has no object to
 * hand out.  This table is the missing object.
 *
 * One deliberate consolidation: ext2/ext3/ext4 and vfat/fat/msdos/iso9660 are
 * two registry entries, because the block-device mount probes ext2, then FAT,
 * then ISO9660 -- the volume decides its own layout.  A caller asking for
 * "ext4" gets whatever the device actually holds, which is all this kernel can
 * honestly promise.
 */
typedef struct vfs_fstype {
    const char *names[MAX_FSTYPE_NAMES]; /* aliases, NULL-terminated */
    int (*mount)(const char *tgt, const char *dev, const char *data);
    int needs_path; /* 1 = global singleton tree, cannot be detached */
} vfs_fstype_t;

static int ft_tmpfs(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    return vfs_mount_tmpfs_data(tgt, data);
}

static int ft_devtmpfs(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    (void)data;
    return vfs_mount_devtmpfs(tgt);
}

static int ft_cgroupfs(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    (void)data;
    return vfs_mount_cgroupfs(tgt);
}

static int ft_procfs(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    (void)data;
    return kernfs_mount(tgt);
}

static int ft_sysfs(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    (void)data;
    return kernfs_mount(tgt);
}

static int ft_debugfs(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    (void)data;
    return kernfs_mount(tgt);
}

/* The block-device family.  `dev' may arrive as "/dev/x" or "x": the VFS dev
 * table names nodes without the prefix. */
static int ft_blockdev(const char *tgt, const char *dev, const char *data)
{
    (void)data;
    if (!dev || !dev[0])
        return -E_NODEV; /* a disk volume with no device to read */
    const char *d = dev;
    if (strncmp(d, "/dev/", 5) == 0)
        d += 5;
    return vfs_mount_bdev(tgt, d);
}

/* devpts is not a tree this kernel builds on demand -- the slaves already live
 * in the devtmpfs node table by the time anyone mounts it (see
 * vfs_mount_devpts). */
static int ft_devpts(const char *tgt, const char *dev, const char *data)
{
    (void)dev;
    (void)data;
    return vfs_mount_devpts(tgt);
}

static const vfs_fstype_t g_fs_types[] = {
    { {"tmpfs", NULL}, ft_tmpfs, 0 },
    { {"devtmpfs", NULL}, ft_devtmpfs, 1 },
    { {"cgroup2", "cgroup", NULL}, ft_cgroupfs, 1 },
    { {"proc", "procfs", NULL}, ft_procfs, 1 },
    { {"sysfs", NULL}, ft_sysfs, 1 },
    { {"debugfs", NULL}, ft_debugfs, 1 },
    { {"ext2", "ext3", "ext4", "vfat", "fat", "msdos", "iso9660", NULL}, ft_blockdev, 0 },
    /* LSM/pseudo filesystems systemd mounts at boot.  They are global
     * singleton trees switched on by mount(2), so they refuse detachment. */
    { {"securityfs", NULL}, ft_procfs, 1 },
    { {"smackfs", NULL}, ft_procfs, 1 },
    { {"pstore", NULL}, ft_procfs, 1 },
    { {"bpf", NULL}, ft_procfs, 1 },
    { {"devpts", NULL}, ft_devpts, 1 },
};

#define FS_TYPE_COUNT   ((int)(sizeof(g_fs_types) / sizeof(g_fs_types[0])))
#define FS_TYPE_BLOCKDEV (&g_fs_types[6])

const vfs_fstype_t *vfs_find_fstype(const char *name)
{
    if (!name || !name[0])
        return NULL;
    for (int i = 0; i < FS_TYPE_COUNT; i++)
        for (int k = 0; g_fs_types[i].names[k]; k++)
            if (strcmp(g_fs_types[i].names[k], name) == 0)
                return &g_fs_types[i];
    return NULL;
}

/* mount(2) through the registry: one dispatch, no strcmp chain. */
int vfs_mount_fs(const char *tgt, const char *fstype, const char *dev, const char *data)
{
    const vfs_fstype_t *t = vfs_find_fstype(fstype);
    if (!t)
        return -E_NODEV; /* Linux answers ENODEV for an unknown fs type */
    if (!tgt || tgt[0] != '/')
        return -E_INVAL;
    return t->mount(tgt, dev, data);
}

/* ---- fsopen(2) / fsconfig(2) / fsmount(2) / fspick(2) -------------------
 *
 * A filesystem context is the object all four share: fsopen names a type and
 * hands back a descriptor, fsconfig sets parameters on it,
 * fsconfig(CMD_CREATE) makes it real, and fsmount turns it into a *detached*
 * mount -- a live mount entry with no place in the tree.  move_mount(2),
 * which already existed for open_tree(2), is what attaches it.  That split is
 * the whole point: build, validate and commit are three separately failing
 * steps instead of one imperative call that cannot report which part failed.
 *
 * Types that are global singletons here -- proc, sysfs, debugfs, devtmpfs,
 * cgroup2; this kernel switches a built-in tree on rather than instantiating
 * one -- refuse to be detached instead of pretending otherwise.
 */
#define FSC_MAX 8

typedef struct {
    int                 used;
    const vfs_fstype_t *type;
    char                dev[64];
    char                data[128];
    int                 created;
} fsctx_t;

static fsctx_t g_fsctx[FSC_MAX];

static void fsctx_release(vfs_node_t *n)
{
    fsctx_t *c = (fsctx_t *)n->priv;
    if (c)
        c->used = 0;
}

static const vfs_ops_t g_fsctx_ops = {.release = fsctx_release};

static fsctx_t *fsctx_of(int h)
{
    if (h < 0 || h >= VFS_MAX_FILES)
        return NULL;
    const vfs_node_t *n = vfs_file_node(h);
    if (!n || n->ops != &g_fsctx_ops || !n->priv)
        return NULL;
    fsctx_t *c = (fsctx_t *)n->priv;
    return c->used ? c : NULL;
}

/* Wrap a mount id in a descriptor.  Same construction open_tree(2) uses. */
static int mountfd_open(uint64_t id)
{
    mountfd_t *m = kmalloc(sizeof(*m));
    if (!m)
        return -E_NOMEM;
    m->mount_id = id;
    int h = vfs_anon_open(VFS_ANON, &g_mountfd_ops, m, O_RDONLY);
    if (h < 0) {
        kfree(m);
        return h;
    }
    g_files[h].node.kind = VFS_DIR;
    g_files[h].node.mode = 0755;
    strncpy(g_files[h].node.name, "/", VFS_NAME_MAX - 1);
    return h;
}

int vfs_fsopen(const char *fstype)
{
    const vfs_fstype_t *t = vfs_find_fstype(fstype);
    if (!t)
        return -E_NODEV;

    int slot = -1;
    for (int i = 0; i < FSC_MAX; i++)
        if (!g_fsctx[i].used) {
            slot = i;
            break;
        }
    if (slot < 0)
        return -E_NFILE; /* Linux: ENFILE when the context table is full */

    fsctx_t *c = &g_fsctx[slot];
    memset(c, 0, sizeof(*c));
    c->used = 1;
    c->type = t;

    int h = vfs_anon_open(VFS_ANON, &g_fsctx_ops, c, O_RDONLY);
    if (h < 0) {
        c->used = 0;
        return h;
    }
    return h;
}

/* Append "k=v" to the parameter string.  Only tmpfs reads these, so an unknown
 * key is refused rather than stored and dropped: a caller that thinks it set
 * `nr_inodes` and silently got the default pool has been lied to. */
static int fsctx_set_string(fsctx_t *c, const char *key, const char *val)
{
    if (!key || !val)
        return -E_INVAL;
    if (strcmp(key, "size") != 0 && strcmp(key, "mode") != 0 &&
        strcmp(key, "uid") != 0 && strcmp(key, "gid") != 0)
        return -E_INVAL;

    size_t kl = strlen(key), vl = strlen(val), dl = strlen(c->data);
    if (kl + vl + dl + 2 + 1 > sizeof(c->data))
        return -E_INVAL;
    char *w = c->data + dl;
    if (dl)
        *w++ = ',';
    memcpy(w, key, kl);
    w += kl;
    *w++ = '=';
    memcpy(w, val, vl + 1);
    return 0;
}

int vfs_fsconfig(int h, unsigned cmd, const char *key, const void *val, int aux)
{
    (void)aux;
    fsctx_t *c = fsctx_of(h);
    if (!c)
        return -E_BADF;
    if (c->created)
        return -E_INVAL; /* parameters freeze once the instance exists */

    switch (cmd) {
    case FSCONFIG_SET_FLAG:
        return -E_INVAL; /* no type here has a boolean parameter yet */
    case FSCONFIG_SET_STRING:
        return fsctx_set_string(c, key, (const char *)val);
    case FSCONFIG_SET_PATH:
    case FSCONFIG_SET_PATH_EMPTY:
        if (!key || strcmp(key, "source") != 0 || !val)
            return -E_INVAL;
        strncpy(c->dev, (const char *)val, sizeof(c->dev) - 1);
        c->dev[sizeof(c->dev) - 1] = 0;
        return 0;
    case FSCONFIG_SET_BINARY:
    case FSCONFIG_SET_FD:
        return -E_OPNOTSUPP; /* nothing here takes a blob or an fd */
    case FSCONFIG_CMD_CREATE:
        if (c->type->needs_path)
            return -E_OPNOTSUPP; /* singleton tree: nothing to instantiate */
        if (c->type == FS_TYPE_BLOCKDEV && !c->dev[0])
            return -E_NODEV; /* a disk volume needs a device */
        c->created = 1;
        return 0;
    case FSCONFIG_CMD_RECONFIGURE:
        return -E_OPNOTSUPP; /* remount-by-context is not implemented */
    default:
        return -E_INVAL;
    }
}

int vfs_fsmount(int h, unsigned mflags, unsigned ms_flags)
{
    fsctx_t *c = fsctx_of(h);
    if (!c)
        return -E_BADF;
    if (!c->created)
        return -E_INVAL; /* fsmount before fsconfig(CMD_CREATE) */

    /* MOUNT_ATTR_RDONLY and friends need per-mount flag enforcement the VFS
     * does not have.  Accepting them and ignoring them would be exactly the
     * kind of promise this kernel should not make. */
    if (ms_flags)
        return -E_OPNOTSUPP;
    if (mflags & ~1u) /* FSMOUNT_CLOEXEC is the only one that means anything */
        return -E_INVAL;

    /* Empty target == detached: the mark every router in this file skips. */
    int r = c->type->mount("", c->dev[0] ? c->dev : NULL, c->data[0] ? c->data : NULL);
    if (r < 0)
        return r;

    int fd = mountfd_open(g_mounts[g_mount_count - 1].id);
    if (fd < 0)
        return fd;
    if (mflags & 1u)
        g_files[fd].flags |= O_CLOEXEC;
    return fd;
}

int vfs_fspick(const char *path, unsigned flags)
{
    (void)path;
    if (flags & ~(FSPICK_CLOEXEC | FSPICK_SYMLINK_NOFOLLOW | FSPICK_NO_AUTOMOUNT |
                  FSPICK_EMPTY_PATH))
        return -E_INVAL;
    /* Picking means "I want to reconfigure this existing mount".  There is no
     * reconfigure path, so handing back a handle that can do nothing would be
     * worse than saying so. */
    return -E_OPNOTSUPP;
}

/* ---- a scratch block device for the durability test ---------------------
 *
 * The boot root here is an image mount (the initrd held in RAM), and an image
 * mount has no page cache in front of it: its "device" is the buffer itself,
 * so nothing can be deferred.  To actually observe write-back -- the thing
 * fsync has to defeat -- the test needs a device that is not RAM.  These three
 * globals are that device: a byte array with the two callbacks pagecache
 * expects.
 */
static uint8_t g_pct_dev[16384];
static int     g_pct_key; /* unique context; the value is irrelevant */

static int32_t pct_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    (void)ctx;
    if (off + len > sizeof(g_pct_dev))
        return -E_IO;
    memcpy(buf, g_pct_dev + off, len);
    return (int32_t)len;
}

static int32_t pct_write(void *ctx, uint64_t off, const void *buf, uint32_t len)
{
    (void)ctx;
    if (off + len > sizeof(g_pct_dev))
        return -E_IO;
    memcpy(g_pct_dev + off, buf, len);
    return (int32_t)len;
}

/* ---- self-test: the mount API end to end -------------------------------- */
/* How many mounts exist but are attached nowhere.  Used by the self-test to
 * prove fsmount really detaches and move_mount really attaches. */
int vfs_detached_mount_count(void)
{
    int n = 0;
    for (int i = 0; i < g_mount_count; i++)
        if (mount_is_detached(i))
            n++;
    return n;
}

int vfs_mount_api_selftest(void)
{
    int ok = 1;

#define CHK(cond, why)                                                         \
    do {                                                                       \
        if (!(cond)) {                                                         \
            ok = 0;                                                            \
            dbg_puts("VFS: mount-API step failed: " why "\r\n");                \
        }                                                                      \
    } while (0)

    /* 1. an unknown type is refused at fsopen, not half-way through */
    CHK(vfs_fsopen("nosuchfs") == -E_NODEV, "unknown type accepted");

    int fh = vfs_fsopen("tmpfs");
    CHK(fh >= 0, "fsopen(tmpfs)");
    CHK(vfs_fsconfig(fh, FSCONFIG_SET_STRING, "size", "1M", 0) == 0, "set size=");
    CHK(vfs_fsconfig(fh, FSCONFIG_SET_STRING, "bogus", "1", 0) == -E_INVAL,
        "unknown parameter not rejected");
    CHK(vfs_fsconfig(fh, FSCONFIG_CMD_RECONFIGURE, NULL, NULL, 0) == -E_OPNOTSUPP,
        "reconfigure accepted");
    CHK(vfs_fsmount(fh, 0, 0) == -E_INVAL, "fsmount before CMD_CREATE");
    CHK(vfs_fsconfig(fh, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == 0, "CMD_CREATE");
    CHK(vfs_fsconfig(fh, FSCONFIG_SET_STRING, "size", "2M", 0) == -E_INVAL,
        "parameter accepted after CMD_CREATE");

    int detached_before = vfs_detached_mount_count();
    int mf = vfs_fsmount(fh, 0, 0);
    CHK(mf >= 0, "fsmount");
    uint64_t id = vfs_mountfd_id(mf);
    CHK(id != 0, "mount fd carries no mount id");

    /* 2. fsmount leaves it attached nowhere -- that is the whole point */
    CHK(vfs_detached_mount_count() == detached_before + 1,
        "fsmount did not produce a detached mount");

    /* 3. attaching is move_mount's job */
    CHK(vfs_move_mount(id, "/tmp") == 0, "move_mount onto /tmp");
    CHK(vfs_detached_mount_count() == detached_before, "move_mount left it detached");
    int f = vfs_file_open("/tmp/probe", O_CREAT | O_WRONLY);
    CHK(f >= 0, "create file in the new mount");
    if (f >= 0)
        vfs_file_unref(f);

    kstatfs_t st;
    CHK(vfs_statfs("/tmp", &st) == 0, "statfs on the new mount");
    CHK(st.f_type == TMPFS_MAGIC, "statfs type is not tmpfs");
    /* size=1M, tmpfs reports 1 KiB units: 1024 blocks.  If the parameter had
     * been dropped, the shared default pool would report its own size. */
    CHK(st.f_blocks == 1024, "size= did not reach the instance");
    CHK(vfs_umount("/tmp") == 0, "umount");
    vfs_file_unref(mf);

    /* 4. a second context still works -- the first one's slot came back */
    int fh2 = vfs_fsopen("tmpfs");
    CHK(fh2 >= 0, "fsopen after release");
    if (fh2 >= 0)
        vfs_file_unref(fh2);

    /* 5. a mount namespace is a private mount table, not a shell */
    void *mine  = vfs_mntns_current();
    void *other = vfs_mntns_clone(NULL);
    CHK(other && other != mine, "namespace clone");
    if (other) {
        vfs_mntns_switch(other);
        CHK(vfs_mount_tmpfs_data("/tmp", NULL) == 0, "mount inside the new namespace");
        /* ... the parent must not inherit it ... */
        vfs_mntns_switch(mine);
        kstatfs_t st2;
        CHK(vfs_statfs("/tmp", &st2) == 0 && st2.f_type == EXT2_SUPER_MAGIC,
            "new namespace's mount leaked into the parent");
        /* ... and inside its own namespace it is there. */
        vfs_mntns_switch(other);
        CHK(vfs_statfs("/tmp", &st2) == 0 && st2.f_type == TMPFS_MAGIC,
            "mount missing from its own namespace");
        vfs_mntns_switch(NULL);
        vfs_mntns_put(other);
    }

    /* 6. durability.
     *
     * (a) The contract on the live root volume.  It is an image mount, whose
     *     buffer *is* the medium, so "on the device" is checkable directly by
     *     searching the image for what was written.
     *
     * (b) Write-back itself.  Below every ext2 volume sits the page cache, and
     *     a write there must NOT reach the device until something flushes --
     *     that is exactly what fsync exists to force, and what the old fsync
     *     body never did.  The scratch device makes the difference visible.
     */
    {
        int f = vfs_file_open("/fsynctest", O_CREAT | O_WRONLY);
        CHK(f >= 0, "create /fsynctest");
        if (f >= 0) {
            char buf[64];
            memset(buf, 'Z', sizeof(buf));
            CHK(vfs_file_write(f, buf, sizeof(buf)) == (int32_t)sizeof(buf), "write");
            CHK(vfs_sync_file(f) == 0, "fsync returned failure");
            /* the bytes are in the volume's storage, not just in a node */
            uint32_t hits = 0;
            const uint8_t *img = g_root_fs->img;
            if (img) {
                for (uint32_t i = 0; i + sizeof(buf) <= g_root_fs->img_size; i += 1)
                    if (memcmp(img + i, buf, sizeof(buf)) == 0) {
                        hits++;
                        break;
                    }
            }
            CHK(hits == 1, "written bytes are not in the volume image");
            vfs_file_unref(f);
        }
        int g = vfs_file_open("/fsynctest", O_RDONLY);
        CHK(g >= 0 && vfs_sync_fs_of(g) == 0, "syncfs");
        if (g >= 0)
            vfs_file_unref(g);
        CHK(vfs_sync_all() == 0, "sync(2) path");
        CHK(vfs_sync_file(-1) == -E_BADF, "fsync on a bad fd");
        vfs_unlink("/fsynctest");

        /* (b) the deferred-write half */
        uint32_t dirty0 = 0, wb0 = 0, dirty1 = 0, wb1 = 0;
        pagecache_wb_stats(&dirty0, &wb0);
        memset(g_pct_dev, 0, sizeof(g_pct_dev));
        const char *mark = "GNOS-DEFERRED-WRITE";
        CHK(pagecache_write(&g_pct_key, pct_read, pct_write, 4096, mark, 19) == 19,
            "pagecache write");

        int  found_early = 0;
        for (unsigned i = 0; i + 19 <= sizeof(g_pct_dev); i++)
            if (memcmp(g_pct_dev + i, mark, 19) == 0)
                found_early = 1;
        CHK(!found_early, "write reached the device before any flush");

        pagecache_wb_stats(&dirty1, &wb1);
        CHK(dirty1 > dirty0, "no dirty page recorded");
        CHK(pagecache_flush_ctx(&g_pct_key) == 0, "pagecache flush");
        pagecache_wb_stats(&dirty1, &wb1);
        CHK(wb1 > wb0, "flush wrote nothing back");
        int found_late = 0;
        for (unsigned i = 0; i + 19 <= sizeof(g_pct_dev); i++)
            if (memcmp(g_pct_dev + i, mark, 19) == 0)
                found_late = 1;
        CHK(found_late, "flush did not reach the device");
    }

    /* 7. the registry resolves every alias mount(2) depends on */
    CHK(vfs_find_fstype("tmpfs") && vfs_find_fstype("ext4") &&
            vfs_find_fstype("ext2") && vfs_find_fstype("vfat") &&
            vfs_find_fstype("msdos") && vfs_find_fstype("iso9660") &&
            vfs_find_fstype("proc") && vfs_find_fstype("cgroup2") &&
            vfs_find_fstype("devpts"),
        "alias missing from registry");
    CHK(!vfs_find_fstype("reiserfs"), "unknown type found in registry");

    /* 8. mount(2)'s new path: unknown type -> ENODEV, no strcmp fallthrough */
    CHK(vfs_mount_fs("/tmp", "nosuchfs", NULL, NULL) == -E_NODEV,
        "mount(2) unknown type");

    /* 9. singleton types refuse detachment instead of faking it */
    int ph = vfs_fsopen("proc");
    CHK(ph >= 0, "fsopen(proc)");
    CHK(vfs_fsconfig(ph, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == -E_OPNOTSUPP,
        "proc claimed to be detachable");
    if (ph >= 0)
        vfs_file_unref(ph);

    /* 10. devpts: mounting it declares "this path is the pts directory"; it
     * does not build a tree.  The nodes devtmpfs publishes through the chrdev
     * registry must still resolve afterwards -- pointing this type at procfs
     * used to hide them behind an empty tree -- and mounting twice is
     * harmless, the way /dev is for devtmpfs. */
    CHK(vfs_mount_devpts("/dev/pts") == 0, "mount devpts");
    CHK(vfs_mount_devpts("/dev/pts") == 0, "mount devpts twice");
    {
        vfs_node_t pts;
        CHK(resolve("/dev/pts", &pts, 1) == 0 && pts.kind == VFS_DIR,
            "devpts mount hid the pts directory");
        /* pts/ptmx is the registry's own clone point, published with the
         * slaves; the mount entry must not hide it either. */
        CHK(resolve("/dev/pts/ptmx", &pts, 1) == 0, "pts/ptmx vanished");
        CHK(vfs_umount("/dev/pts") == 0, "umount devpts");
        CHK(resolve("/dev/pts", &pts, 1) == 0,
            "umount took the devtmpfs subtree with it");
    }

#undef CHK
    return ok;
}
