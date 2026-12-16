/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ext2.h — read/write ext2 driver over an in-memory image, or a block device.
 * (GPLv2)
 *
 * Two backends share one driver.  In the default "image" mode the volume is
 * the initrd the bootloader dropped in RAM, so a "block read" is just a
 * pointer into the image and a write is a store to that same RAM; the volume
 * is genuinely writable -- mkdir, rm and friends really do allocate blocks
 * and inodes -- but only until the machine is switched off.
 *
 * In "disk" mode the same routines sit on top of a caller-supplied block
 * device (e.g. /dev/sda1) through a small block cache: every lookup borrows a
 * cache slot and hands the borrow back when the block is no longer needed,
 * and returning a borrowed slot flushes it if it was written to.  The borrow
 * discipline is what keeps this single-threaded kernel honest -- a borrowed
 * slot is never evicted, so a live pointer stays valid.
 *
 * ext3 images mount too.  ext3 is ext2 plus a journal, and the journal lives
 * in an ordinary inode described by a *compatible* feature flag, which by
 * definition an implementation may ignore.  We ignore it: nothing here needs
 * crash recovery when the filesystem evaporates at power-off anyway.
 *
 * What we deliberately do not implement: symlinks, extended attributes, and
 * HTree directory indexes (the image is built with ^dir_index so no directory
 * is ever indexed).  Anything with an unknown *incompatible* feature bit --
 * ext4 extents above all -- is refused at mount time rather than silently
 * misread.
 */
#ifndef GNUCOS_EXT2_H
#define GNUCOS_EXT2_H

#include <stdint.h>

#define EXT2_SUPER_OFF      1024 /* the superblock never moves */
#define EXT2_MAGIC          0xEF53
#define EXT2_ROOT_INO       2
#define EXT2_GOOD_OLD_ISIZE 128 /* rev 0 has no s_inode_size field */
#define EXT2_NAME_MAX       64  /* what we report, not what we match */

/* i_mode type bits */
#define EXT2_S_IFMT  0xF000
#define EXT2_S_IFREG 0x8000
#define EXT2_S_IFDIR 0x4000
#define EXT2_S_IFLNK 0xA000

/* directory entry file_type values (the `filetype` feature) */
#define EXT2_FT_REG     1
#define EXT2_FT_DIR     2
#define EXT2_FT_SYMLINK 7

/* i_block[] layout: 12 direct, then one of each indirect level */
#define EXT2_NDIR_BLOCKS 12
#define EXT2_IND_BLOCK   12
#define EXT2_DIND_BLOCK  13
#define EXT2_TIND_BLOCK  14
#define EXT2_N_BLOCKS    15

/*
 * The only incompatible feature we can cope with.  FILETYPE merely says the
 * one-byte file_type field in a directory entry is meaningful; we read it
 * when present and fall back to the inode's mode when it is not.
 */
#define EXT2_FEATURE_INCOMPAT_FILETYPE 0x0002

/* Failure codes from the mutating calls; the VFS maps them onto errno. */
#define EXT2_OK        0
#define EXT2_ENOENT    (-1)
#define EXT2_EEXIST    (-2)
#define EXT2_ENOSPC    (-3)
#define EXT2_ENOTDIR   (-4)
#define EXT2_ENOTEMPTY (-5)
#define EXT2_EINVAL    (-6)
#define EXT2_EISDIR    (-7)
#define EXT2_EROFS     (-8)

/*
 * Block cache geometry for disk mode.  The cache is a fixed array of
 * whole-block slots.  EXT2_CACHE_SLOTS is sized for the deepest nesting any
 * routine here reaches -- a rename over a full directory allocates at most
 * eight simultaneously-borrowed blocks -- and each borrow pins its slot, so
 * a live pointer can never be evicted out from under its user.
 */
#define EXT2_CACHE_SLOTS 16
#define EXT2_MAX_BLOCK   4096

/* Persistent inode-object hash for tree links.  Inodes are interned lazily on
 * lookup; the 256 buckets cover a graphical boot's live working set with a
 * tiny fixed footprint.  Nodes are never freed (a mount reuses/zeroes the
 * hash), so pointers copied into dcache entries and open files stay valid. */
#define EXT2_NODE_HASH 256

/*
 * EXT4 features this driver reads.  EXTENTS moves file block maps into a
 * B-tree inside i_block[]; 64BIT widens group descriptors and block
 * numbers past 2^32; FLEX_BG only relocates bitmaps within the group
 * table's flex groups and does not change how any block is found.  All
 * three are tolerated; files with extent trees are read-only, ext2-style
 * indirect files remain fully read-write either way.
 */
#define EXT4_FEATURE_INCOMPAT_EXTENTS 0x0040
#define EXT4_FEATURE_INCOMPAT_64BIT   0x0080
#define EXT4_FEATURE_INCOMPAT_MMP     0x0100
#define EXT4_FEATURE_INCOMPAT_FLEX_BG 0x0200
#define EXT4_FEATURE_INCOMPAT_INLINE  0x8000

/* RO_COMPAT bit we do not implement: a volume carrying it must never be
 * written, because every metadata block would need a CRC we never maintain. */
#define EXT4_FEATURE_RO_COMPAT_METADATA_CSUM 0x0400

#define EXT4_EXTENTS_FL               0x00080000 /* i_flags */

/* i_size_high sits at byte 108 -- the directory-ACL slot on rev-0 ext2,
 * repurposed by ext4 (and rev-1 ext2/3 with HUGE_FILE) for regular files. */
#define I_SIZE_HIGH 108

/*
 * Raw block I/O for disk mode.  `ctx` is whatever the caller passed to
 * ext2_mount_bdev; `off` is a byte offset into the device and `len` a byte
 * count.  Each call returns the number of bytes transferred, or a negative
 * errno.  NULL callbacks are the image-mode marker.
 */
typedef struct {
    int32_t (*read)(void *ctx, uint64_t off, void *buf, uint32_t len);
    int32_t (*write)(void *ctx, uint64_t off, const void *buf, uint32_t len);
    void *ctx;
} ext2_blkio_t;

typedef struct ext2_node ext2_node_t;

typedef struct {
    uint8_t *img;
    uint32_t img_size;

    /* Block-device backend; NULL callbacks mean image mode. */
    ext2_blkio_t blkio;

    /* Block cache (disk mode only): one whole block per slot. */
    uint8_t  cache_data[EXT2_CACHE_SLOTS][EXT2_MAX_BLOCK];
    uint32_t cache_blk[EXT2_CACHE_SLOTS];    /* 0xFFFFFFFF = free */
    uint8_t  cache_borrow[EXT2_CACHE_SLOTS]; /* borrowed slots are never evicted */
    uint32_t cache_tick;                     /* LRU clock */
    uint32_t cache_age[EXT2_CACHE_SLOTS];

    uint32_t block_size;
    uint32_t inodes_count;
    uint32_t blocks_count;
    uint32_t first_data_block; /* 1 when block_size == 1024, else 0 */
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t first_ino; /* first inode a file may use (11 on rev 1) */
    uint32_t group_count;
    uint32_t gdt_off; /* byte offset of the group descriptor table */

    uint32_t alloc_hint;   /* block number the last search stopped at */
    int      has_filetype; /* directory entries carry a type byte */

    /* EXT4 geometry.  desc_size is 32 on ext2/3 and 64 on 64-bit ext4
     * volumes; has_extents marks a volume whose files may use extent
     * trees (those files read read-only); has_64bit switches group
     * descriptor block pointers to the high words. */
    uint16_t desc_size;
    int      has_extents;
    int      has_64bit;

    /* Owner stamped onto newly allocated inodes.  ext2 has no notion of a
     * "current process", so the VFS pushes the caller's effective ids down
     * here before every create; both default to root at mount time. */
    uint32_t creator_uid;
    uint32_t creator_gid;

    /* Lazy inode-object pool backing vfs_node_t.parent/children/sibling. */
    ext2_node_t *node_hash[EXT2_NODE_HASH];

    /* How many mount tables reference this instance.  A mount namespace is a
     * copy of a mount table, so one volume can be visible in several at once;
     * umount in one namespace must not free the instance the others still
     * route through.  Reaches 1 at mount time. */
    int ns_refs;
} ext2_fs_t;

/*
 * A resolved name.  `ino` is the handle everything else takes; the rest is a
 * snapshot of the inode taken at lookup time, which ext2_write() keeps in
 * step as the file grows.
 */
typedef struct {
    char     name[EXT2_NAME_MAX]; /* leaf name, NUL-terminated */
    uint32_t ino;                 /* 0 means "no such entry" */
    uint32_t size;
    uint16_t mode; /* i_mode, so EXT2_S_IFDIR & co. apply */
    uint16_t uid;  /* i_uid  — owning user  */
    uint16_t gid;  /* i_gid  — owning group */
} ext2_dirent_t;

/* Directory cursor: a byte offset into the directory's own data stream. */
typedef struct {
    ext2_fs_t *fs;
    uint32_t   ino;
    uint32_t   off;
    uint32_t   size;
} ext2_dir_t;

/* A persistent dentry for one inode.  Children are linked through `sibling`
 * (the same shape tmpfs uses); `ent` is the inode snapshot taken on first
 * sight so parent/child navigation can rebuild a vfs_node_t without a path. */
struct ext2_node {
    uint32_t          ino;
    ext2_fs_t        *fs;
    struct ext2_node *parent;
    struct ext2_node *children;
    struct ext2_node *sibling;
    struct ext2_node *hash_next;
    ext2_dirent_t     ent;
    int               is_dir;
};

/* Resolve a path and additionally report the inode of its literal parent
 * (the `..`/path-walk parent).  Same as ext2_lookup plus parent_out. */
int ext2_lookup_ex(ext2_fs_t *fs, const char *path, ext2_dirent_t *out, int follow_final,
                   uint32_t *parent_out);

/* Intern the persistent object for `ino`, attaching it under `parent_ino`
 * and naming it `name`.  Never returns a stack/temporary pointer. */
ext2_node_t *ext2_node_get(ext2_fs_t *fs, uint32_t ino, uint32_t parent_ino, const char *name);

/* Ensure the one-level child list of a directory object is populated. */
void ext2_node_ensure_children(ext2_node_t *dir);

/* Drop all cached parent/children links on namespace changes (nodes stay
 * allocated; they are rebuilt lazily on the next lookup). */
void ext2_tree_invalidate(ext2_fs_t *fs);

/* Parse the superblock.  Returns 1 on success, 0 if this is not an ext2/3
 * volume or it uses features we would misread. */
int ext2_mount(ext2_fs_t *fs, uint8_t *img, uint32_t img_size);

/* Mount the same driver on a block device.  `blkio` must stay valid for as
 * long as the fs does; its callbacks move whole blocks.  Returns 1 on
 * success (the superblock and geometry were read and validated), 0 on
 * failure.  `fs` must be zeroed first, exactly as with ext2_mount. */
int ext2_mount_bdev(ext2_fs_t *fs, const ext2_blkio_t *blkio);

/* True when the fs was mounted on a block device rather than a RAM image. */
int ext2_is_bdev(const ext2_fs_t *fs);

/* Start iterating a directory.  ino == 0 means the root directory. */
void ext2_opendir(ext2_fs_t *fs, uint32_t ino, ext2_dir_t *dir);

/* Fetch the next entry, skipping "." and "..".  1 on success, 0 at the end. */
int ext2_readdir(ext2_dir_t *dir, ext2_dirent_t *out);

/* The inode a directory's ".." entry names (root's parent is itself).  Used
 * to emit ".." from getdents64, which must report it even though ext2_readdir
 * skips it. */
uint32_t ext2_parent_ino(ext2_fs_t *fs, uint32_t ino);

/* One inode's identity, for open_by_handle_at(2).  `generation' is i_generation
 * -- the field that lets a handle survive an inode number being reused -- and
 * `parent' comes from ext2_parent_ino(), so a handle can be walked back into a
 * path.  Returns 0 when the inode is live, -1 when it is free or was deleted
 * (i_dtime set, which is how this driver marks an unlinked inode). */
typedef struct {
    uint32_t ino;
    uint32_t parent;
    uint32_t generation;
    uint32_t size;
    uint16_t mode;
    uint16_t uid;
    uint16_t gid;
    uint16_t links;
} ext2_inode_info_t;

int ext2_inode_info(ext2_fs_t *fs, uint32_t ino, ext2_inode_info_t *out);

/* Find `child_ino's name inside `parent_ino' ("." and ".." skipped).  Used to
 * turn an inode number back into a path, one component at a time.  Returns 0
 * and fills `out' on success, -1 when the entry is not there. */
int ext2_child_name(ext2_fs_t *fs, uint32_t parent_ino, uint32_t child_ino,
                    char *out, uint32_t cap);

/* Resolve an absolute path such as "/init.elf".  Case sensitive, as ext2 is.
 * When `follow_final` is set, a symlink at the very end of the path is
 * followed; when clear, the symlink inode itself is returned (lstat/readlink). */
int ext2_lookup(ext2_fs_t *fs, const char *path, ext2_dirent_t *out, int follow_final);

/* True when the entry names a directory. */
int ext2_is_dir(const ext2_dirent_t *ent);

/* Copy up to `len` bytes from `off`.  Returns the number of bytes copied. */
uint32_t ext2_read(ext2_fs_t *fs, const ext2_dirent_t *ent, uint32_t off, void *buf, uint32_t len);

/* ---- the mutating half ------------------------------------------------ */

/* Store `len` bytes at `off`, allocating blocks and growing i_size as needed.
 * `ent->size` is updated to match the inode.  Returns bytes stored. */
uint32_t ext2_write(ext2_fs_t *fs, ext2_dirent_t *ent, uint32_t off, const void *buf, uint32_t len);

/* Create an empty regular file, or a directory complete with "." and "..". */
int ext2_create(ext2_fs_t *fs, const char *path, int isdir, ext2_dirent_t *out);

/* Create a symbolic link `path` pointing at `target`. */
int ext2_symlink(ext2_fs_t *fs, const char *target, const char *path);

/* Create a hard link `newpath` to the file named by `oldpath`. */
int ext2_link(ext2_fs_t *fs, const char *oldpath, const char *newpath);

/* Read a symlink's target into `buf` (size `cap`).  Returns the length, or a
 * negative EXT2_* code on error. */
int ext2_readlink(ext2_fs_t *fs, const char *path, char *buf, uint32_t cap);

/* Rename `src` to `dst`.  Handles file/file, file/overwrite, dir/dir
 * (refusing a non-empty destination), and dir/empty-dir. */
int ext2_rename(ext2_fs_t *fs, const char *src, const char *dst);

/* Remove a file, or an empty directory. */
int ext2_unlink(ext2_fs_t *fs, const char *path);

/* Release every block of a file and reset its size to zero. */
int ext2_truncate(ext2_fs_t *fs, ext2_dirent_t *ent);

/* Set a file's length to `len`, growing into a hole or zeroing the tail. */
int ext2_setsize(ext2_fs_t *fs, ext2_dirent_t *ent, uint64_t len);

/* Live block/inode counters for statfs(2). */
void ext2_usage(ext2_fs_t *fs, uint64_t *blocks, uint64_t *bfree, uint64_t *files, uint64_t *ffree);

/* Push every dirty block of this volume to the device.  Returns 0 when the
 * medium has it, -1 on I/O failure.  Ordering between blocks is not promised --
 * there is no journal.  fsync(2)/syncfs(2)/sync(2) all land here. */
int ext2_sync(ext2_fs_t *fs);

/* Replace the permission bits (low 12) of an inode; the type bits survive. */
int ext2_chmod(ext2_fs_t *fs, ext2_dirent_t *ent, uint16_t mode);

/* Change owner and/or group.  (uint32_t)-1 leaves a component unchanged. */
int ext2_chown(ext2_fs_t *fs, ext2_dirent_t *ent, uint32_t uid, uint32_t gid);

/* Owner stamped onto inodes created from now on (see ext2_create).  The VFS
 * sets this from the calling process's effective ids before each create. */
void ext2_set_creator(ext2_fs_t *fs, uint32_t uid, uint32_t gid);

#endif
