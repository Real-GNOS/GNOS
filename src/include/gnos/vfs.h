/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vfs.h — virtual file system. (GPLv2)
 *
 * A deliberately small VFS: one ext2 volume mounted on "/", a flat set of
 * character devices under "/dev", and anonymous pipes that exist only in the
 * open-file table.  That is exactly what the POSIX syscall layer needs in
 * order to give user space a uniform open/read/write/close view of the
 * initrd, the tty and a pipeline alike, without the syscalls having to know
 * which of the three a descriptor happens to name.
 */
#ifndef GNUCOS_VFS_H
#define GNUCOS_VFS_H

#include <stdint.h>

#include <gnos/ext2.h>
#include <gnos/sysnum.h> /* O_* flags and the user-visible record types */

/* The open-file table is shared by every process, so it has to cover the
 * worst case across all of them at once, not per process.  A graphical boot
 * (OpenRC + dbus + seatd + polkit + udev + a compositor and its clients)
 * holds a few hundred descriptors system-wide at the dependency-wait peaks;
 * the old ceiling of 64 filled up there and slot_alloc() handed back
 * -EMFILE, which build_image() then mislabelled as -ENOENT -- surfacing as
 * a bogus "No such file or directory" on a deep exec path (e.g. OpenRC's
 * /usr/libexec/rc/sh/openrc-run.sh) that exists and resolves fine. */
#define VFS_MAX_FILES 1024
/* Six virtual terminals, /dev/tty, /dev/console, five memory devices and the
 * framebuffer already come to fourteen, and the old ceiling of sixteen left
 * no room for anything else to register at boot.  The /dev registry now grows
 * on the heap instead of living in a fixed array, so there is no compile-time
 * device ceiling here: pty slaves and udev-created nodes are unbounded. */
#define VFS_MAX_PIPES 16
/* Named FIFOs hold a buffer from mkfifo() until unlink(), so they must not
 * compete with the anonymous pipe pool: see g_fifos in fs/core/vfs.c. */
#define VFS_MAX_FIFOS 16
#define VFS_NAME_MAX  32

/* Pipe capacity.  POSIX only promises 512 bytes of atomicity; a page is
 * plenty to keep a producer running while its consumer is descheduled. */
#define VFS_PIPE_CAP 4096

/* node kinds -- the same numbers stat() reports as GK_* */
#define VFS_FILE    1
#define VFS_DIR     2
#define VFS_CHARDEV 3
#define VFS_PIPE    4
#define VFS_SOCKET  5
#define VFS_SYMLINK 6
/* An anonymous node that exists only as an open file -- memfd/eventfd/epoll
 * instances live in no directory, so this kind is what tells stat() to keep
 * them out of /dev and what lets the open-file table release their backing
 * store through ops->release when the last descriptor closes. */
#define VFS_ANON 8
/* A disk, as opposed to a terminal or a framebuffer.  The distinction earns
 * its keep in exactly one place: a block device has a *position*.  Character
 * devices are streams, so lseek(2) on one is meaningless and the VFS refuses
 * it -- but a partitioner reading a partition table, or an installer writing
 * a filesystem, does nothing but seek. */
#define VFS_BLOCKDEV 7
/* An AF_NETLINK socket.  It is its own kind rather than another sign band on
 * VFS_SOCKET because that encoding is already spoken for: AF_INET sockets
 * are non-negative and AF_UNIX sockets are negative (priv = -2 - u), so a
 * third family would have needed a third magic offset.  Kind 9 is free --
 * 7 is the block device above, 8 is the anonymous node. */
#define VFS_NETLINK 9

/* POSIX file-mode bits (st_mode / i_mode), Linux encoding.  These live in
 * the low 12 bits that ext2 keeps in i_mode; exec() consults S_ISUID/S_ISGID
 * to decide whether to raise the effective ids of the new image. */
#define S_ISUID 04000 /* set user id on execution */
#define S_ISGID 02000 /* set group id on execution */
#define S_ISVTX 01000 /* sticky bit */

/* errno values the syscall layer hands back to user space */
#define E_PERM  1
#define E_NOENT 2
#define E_SRCH  3
#define E_INTR  4
#define E_IO    5
#define E_2BIG  7
/* ENOEXEC is what execve() must return for a file that is not an ELF, and
 * it is load-bearing rather than cosmetic: it is the signal a shell uses to
 * decide the file is a script and retry it through itself. */
#define E_NOEXEC      8
#define E_BADF        9
#define E_CHILD       10
#define E_AGAIN       11
#define E_NOMEM       12
#define E_ACCES       13
#define E_FAULT       14
#define E_BUSY        16
#define E_EXIST       17
#define E_XDEV        18
#define E_NOTDIR      20
#define E_ISDIR       21
#define E_INVAL       22
#define E_NFILE       23
#define E_MFILE       24
#define E_NOTTY       25
#define E_NODEV       19
#define E_NOSPC       28
#define E_SPIPE       29
#define E_STALE       116 /* open_by_handle_at: inode went away */
#define E_ROFS        30
#define E_PIPE        32
#define E_RANGE       34
#define E_NAMETOOLONG 36
#define E_NOSYS       38
#define E_NOTEMPTY    39
#define E_LOOP        40
/* Key retention (add_key/request_key/keyctl).  A missing key must be
 * -ENOKEY and not -ENOENT: callers branch on the difference, and a revoked
 * key is a third state again -- Linux's own numbers, not invented ones. */
#define E_NOKEY       126
#define E_KEYEXPIRED  127
#define E_KEYREVOKED  128
/* System V IPC errnos (Linux numbers): msgrcv returns ENOMSG when no
 * matching message is waiting, and every blocked IPC call wakes up with
 * EIDRM when its object is removed under it. */
#define E_OVERFLOW 75
#define E_MSG      42 /* ENOMSG */
#define E_IDRM     43 /* EIDRM */

/* Sockets bring their own half of the errno table with them.  These are the
 * Linux numbers, not invented ones: musl maps a negative return straight into
 * errno, so getting ECONNREFUSED wrong here makes connect() report something
 * unrelated -- and BusyBox branches on the difference. */
#define E_NOTSOCK        88
#define E_DESTADDRREQ    89
#define E_MSGSIZE        90
#define E_PROTOTYPE      91
#define E_NOPROTOOPT     92
#define E_PROTONOSUPPORT 93
#define E_SOCKTNOSUPPORT 94
#define E_OPNOTSUPP      95
#define E_AFNOSUPPORT    97
#define E_ADDRINUSE      98
#define E_ADDRNOTAVAIL   99
#define E_NETUNREACH     101
#define E_CONNABORTED    103
#define E_CONNRESET      104
#define E_NOBUFS         105
#define E_ISCONN         106
#define E_NOTCONN        107
#define E_TIMEDOUT       110
#define E_CONNREFUSED    111
#define E_HOSTUNREACH    113
#define E_ALREADY        114
#define E_INPROGRESS     115
#define E_CANCELED       125

/* Internal-only (not a real Linux errno): returned by seccomp_check when
 * the filter decides the process should be killed.  Never seen by user
 * space; syscall_handler intercepts it and calls proc_exit(). */
#define E_KILLED 256

struct vfs_node;

typedef struct {
    int32_t (*read)(struct vfs_node *n, uint64_t off, void *buf, uint32_t len);
    int32_t (*write)(struct vfs_node *n, uint64_t off, const void *buf, uint32_t len);
    /* Variants that also receive the open-file description's flags.  A stream
     * needs them: whether a read parks or answers -EAGAIN is decided by
     * O_NONBLOCK, which lives on the descriptor, not on the node -- and the
     * plain hooks above are handed nothing but the node.  GLib's GWakeup
     * (the GMainContext wakeup pipe) is a non-blocking pipe drained in a
     * `while (res == -1 && errno == EINTR)` loop, so a kernel that ignores
     * O_NONBLOCK there wedges every synchronous GDBus call.  The VFS core
     * prefers these when they are set and falls back to read()/write(). */
    int32_t (*read_f)(struct vfs_node *n, uint64_t off, void *buf, uint32_t len, int flags);
    int32_t (*write_f)(struct vfs_node *n, uint64_t off, const void *buf, uint32_t len,
                       int flags);
    /* Optional device control.  cmd/arg mirror ioctl(2); return 0 on success
     * or a negative errno.  NULL means "no ioctls" (caller gets ENOTTY). */
    int32_t (*ioctl)(struct vfs_node *n, uint64_t cmd, uint64_t arg);
    /* Optional device mapping.  `offset` is the mmap offset the caller
     * passed (the DRM convention encodes the buffer handle in it).  Fills
     * in the physical range a MAP_SHARED / device mmap should cover;
     * return 0 on success, negative on failure.  NULL means the device is
     * not mappable. */
    int (*mmap)(struct vfs_node *n, uint64_t offset, uint64_t *phys, uint64_t *size);
    /* Optional readiness probe for poll(2)/select(2)/epoll_wait(2).
     * `events` is the POLLIN/POLLOUT mask the caller asked for; set the
     * matching bits of *revents.  Return 0, or a negative errno.  NULL
     * means the node has no readiness of its own (the poll core's per-kind
     * fallback decides, e.g. ttys and pipes). */
    int (*poll)(struct vfs_node *n, int16_t events, int16_t *revents);
    /* Optional resize for ftruncate(2) on a device/anonymous node (the
     * memfd backing store).  Return 0 or a negative errno. */
    int (*truncate)(struct vfs_node *n, uint64_t len);
    /* Optional cleanup when the last open-file reference to the node goes
     * away.  For anonymous nodes (memfd/eventfd/epoll instances) this is
     * what frees the backing store; called exactly once. */
    void (*release)(struct vfs_node *n);
    /* Optional per-open-file hooks.  `open` runs once when an open-file
     * description is created (after the node has been copied into the file
     * table) and may replace n->priv with per-open state; `close` runs when
     * the last descriptor on that description goes away and frees it.
     * DRM uses this to give every /dev/dri fd its own struct drm_file. */
    int (*open)(struct vfs_node *n);
    void (*close)(struct vfs_node *n);
    /* Optional seek for character devices whose offset is meaningful (the
     * CPUID device uses it to select the leaf/subleaf).  Called on SEEK_SET/
     * SEEK_CUR; SEEK_END is rejected before this hook runs.  Returns the new
     * position or a negative errno. */
    int64_t (*seek)(struct vfs_node *n, int64_t off, int whence);
} vfs_ops_t;

/* Opaque persistent dentries: tmpfs nodes (fs/tmpfs.c) and ext2/ext4 inode
 * objects (fs/ext2/ext2.c).  vfs_node_t carries borrowed aliases to whichever
 * persistent tree backs the node; device/anon nodes leave them NULL. */
struct tmpfs_node;

typedef struct vfs_node {
    char             name[VFS_NAME_MAX];
    int              kind;
    uint64_t         size;
    const vfs_ops_t *ops;
    void            *priv;
    /* Tree links into the persistent dentry pool (tmpfs_node* for tmpfs,
     * ext2_node_t* for ext2/ext4).  Borrowed, not owning: lifetime is managed
     * by the backing filesystem; these are copied by value with the rest of
     * vfs_node_t, so the pointed-to objects must outlive every copy. */
    void            *parent;
    void            *children;
    void            *sibling;
    void            *kfn;   /* kernfs_node_t* for pseudo filesystems; NULL otherwise */
    uint32_t         rdev; /* Linux new_encode_dev() value; 0 = none */
    uint16_t         mode; /* permission bits incl. owner/group/other; 0 = none recorded */
    /* uid_t/gid_t are 32-bit on x86-64 Linux; keep the full range here so
     * chown(2) values above 65535 and stat(2)'s st_uid/st_gid agree.  The
     * ext2 on-disk inode stores 16 bits plus a high half -- GNOS reads the
     * low half and zero-extends (see ext2.c). */
    uint32_t         uid;  /* owning user  */
    uint32_t         gid;  /* owning group */
    ext2_dirent_t    e2;   /* valid when the node lives on the ext2 mount */
    /* The volume this node lives on (ext2_fs_t*).  One ext2 instance per
     * mount point means the ops can no longer hardcode "the" filesystem:
     * every read/write has to go back to the volume the inode came from.
     * NULL for tmpfs/kernfs/devtmpfs nodes, which carry their own state. */
    void            *vol;
} vfs_node_t;

/* The absolute path a descriptor was opened with.  Lets fchdir() and a
 * relative openat() rebuild a path from a directory fd without re-walking
 * from the root every time. */
#define VFS_PATH_MAX GNUOS_PATH_MAX

/* Mount the ext2 image at `img` on "/".  Returns 1 on success. */
int vfs_init(uint8_t *img, uint32_t img_size);

/* Load an entire registered block device (e.g. "sda1", "nvme0n1p1") into a
 * RAM buffer, for use as the root filesystem.  Returns bytes copied, or 0 on
 * error / when the device is larger than `cap`.  Backs the `root=` option. */
uint32_t vfs_load_blockdev(const char *name, uint8_t *dst, uint32_t cap);

/* Mount the root filesystem directly from a block device node (e.g. "sda1"),
 * so writes persist to disk.  Returns 1 on success.  Backs the `root=` option
 * and the legacy disk0/partition1 fallback. */
int vfs_init_bdev(const char *name);

/* Publish a character device as "/dev/<name>". */
int vfs_register_dev(const char *name, const vfs_ops_t *ops, void *priv);

/* Publish a character device with a Linux device number.  `maj`/`min` are
 * what stat(2) reports as st_rdev -- libdrm (drmGetDeviceNameFromFd2) and
 * friends decide whether an fd is a DRM node from exactly this pair, so
 * card0 must read back as (226, 0), event0 as (13, 64) and so on. */
int vfs_register_devnum(const char *name, const vfs_ops_t *ops, void *priv, uint32_t maj,
                        uint32_t min);
/* Record a /dev node's ownership and mode (from the chrdev registry). */
int vfs_dev_set_perm(const char *name, uint16_t mode, uint32_t uid, uint32_t gid);

/* mknod(133): publish a /dev node for `dev` (Linux new_encode_dev encoding).
 * A node is only useful if a driver owns that device number, so the ops/priv
 * are borrowed from the already-registered node with the same rdev; with no
 * such driver this returns -ENODEV instead of an unopenable node.  `mode` must
 * carry S_IFCHR/S_IFBLK in its high bits.  Returns 0 or a negative errno. */
int vfs_mknod(const char *path, uint32_t mode, uint64_t dev);

/* Named FIFO support.  A tmpfs node of kind VFS_PIPE borrows one buffer from
 * the kernel pipe pool; these expose that pool and its read/write ops to
 * tmpfs.c so mkfifo(3) can create a real, openable FIFO. */
void              *vfs_fifo_alloc(void);
void               vfs_fifo_free(void *pipe);
const vfs_ops_t   *vfs_fifo_ops(void);

/* Create an anonymous open file -- no directory entry, no path.  This is
 * what memfd_create, eventfd and epoll_create1 hand back: a slot in the
 * open-file table carrying a synthetic node of `kind` whose ops/priv the
 * caller owns (release, if any, frees it on the last close).  Returns a
 * handle, or a negative errno. */
int vfs_anon_open(int kind, const vfs_ops_t *ops, void *priv, int flags);

/* Set the size an anonymous node reports through fstat(2)/lseek(SEEK_END).
 * Its owner knows the object's real length; the open handle has no other
 * way to tell the VFS. */
int vfs_anon_set_size(int h, uint64_t size);

/* Publish a block device as "/dev/<name>".  `size` is the capacity in bytes;
 * it is what lseek(SEEK_END) and stat() report, so a partition registers its
 * own length here rather than the whole disk's. */
int vfs_register_blkdev(const char *name, const vfs_ops_t *ops, void *priv, uint64_t size);

/* Block-device variant with a Linux device number (new_encode_dev encoding),
 * so stat() and mknod report the same major/minor a Linux program expects. */
int vfs_register_blkdevnum(const char *name, const vfs_ops_t *ops, void *priv, uint64_t size,
                           uint32_t maj, uint32_t min);

/* Forget every /dev entry a driver published, by exact name.  Re-reading a
 * partition table means the old /dev/sdaN have to go: a stale window onto a
 * partition that no longer exists is worse than no node at all. */
int vfs_unregister_dev(const char *name);

/* ---- names ------------------------------------------------------------ */
int vfs_stat(const char *path, uint64_t *size, int *kind);
int vfs_truncate(const char *path, uint64_t len);
int vfs_unlink(const char *path);
/* AF_UNIX bind()/close() hooks: materialise / remove a VFS_SOCKET node in
 * tmpfs so chmod(2), stat(2) and unlink(2) work on bound socket pathnames.
 * vfs_socket_bind() returns 1 when a node was created, 0 when the path has
 * no tmpfs home (in-kernel bind still valid), or a negative errno for a
 * name collision.  Only a positive return needs vfs_socket_unbind(). */
int  vfs_socket_bind(const char *path, uint32_t mode);
void vfs_socket_unbind(const char *path);
int  vfs_rmdir(const char *path);
int  vfs_mkdir(const char *path);
int  vfs_link(const char *oldpath, const char *newpath);
int  vfs_symlink(const char *target, const char *path);
int  vfs_dev_symlink(const char *path, const char *target);
int  vfs_dev_symlink_remove(const char *path);
int  vfs_readlink(const char *path, char *buf, uint32_t cap);
int  vfs_rename(const char *src, const char *dst);

/* Linux-style stat (144-byte struct) used by musl/BusyBox. */
int vfs_stat_linux(const char *path, lstat_t *st, int follow);
int vfs_fstat(int h, lstat_t *st);

/* statfs(137)/fstatfs(138): fill the kstatfs_t (sysnum.h) for the filesystem
 * backing `path` (or the root fs when path is NULL). */
int vfs_statfs(const char *path, void *out);

/* Is `path` the root of a currently active mount?  Covers the boot root,
 * kernfs pseudo-filesystem roots, and attached mount-table entries. */
int vfs_is_mount_root(const char *path);

/* Tree navigation.  For tmpfs- and ext2/ext4-backed nodes these use the
 * persistent parent/children links; device/anon nodes have no tree and
 * return -E_NOENT.  vfs_node_parent fills the parent node; vfs_node_child
 * finds a child by name. */
int vfs_node_parent(const vfs_node_t *node, vfs_node_t *out);
int vfs_node_child(const vfs_node_t *node, const char *name, vfs_node_t *out);
/* True when the node's ops identify a root-image or disk ext2/ext4 volume. */
int vfs_node_is_ext2(const vfs_node_t *node);
/* ext2 tree helpers (implemented in vfs.c, using the ext2 inode object pool). */
int ext2_tree_attach(ext2_fs_t *fs, const ext2_dirent_t *ent, uint32_t parent_ino,
                     vfs_node_t *out);
int ext2_tree_parent(const vfs_node_t *node, vfs_node_t *out);
int ext2_tree_child(const vfs_node_t *node, const char *name, vfs_node_t *out);
/* Boot-time self-test of the persistent tree links (no-op if unavailable). */
void vfs_tree_selftest(void);

/* open_tree(2): return a VFS handle (to be bound with anon_bind) referring to
 * the mount/subtree at `abs`.  flags: OPEN_TREE_CLONE / OPEN_TREE_CLOEXEC.
 * The returned handle's .release drops the mount ref. */
int vfs_open_tree_handle(const char *abs, uint32_t flags);

/* move_mount(2) support.  Ids are stable across mount-table compaction.
 * vfs_mount_id_for_path finds the mount covering `abs`; vfs_mountfd_id reads
 * the id from an open mount-fd handle (0 if `h` is not a mount-fd);
 * vfs_move_mount relocates mount `id` to `to`, refreshing the path cache. */
uint64_t vfs_mount_id_for_path(const char *abs);
uint64_t vfs_mountfd_id(int h);
int vfs_move_mount(uint64_t id, const char *to);

/* Mount a fresh tmpfs instance at `path` (absolute, normalised).  Returns 0 or
 * a negative errno.  This is the VFS side of mount(2); only tmpfs is
 * supported, so any other fstype fails with -E_NODEV at the syscall layer. */
int vfs_mount_tmpfs(const char *path);
/* tmpfs mount with mount(2) data= options (size=N, mode/uid/gid, ...). */
int vfs_mount_tmpfs_data(const char *path, const char *data);
int vfs_mount_devtmpfs(const char *path);
/* devpts: the pty slaves are devtmpfs nodes published by the chrdev registry,
 * so mounting this type points the target at /dev/pts rather than building a
 * tree of its own. */
int vfs_mount_devpts(const char *path);

/* Mount the (single, shared) cgroup v2 hierarchy at `path`, as mount(2)
 * does for fstype "cgroup"/"cgroup2".  Returns 0 or a negative errno.
 * Several mounts of the same hierarchy are allowed at different paths. */
int vfs_mount_cgroupfs(const char *path);

/* Bind-mount the already-resolvable absolute path `src` at `tgt`: after this,
 * resolving `tgt` (or anything below it) resolves `src` (+ the same suffix).
 * Returns 0 or a negative errno.  This is the VFS side of mount(2) MS_BIND. */
int vfs_mount_bind(const char *tgt, const char *src);

/* Mount an ext2/ext4 volume from a block device (/dev node name, e.g.
 * "nvme0n1p1") at `path`.  Returns 0 or a negative errno. */
int vfs_mount_bdev(const char *path, const char *devname);

/* Remove the mount at `path`.  Returns 0 or a negative errno. */
int vfs_umount(const char *path);

int vfs_sync_all(void);
int vfs_sync_file(int h);
int vfs_sync_fs_of(int h);

/* The tmpfs mounts currently attached, so /proc/mounts can report them.
 * Without this the file lists only the three static entries, and anything
 * that consults it to decide what is already mounted -- `mount -a`, OpenRC's
 * localmount -- would mount /run a second time on every pass. */
/* Mount an in-RAM ext2 image at `path'.  The caller owns the buffer and must
 * keep it alive; two mounts of one buffer do not share a block cache. */
int         vfs_mount_image(const char *path, uint8_t *img, uint32_t size);

/* pivot_root(2) namespace swing: `new_root' must be a mounted volume (ext2 or
 * tmpfs) and `put_old' a directory inside it.  On success "/" resolves through
 * the new volume and the old tree is reachable at put_old. */
int         vfs_pivot_root(const char *new_root, const char *put_old);

/* Boot-time proof that volumes route independently and that pivot_root both
 * refuses bad input and swings correctly.  0 on pass, -1 when there is no
 * image to test against, -EINVAL on a failed assertion. */

/* ---- filesystem types and the mount API (fsopen family) ----------------
 *
 * FS_TYPES is the registry mount(2) dispatches through; the alias table is why
 * "ext4"/"vfat"/"iso9660" all reach the same block-device probe.  The fsconfig
 * command numbers are Linux's, not ours: systemd passes them straight through.
 */
#define MAX_FSTYPE_NAMES   8

#define FSCONFIG_SET_FLAG        0
#define FSCONFIG_SET_STRING      1
#define FSCONFIG_SET_BINARY      2
#define FSCONFIG_SET_PATH        3
#define FSCONFIG_SET_PATH_EMPTY  4
#define FSCONFIG_SET_FD          5
#define FSCONFIG_CMD_CREATE      6
#define FSCONFIG_CMD_RECONFIGURE 7

#define FSPICK_CLOEXEC          0x0001
#define FSPICK_SYMLINK_NOFOLLOW 0x0002
#define FSPICK_NO_AUTOMOUNT     0x0004
#define FSPICK_EMPTY_PATH       0x0008

typedef struct vfs_fstype vfs_fstype_t;

/* Registry lookup by any alias; NULL when the type does not exist. */
const vfs_fstype_t *vfs_find_fstype(const char *name);

/* mount(2) through the registry (tgt, fstype, dev, data). */
int vfs_mount_fs(const char *tgt, const char *fstype, const char *dev, const char *data);

/* fsopen(2)/fsconfig(2)/fsmount(2)/fspick(2).  fsmount returns an open-file
 * handle for a *detached* mount; move_mount(2) attaches it by mount id
 * (vfs_mountfd_id + vfs_move_mount). */
int vfs_fsopen(const char *fstype);
int vfs_fsconfig(int h, unsigned cmd, const char *key, const void *val, int aux);
int vfs_fsmount(int h, unsigned mflags, unsigned ms_flags);
int vfs_fspick(const char *path, unsigned flags);
int vfs_mount_api_selftest(void);
int vfs_detached_mount_count(void);

/* Mount namespaces.  One namespace == one mount table (vfs.c: vfs_mntns_t).
 * The VFS keeps the table; namespace.c's mnt_namespace_t::root_mount holds the
 * pointer, so unshare(CLONE_NEWNS) is a table copy. */
void *vfs_mntns_current(void);
void *vfs_mntns_clone(void *from);
void  vfs_mntns_hold(void *ns);
void  vfs_mntns_put(void *ns);
/* NULL = back to the process' own namespace (the normal case). */
void  vfs_mntns_switch(void *ns);

int         vfs_selftest(void);

int         vfs_mount_count(void);
const char *vfs_mount_path(int i);

/* The filesystem name of that mount ("tmpfs", "cgroup2", ...), so /proc/mounts
 * can report what each entry actually is instead of calling everything tmpfs.
 * Returns NULL for an index outside the table. */
const char *vfs_mount_fstype(int i);

/* For an MT_BIND mount, the source path being aliased; NULL for other mount
 * types or out-of-range indices.  Used by /proc/mounts. */
const char *vfs_mount_source(int i);

/* Mount-flag queries for the mount covering `abs` (longest prefix, with the
 * synthetic root mount as fallback).  vfs_path_is_ro reports MS_RDONLY and
 * vfs_path_is_nosuid reports MS_NOSUID; both return non-zero when the flag is
 * set.  vfs_mount_remount replaces the mount's flags from `flags` (a set of
 * MS_*), or the root mount for "/" -- the caller merges old bits itself. */
int vfs_path_is_ro(const char *abs);
int vfs_path_is_nosuid(const char *abs);
int vfs_mount_remount(const char *abs, uint32_t flags);
uint32_t vfs_get_mount_flags(const char *abs);

/* Record a mount-propagation mode (MS_SHARED/MS_PRIVATE/MS_SLAVE/MS_UNBINDABLE)
 * on the mount covering `abs`, or the root mount for "/".  GNOS keeps no real
 * propagation tree, so this only stores the mode in the mount's flag word for
 * mount_flags_for_path() to read back -- enough for systemd's boot-time
 * mount(NULL, "/", NULL, MS_REC|MS_SHARED, NULL) to succeed instead of ENODEV.
 * The four modes are mutually exclusive; the new mode replaces any existing one
 * and the other flag bits are preserved.  Returns 0, -E_INVAL on a bad path or
 * a non-propagation flag, -E_INVAL when no mount covers the path. */
int vfs_set_mount_propagation(const char *abs, uint32_t prop);

/* The absolute path a descriptor names (for fchdir / relative openat).
 * Returns NULL if the handle is not open.  The pointer is into the open-file
 * table and only valid until the next VFS call. */
const char *vfs_file_path(int h);

/* The mount id descriptor `h` was opened under -- the number statx(STATX_MNT_ID)
 * and /proc/<pid>/fdinfo's "mnt_id:" line report, and the value systemd's
 * path_is_mount_point() compares between a path and its parent to tell a mount
 * point from a plain directory under it.  Resolved once at open; GNOS_ROOT_MOUNT_ID
 * (1) for the root mount and any path no explicit mount covers. */
uint64_t vfs_file_mnt_id(int h);

/* The mount id of the calling process's descriptor `fd`, for the
 * /proc/<pid>/fdinfo/<fd> "mnt_id:" line.  0 on success (with *out set),
 * -E_BADF for a closed or out-of-range descriptor. */
int vfs_mnt_id_of_fd(int fd, uint64_t *out);

/* Copy the path the current process's descriptor `fd` was opened with into
 * buf.  Returns 0, or a negative errno (-E_BADF for a closed descriptor,
 * -E_INVAL when the file keeps no path).  Backs procfs's /proc/self/fd. */
int vfs_path_of_fd(int fd, char *buf, uint32_t cap);

/* The device operations behind a descriptor, or NULL for a plain file, a
 * directory, or a closed handle.  ioctl() uses this to tell "is this fd the
 * terminal?" without hard-coding a path. */
const vfs_ops_t *vfs_file_ops(int h);

/* The vfs_node_t a descriptor names (its kind, ops, priv, ...).  NULL when
 * the handle is not open.  Callers that implement device ioctls/mmap read
 * their per-device state out of node->priv.  The pointer is into the
 * open-file table and only valid until the next VFS call. */
const vfs_node_t *vfs_file_node(int h);

/* Read `len` bytes from fd at `off` into kernel `buf`; returns the byte
 * count (<= len) or a negative errno.  Lets mmap populate a file mapping. */
int vfs_pread_fd(int h, uint64_t off, void *buf, uint32_t len);

/* Change the permission bits (low 12) of a path's inode; returns 0 or errno. */
int vfs_chmod(const char *path, uint32_t mode);

/* Public path → node resolution (mm/swap.c finds /swapfile with it). */
int vfs_resolve_node(const char *path, vfs_node_t *out, int follow);

/* Root-image filesystem for the swap backing file; NULL when unmounted. */
void *vfs_root_image(void);

/* True when `abs` resolves on the boot ext2 volume itself -- that is, no
 * tmpfs/cgroup/fat/iso/dev/bind mount covers it.  name_to_handle_at(2) needs
 * this: a handle names an inode on one specific volume, and the only volume
 * whose inodes this kernel can hand out is the root image. */
int vfs_path_is_root_volume(const char *abs);

/* chown(2) family.  (uint32_t)-1 leaves a component alone. */
int vfs_chown(const char *path, uint32_t uid, uint32_t gid, int follow);
int vfs_fchown(int h, uint32_t uid, uint32_t gid);

/* Owner/permission snapshot used by the syscall layer's access checks. */
int vfs_owner(const char *path, uint32_t *uid, uint32_t *gid, uint32_t *mode, int *is_dir,
              int follow);

/* Owner stamped onto files created from now on. */
void vfs_set_creator(uint32_t uid, uint32_t gid);

/* getdents64(217): fill a musl struct dirent buffer from a directory fd. */
int64_t vfs_dir_getdents64(int h, void *buf, uint32_t len);

/*
 * Open-file table.  A "handle" is an index into a global table of open file
 * descriptions, each with a reference count -- exactly the POSIX model, and
 * the reason fork() can hand a child the same file offset as its parent by
 * doing nothing more than bumping a counter.  Per-process fd numbers live in
 * the PCB and map onto these handles.
 */
int     vfs_file_open(const char *path, int flags);
int32_t vfs_file_read(int h, void *buf, uint32_t len);
int32_t vfs_file_write(int h, const void *buf, uint32_t len);
int64_t vfs_file_seek(int h, int64_t off, int whence);
/* pread(2)/pwrite(2): transfer at an explicit offset and leave the shared
 * file position alone.  That last part is the whole point -- two threads, or
 * a parent and the child that inherited the description, can read different
 * parts of one file without racing over the offset.  A pipe or a socket has
 * no offset to name, so those get ESPIPE. */
int32_t vfs_file_pread(int h, void *buf, uint32_t len, uint64_t off);
int32_t vfs_file_pwrite(int h, const void *buf, uint32_t len, uint64_t off);
void    vfs_file_ref(int h);
void    vfs_file_unref(int h);
uint8_t vfs_file_kind(int h);
int     vfs_pipe_readable(int h);
int     vfs_pipe_writable(int h);

/*
 * Create a pipe: two handles onto one kernel buffer.  The buffer stays alive
 * exactly as long as somebody holds one of the ends, which is what turns
 * "the writer closed" into an end-of-file for the reader.
 */
int vfs_pipe(int *read_handle, int *write_handle);

/*
 * Wrap a socket -- an index into sock.c's table -- in an open-file handle.
 *
 * Sockets are not names and never appear in a directory, but everything a
 * descriptor can do to them (read, write, dup, close, poll) is already
 * implemented once in the open-file table, and a socket that lived outside it
 * would need every one of those written a second time.  The handle *owns* the
 * socket from here on: the last unref closes it, which is what makes close(2)
 * on the last dup tear down a TCP connection.
 */
int vfs_socket(int sock_index);

/* The same pair for an AF_NETLINK socket, which is its own node kind. */
int vfs_socket_nl(int nl_index);

/* The socket index behind a handle, or -1 if the handle is not a socket.
 * This is how the syscall layer tells socket calls from file calls without
 * keeping a second table of which fd is which. */
int vfs_file_sock(int h);

/* The netlink index behind a handle, or -1 if the handle is not one. */
int vfs_file_netlink(int h);

/* The access-mode / status flags (O_* bits) of a handle.  fcntl(F_GETFL)
 * needs this; for sockets it carries O_NONBLOCK in step with sock_set_nonblock
 * so that F_GETFL/F_SETFL round-trip the non-blocking bit exactly. */
int vfs_file_flags(int h);
/* Set the O_NONBLOCK bit of a handle's flags, preserving the access mode. */
void vfs_file_setfl(int h, int nonblock);

/* Convenience wrapper used by the boot path: slurp a whole file. */
int vfs_read_all(const char *path, void *buf, uint32_t cap, uint32_t *out_size);

#endif
