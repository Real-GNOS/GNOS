/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ext2.c — an ext2/ext3 driver that works on a RAM image or a block device.
 * (GPLv2)
 *
 * Layout recap, because every routine below is an expression of it:
 *
 *   byte 1024        superblock
 *   block  N+1       group descriptor table (N = first data block)
 *   per group        block bitmap, inode bitmap, inode table, then data
 *
 * A file's data blocks are found through i_block[]: twelve direct entries and
 * then one single-, one double- and one triple-indirect block.  That is the
 * whole of the "allocation" story; there are no extents and no b-trees.
 *
 * Two backends share one code path.  In image mode the volume is already in
 * memory, so every lookup ends in a pointer rather than an I/O and the code
 * reads as pointer arithmetic over a byte array.  In disk mode the same
 * lookups borrow whole blocks through a small cache; see blk_put_ptr() below
 * for the borrow discipline.  All multi-byte fields are little-endian and are
 * touched only through the rd/wr helpers, which keeps us honest about
 * alignment: directory entries are only 4-byte aligned, and their names make
 * the following entry start anywhere.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/ext2.h>
#include <gnos/pagecache.h>
#include <gnos/kstring.h>
#include <gnos/heap.h>
#include <gnos/dcache.h>

#include <ext2_internal.h>

/* ---- superblock field offsets ----------------------------------------- */
/* The four superblock counters are shared with file.c; see ext2_internal.h. */
#define SB_FIRST_DATA_BLOCK 20
#define SB_LOG_BLOCK_SIZE   24
#define SB_BLOCKS_PER_GROUP 32
#define SB_INODES_PER_GROUP 40
#define SB_WTIME            48
#define SB_MAGIC            56
#define SB_REV_LEVEL        76
#define SB_FIRST_INO        84
#define SB_INODE_SIZE       88
#define SB_FEATURE_INCOMPAT 96
#define SB_FEATURE_ROCOMPAT 100
#define SB_DESC_SIZE        254 /* rev 1: group descriptor size */

/* ---- group descriptor field offsets ----------------------------------- */
#define GD_SIZE         32
#define GD_BLOCK_BITMAP 0
#define GD_INODE_BITMAP 4
#define GD_INODE_TABLE  8
#define GD_FREE_BLOCKS  12
#define GD_FREE_INODES  14
#define GD_USED_DIRS    16

/* ---- inode field offsets ---------------------------------------------- */
/* I_MODE/I_UID/I_SIZE/I_CTIME/I_GID/I_FLAGS are shared with file.c;
 * see ext2_internal.h. */
#define I_ATIME  8
#define I_MTIME  16
#define I_DTIME  20
#define I_LINKS  26
#define I_BLOCKS 28
#define I_BLOCK  40 /* i_block[15] */

/* ---- directory entry field offsets ------------------------------------ */
#define DE_INODE     0
#define DE_REC_LEN   4
#define DE_NAME_LEN  6
#define DE_FILE_TYPE 7
#define DE_NAME      8
#define DE_MIN       8 /* header size before the name */

/* ---- little-endian accessors ------------------------------------------ */
uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ---- block cache (disk mode) ------------------------------------------ */
/*
 * Disk mode moves whole blocks through a fixed array of slots, because a
 * block device cannot hand out a pointer to an arbitrary offset the way a
 * RAM image can.  The cache doubles as the read-modify-write discipline:
 *
 *   blk_ptr()/sb_ptr()/gd_ptr()/inode_ptr() return a *borrowed* slot;
 *   the borrow is returned with blk_put().  A borrowed slot is never
 *   evicted and is pinned for as long as any borrow of it is outstanding,
 *   so holding a pointer across nested calls is safe -- the slot cannot be
 *   re-used underneath it.  When the last borrow of a slot comes back, the
 *   slot is written back to the device, which turns the common pattern
 *
 *       uint8_t *p = blk_ptr(fs, blk);
 *       ...mutate a few bytes of *p...
 *       blk_put(fs, p);
 *
 *   into a complete read-modify-write cycle without any routine having to
 *   know which device it is talking to.  Image mode borrows nothing and
 *   blk_put() is a no-op there.
 *
 * The rules that keep the driver correct:
 *   - every borrow must be returned exactly once, after the pointer's last
 *     use; a returned pointer must not be touched again;
 *   - loops that borrow repeatedly (directory walks, read/write data
 *     loops) must return each borrow before the next iteration, or the
 *     slots fill with dead borrows;
 *   - EXT2_CACHE_SLOTS must exceed the deepest simultaneous borrow
 *     nesting; the worst walker is rename, which pins seven blocks.
 */
/* Every device access goes through the page cache: a block is fetched from
 * the disk once and served from memory after that (see pagecache.c).  A write
 * only *dirties* a page -- the caller does not learn when the device actually
 * accepted it, because it has not yet.  ext2_sync() at the bottom of this file
 * is the point where that becomes true, and it is the only one. */
static int blkio_rd(ext2_fs_t *fs, uint32_t blk, void *buf)
{
    return pagecache_read(fs->blkio.ctx, fs->blkio.read, (uint64_t)blk * fs->block_size, buf,
                          fs->block_size);
}

static int blkio_wr(ext2_fs_t *fs, uint32_t blk, const void *buf)
{
    return pagecache_write(fs->blkio.ctx, fs->blkio.read, fs->blkio.write,
                           (uint64_t)blk * fs->block_size, buf, fs->block_size);
}

/* Borrow the whole block `blk`, loading it if it is not cached.  Returns a
 * pointer into a slot, or NULL if the volume is full of borrowed blocks
 * (which the nesting guarantees cannot happen) or the read failed. */
static uint8_t *cache_borrow(ext2_fs_t *fs, uint32_t blk)
{
    int      free_slot = -1;
    uint32_t oldest    = 0xFFFFFFFFu;

    for (int i = 0; i < EXT2_CACHE_SLOTS; i++) {
        if (fs->cache_blk[i] == blk) {
            fs->cache_borrow[i]++;
            fs->cache_age[i] = fs->cache_tick++;
            return fs->cache_data[i];
        }
        if (!fs->cache_borrow[i] && fs->cache_age[i] < oldest) {
            oldest    = fs->cache_age[i];
            free_slot = i;
        }
    }
    if (free_slot < 0)
        return NULL;

    if (blkio_rd(fs, blk, fs->cache_data[free_slot]) < 0)
        return NULL;

    fs->cache_blk[free_slot]    = blk;
    fs->cache_borrow[free_slot] = 1;
    fs->cache_age[free_slot]    = fs->cache_tick++;
    return fs->cache_data[free_slot];
}

/* Return a borrow taken by blk_ptr() and friends.  A slot whose last borrow
 * comes back is written back to the device, completing the read-modify-write
 * cycle.  Interior pointers (into a superblock, GD or inode) are fine: the
 * slot index is recovered from the pointer's address, not the block. */
static void cache_put(ext2_fs_t *fs, uint8_t *p)
{
    int slot = (int)((p - fs->cache_data[0]) / fs->block_size);
    if (slot < 0 || slot >= EXT2_CACHE_SLOTS)
        return;

    if (fs->cache_borrow[slot] == 0)
        return;
    if (--fs->cache_borrow[slot] == 0)
        blkio_wr(fs, fs->cache_blk[slot], fs->cache_data[slot]);
}

/* Return a borrow taken by blk_ptr()/sb_ptr()/gd_ptr()/inode_ptr().  Image
 * mode has nothing to return, so the call must still be made for
 * uniformity's sake. */
void blk_put(ext2_fs_t *fs, uint8_t *p)
{
    if (fs->blkio.read && p)
        cache_put(fs, p);
}

/* ---- image geometry --------------------------------------------------- */
/* The superblock sits at byte 1024, which for 1 KiB blocks is block 1 and
 * for bigger blocks is inside block 0; borrow the block it lives in and
 * step into it.  Returns a borrowed pointer (blk_put it), or NULL. */
uint8_t *sb_ptr(ext2_fs_t *fs)
{
    uint32_t blk = EXT2_SUPER_OFF / fs->block_size;
    uint32_t off = EXT2_SUPER_OFF % fs->block_size;

    if (fs->blkio.read) {
        uint8_t *p = cache_borrow(fs, blk);
        return p ? p + off : NULL;
    }
    return fs->img + EXT2_SUPER_OFF;
}

/*
 * A stand-in for the wall clock, which this kernel does not have.
 *
 * It exists for one field: i_dtime.  ext2 threads its list of orphaned inodes
 * through i_dtime, storing the *next inode number* there, so e2fsck reads any
 * small dtime as a link in that list rather than as a deletion time.  Marking
 * a freed inode with a plausible timestamp instead keeps the image clean; the
 * one mke2fs left in s_wtime is real, and no worse than any constant we could
 * invent.
 */
uint32_t fs_now(ext2_fs_t *fs)
{
    uint8_t *sb = sb_ptr(fs);
    if (!sb)
        return 0;
    uint32_t t = rd32(sb + SB_WTIME);
    blk_put(fs, sb);
    return t ? t : 0x40000000u; /* 2004, if the image had none */
}

/* Pointer to a whole block, or NULL if it falls outside the volume.  In disk
 * mode the pointer is borrowed from the cache and blk_put() returns it. */
uint8_t *blk_ptr(ext2_fs_t *fs, uint64_t blk)
{
    if (!blk || blk >= fs->blocks_count)
        return NULL;

    if (fs->blkio.read)
        return cache_borrow(fs, blk);

    uint64_t off = (uint64_t)blk * fs->block_size;
    if (off + fs->block_size > fs->img_size)
        return NULL;
    return fs->img + off;
}

static void zero_block(ext2_fs_t *fs, uint32_t blk)
{
    uint8_t *p = blk_ptr(fs, blk);
    if (p) {
        memset(p, 0, fs->block_size);
        blk_put(fs, p);
    }
}

/* The group descriptor `group`, borrowed in disk mode.  desc_size (32 or
 * 64) divides every legal block size and gdt_off is a multiple of it, so
 * an entry never straddles a block boundary. */
static uint8_t *gd_ptr(ext2_fs_t *fs, uint32_t group)
{
    if (group >= fs->group_count)
        return NULL;

    uint64_t off = (uint64_t)fs->gdt_off + (uint64_t)group * fs->desc_size;
    if (fs->blkio.read) {
        uint8_t *p = cache_borrow(fs, (uint32_t)(off / fs->block_size));
        return p ? p + (uint32_t)(off % fs->block_size) : NULL;
    }

    if (off + fs->desc_size > fs->img_size)
        return NULL;
    return fs->img + off;
}

/* A group's block pointer.  On a 64BIT volume each of the three block
 * pointers carries a high 32-bit word at descriptor offset 20 (the
 * layout: 32-byte legacy fields, then __hi_dword at +20..+31).  Reading
 * the high half of a 32-byte descriptor would be reading the next
 * entry's magic, so the caller passes the whole descriptor and this
 * picks the right pair. */
static uint64_t gd_block(ext2_fs_t *fs, const uint8_t *gd, int which)
{
    /* which: 0 = block bitmap, 1 = inode bitmap, 2 = inode table */
    static const int lo_off[3] = {GD_BLOCK_BITMAP, GD_INODE_BITMAP, GD_INODE_TABLE};
    uint64_t         blk       = rd32(gd + lo_off[which]);
    if (fs->has_64bit && fs->desc_size >= 64)
        blk |= (uint64_t)rd32(gd + 20 + which * 4) << 32;
    return blk;
}

/* Pointer to the raw inode, or NULL if the number is out of range.  The
 * borrow on the group descriptor is returned before the inode itself is
 * borrowed, so the caller owns exactly one borrow. */
uint8_t *inode_ptr(ext2_fs_t *fs, uint32_t ino)
{
    if (ino < 1 || ino > fs->inodes_count)
        return NULL;

    uint32_t g   = (ino - 1) / fs->inodes_per_group;
    uint32_t idx = (ino - 1) % fs->inodes_per_group;

    uint8_t *gd = gd_ptr(fs, g);
    if (!gd)
        return NULL;

    uint64_t off = gd_block(fs, gd, 2) * fs->block_size + (uint64_t)idx * fs->inode_size;
    blk_put(fs, gd);

    if (fs->blkio.read) {
        uint8_t *p = cache_borrow(fs, (uint32_t)(off / fs->block_size));
        return p ? p + (uint32_t)(off % fs->block_size) : NULL;
    }

    if (off + fs->inode_size > fs->img_size)
        return NULL;
    return fs->img + off;
}

/* How many blocks group `g` actually covers (the last one is usually short). */
static uint32_t group_blocks(ext2_fs_t *fs, uint32_t g)
{
    uint32_t base = fs->first_data_block + g * fs->blocks_per_group;
    if (base >= fs->blocks_count)
        return 0;

    uint32_t left = fs->blocks_count - base;
    return left < fs->blocks_per_group ? left : fs->blocks_per_group;
}

/* ---- bitmaps ---------------------------------------------------------- */
static int bit_test(const uint8_t *bm, uint32_t i)
{
    return (bm[i >> 3] >> (i & 7)) & 1;
}

static void bit_set(uint8_t *bm, uint32_t i)
{
    bm[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static void bit_clear(uint8_t *bm, uint32_t i)
{
    bm[i >> 3] &= (uint8_t) ~(1u << (i & 7));
}

static void sb_add_free_blocks(ext2_fs_t *fs, int32_t delta)
{
    uint8_t *sb = sb_ptr(fs);
    if (!sb)
        return;
    wr32(sb + SB_FREE_BLOCKS, rd32(sb + SB_FREE_BLOCKS) + (uint32_t)delta);
    blk_put(fs, sb);
}

static void sb_add_free_inodes(ext2_fs_t *fs, int32_t delta)
{
    uint8_t *sb = sb_ptr(fs);
    if (!sb)
        return;
    wr32(sb + SB_FREE_INODES, rd32(sb + SB_FREE_INODES) + (uint32_t)delta);
    blk_put(fs, sb);
}

static void gd_add16(uint8_t *gd, int off, int32_t delta)
{
    wr16(gd + off, (uint16_t)(rd16(gd + off) + (uint16_t)delta));
}

/*
 * Grab one free data block.  First fit, resuming from wherever the previous
 * search stopped so that a long sequence of writes does not rescan the same
 * full groups over and over.
 */
static uint32_t balloc(ext2_fs_t *fs)
{
    uint32_t start = fs->alloc_hint / (fs->blocks_per_group ? fs->blocks_per_group : 1);
    if (start >= fs->group_count)
        start = 0;

    for (uint32_t n = 0; n < fs->group_count; n++) {
        uint32_t g  = (start + n) % fs->group_count;
        uint8_t *gd = gd_ptr(fs, g);
        if (!gd)
            continue;
        if (rd16(gd + GD_FREE_BLOCKS) == 0) {
            blk_put(fs, gd);
            continue;
        }

        uint8_t *bm = blk_ptr(fs, gd_block(fs, gd, 0));
        if (!bm) {
            blk_put(fs, gd);
            continue;
        }

        uint32_t count = group_blocks(fs, g);
        for (uint32_t i = 0; i < count; i++) {
            if (bit_test(bm, i))
                continue;

            bit_set(bm, i);
            gd_add16(gd, GD_FREE_BLOCKS, -1);
            sb_add_free_blocks(fs, -1);

            uint32_t blk   = fs->first_data_block + g * fs->blocks_per_group + i;
            fs->alloc_hint = blk;
            zero_block(fs, blk);

            blk_put(fs, bm);
            blk_put(fs, gd);
            return blk;
        }
        blk_put(fs, bm);
        blk_put(fs, gd);
    }
    return 0;
}

static void bfree(ext2_fs_t *fs, uint32_t blk)
{
    if (blk < fs->first_data_block || blk >= fs->blocks_count)
        return;

    uint32_t rel = blk - fs->first_data_block;
    uint32_t g   = rel / fs->blocks_per_group;
    uint32_t i   = rel % fs->blocks_per_group;

    uint8_t *gd = gd_ptr(fs, g);
    if (!gd)
        return;

    uint8_t *bm = blk_ptr(fs, gd_block(fs, gd, 0));
    if (!bm) {
        blk_put(fs, gd);
        return;
    }

    if (!bit_test(bm, i)) {
        blk_put(fs, bm);
        blk_put(fs, gd);
        return;
    }

    bit_clear(bm, i);
    gd_add16(gd, GD_FREE_BLOCKS, +1);
    sb_add_free_blocks(fs, +1);

    blk_put(fs, bm);
    blk_put(fs, gd);

    if (blk < fs->alloc_hint)
        fs->alloc_hint = blk;
}

/* Grab one free inode.  `isdir` only affects the per-group directory tally,
 * which the allocator uses to spread directories across groups; we keep it
 * accurate so the image still passes e2fsck. */
static uint32_t ialloc(ext2_fs_t *fs, int isdir)
{
    for (uint32_t g = 0; g < fs->group_count; g++) {
        uint8_t *gd = gd_ptr(fs, g);
        if (!gd)
            continue;
        if (rd16(gd + GD_FREE_INODES) == 0) {
            blk_put(fs, gd);
            continue;
        }

        uint8_t *bm = blk_ptr(fs, gd_block(fs, gd, 1));
        if (!bm) {
            blk_put(fs, gd);
            continue;
        }

        for (uint32_t i = 0; i < fs->inodes_per_group; i++) {
            uint32_t ino = g * fs->inodes_per_group + i + 1;
            if (ino > fs->inodes_count)
                break;
            if (ino < fs->first_ino || bit_test(bm, i))
                continue;

            bit_set(bm, i);
            gd_add16(gd, GD_FREE_INODES, -1);
            sb_add_free_inodes(fs, -1);
            if (isdir)
                gd_add16(gd, GD_USED_DIRS, +1);

            uint8_t *ip = inode_ptr(fs, ino);
            if (ip)
                memset(ip, 0, fs->inode_size);
            blk_put(fs, ip);
            blk_put(fs, bm);
            blk_put(fs, gd);
            return ino;
        }
        blk_put(fs, bm);
        blk_put(fs, gd);
    }
    return 0;
}

static void ifree(ext2_fs_t *fs, uint32_t ino, int isdir)
{
    if (ino < fs->first_ino || ino > fs->inodes_count)
        return;

    uint32_t g = (ino - 1) / fs->inodes_per_group;
    uint32_t i = (ino - 1) % fs->inodes_per_group;

    uint8_t *gd = gd_ptr(fs, g);
    if (!gd)
        return;

    uint8_t *bm = blk_ptr(fs, gd_block(fs, gd, 1));
    if (!bm) {
        blk_put(fs, gd);
        return;
    }

    if (!bit_test(bm, i)) {
        blk_put(fs, bm);
        blk_put(fs, gd);
        return;
    }

    bit_clear(bm, i);
    gd_add16(gd, GD_FREE_INODES, +1);
    sb_add_free_inodes(fs, +1);
    if (isdir)
        gd_add16(gd, GD_USED_DIRS, -1);

    blk_put(fs, bm);
    blk_put(fs, gd);
}

/* ---- block mapping ---------------------------------------------------- */
/*
 * Read the block number out of a 4-byte slot, creating the block when asked.
 * Every level of the indirect tree -- and i_block[] itself -- is just such a
 * slot, so this one helper covers all of them.
 */
static uint32_t slot_get(ext2_fs_t *fs, uint8_t *slot, int alloc, uint32_t *added)
{
    uint32_t b = rd32(slot);
    if (b || !alloc)
        return b;

    b = balloc(fs);
    if (!b)
        return 0;

    wr32(slot, b);
    if (added)
        (*added)++;
    return b;
}

/*
 * EXT4 extent tree lookup, read-only.
 *
 * i_block[] no longer holds block numbers but an extent header: 12 bytes
 * (entries, depth, generation) followed by either a root index array
 * (depth > 0) or a leaf extent array (depth 0).  An extent covers up to
 * 2^15 contiguous filesystem blocks starting at ee_start_lo/high; holes
 * inside the tree's logical range read as zeroes exactly as ext2 holes
 * do.  Uninitialized extents (ee_len high bit) read as zeroes too.
 *
 * This deliberately does not write: creating extents means journalling
 * and checksum discipline this driver does not implement.  Volumes whose
 * files carry EXT4_EXTENTS_FL are read-only; ext2-indirect files on the
 * same volume keep full read-write (bmap handles those below).
 */
#define EXT4_EH_MAGIC    0xF30A
#define EXT4_EXT_MAX_LEN 0x8000u

/* Scan one extent-bearing node (the i_block[] root at depth 0, or a
 * cached leaf block) for the extent covering iblk.  Holes and
 * uninitialized extents read as 0. */
static uint32_t ext4_leaf_bmap(ext2_fs_t *fs, const uint8_t *eh, uint32_t iblk)
{
    (void)fs;
    uint16_t entries = rd16(eh + 2);
    for (uint16_t i = 0; i < entries; i++) {
        const uint8_t *ex   = eh + 12 + i * 12;
        uint32_t       lblk = rd32(ex);
        uint16_t       raw  = rd16(ex + 4);
        uint16_t       len  = raw & (EXT4_EXT_MAX_LEN - 1);
        uint64_t       phys = rd32(ex + 8) | ((uint64_t)rd16(ex + 12) << 32);

        if (iblk >= lblk && iblk < lblk + len) {
            if ((raw & EXT4_EXT_MAX_LEN) || !phys)
                return 0; /* hole / uninitialized */
            return (uint32_t)(phys + (iblk - lblk));
        }
    }
    return 0; /* beyond the last extent: hole */
}

/* Descend one index node to the child covering iblk.  *node is a borrow;
 * on return it points at the child (the caller's borrow has moved down a
 * level) or is NULL with the old borrow released.  Returns 0 on hole or
 * corruption, 1 when *node is now a leaf (its depth reads 0). */
static int ext4_descend(ext2_fs_t *fs, uint8_t **node, uint32_t iblk)
{
    uint16_t depth = rd16(*node + 6);
    while (depth > 0) {
        if (depth > 5)
            goto corrupt; /* loop guard on corrupt depth */

        uint16_t entries = rd16(*node + 2);
        uint64_t child   = 0;
        for (uint16_t i = 0; i < entries; i++) {
            uint8_t *ix = *node + 12 + i * 12;
            if (rd32(ix) <= iblk)
                child = rd32(ix + 8) | ((uint64_t)rd16(ix + 12) << 32);
            else
                break; /* sorted: past iblk's subtree */
        }
        if (!child)
            goto corrupt; /* hole before the first extent */

        uint8_t *next = blk_ptr(fs, child);
        blk_put(fs, *node);
        if (!next || rd16(next + 0) != EXT4_EH_MAGIC || rd16(next + 6) != depth - 1)
            goto corrupt; /* missing or inconsistent child */
        *node = next;
        depth = rd16(next + 6);
    }
    return 1; /* *node is a leaf, borrow held */

corrupt:
    if (*node) {
        blk_put(fs, *node);
        *node = NULL;
    }
    return 0;
}

static uint32_t ext4_bmap(ext2_fs_t *fs, uint8_t *ip, uint32_t iblk)
{
    if (rd16(ip + I_BLOCK) != EXT4_EH_MAGIC || rd16(ip + I_BLOCK + 2) == 0)
        return 0; /* empty / corrupt: read as hole */

    uint8_t *node    = ip; /* the root lives in the inode */
    int      is_root = 1;
    uint32_t r;

    if (rd16(node + 6) > 0) {
        if (!ext4_descend(fs, &node, iblk))
            return 0;
        is_root = 0;
    }

    r = ext4_leaf_bmap(fs, node, iblk);
    if (!is_root)
        blk_put(fs, node); /* root's borrow belongs to inode_ptr */
    return r;
}

/*
 * Translate a file-relative block index into an image block number.  With
 * `alloc` set, missing blocks (including the indirect blocks along the way)
 * are created; `added` accumulates how many, so the caller can keep i_blocks
 * truthful.
 */
uint32_t bmap(ext2_fs_t *fs, uint8_t *ip, uint32_t iblk, int alloc, uint32_t *added)
{
    /* An extents inode's i_block[] is a tree, not a pointer array; the
     * read path resolves through it, the write path refuses (extents are
     * read-only here).  alloc on such an inode would corrupt the tree. */
    if (fs->has_extents && (rd32(ip + I_FLAGS) & EXT4_EXTENTS_FL)) {
        if (alloc)
            return 0;
        return ext4_bmap(fs, ip, iblk);
    }

    uint32_t ppb = fs->block_size / 4; /* pointers per indirect block */

    if (iblk < EXT2_NDIR_BLOCKS)
        return slot_get(fs, ip + I_BLOCK + iblk * 4, alloc, added);
    iblk -= EXT2_NDIR_BLOCKS;

    /* single indirect */
    if (iblk < ppb) {
        uint32_t ind = slot_get(fs, ip + I_BLOCK + EXT2_IND_BLOCK * 4, alloc, added);
        uint8_t *p   = blk_ptr(fs, ind);
        if (!p)
            return 0;
        uint32_t b = slot_get(fs, p + iblk * 4, alloc, added);
        blk_put(fs, p);
        return b;
    }
    iblk -= ppb;

    /* double indirect */
    if (iblk < ppb * ppb) {
        uint32_t d = slot_get(fs, ip + I_BLOCK + EXT2_DIND_BLOCK * 4, alloc, added);
        uint8_t *p = blk_ptr(fs, d);
        if (!p)
            return 0;

        uint32_t ind = slot_get(fs, p + (iblk / ppb) * 4, alloc, added);
        uint8_t *q   = blk_ptr(fs, ind);
        blk_put(fs, p);
        if (!q)
            return 0;
        uint32_t b = slot_get(fs, q + (iblk % ppb) * 4, alloc, added);
        blk_put(fs, q);
        return b;
    }
    iblk -= ppb * ppb;

    /* triple indirect */
    if (ppb && iblk / ppb < ppb * ppb) {
        uint32_t t = slot_get(fs, ip + I_BLOCK + EXT2_TIND_BLOCK * 4, alloc, added);
        uint8_t *p = blk_ptr(fs, t);
        if (!p)
            return 0;

        uint32_t d = slot_get(fs, p + (iblk / (ppb * ppb)) * 4, alloc, added);
        uint8_t *q = blk_ptr(fs, d);
        blk_put(fs, p);
        if (!q)
            return 0;

        uint32_t ind = slot_get(fs, q + ((iblk / ppb) % ppb) * 4, alloc, added);
        uint8_t *r   = blk_ptr(fs, ind);
        blk_put(fs, q);
        if (!r)
            return 0;
        uint32_t b = slot_get(fs, r + (iblk % ppb) * 4, alloc, added);
        blk_put(fs, r);
        return b;
    }

    return 0;
}

/* Recursively release an indirect subtree.  level 0 is a plain data block. */
static void free_tree(ext2_fs_t *fs, uint32_t blk, int level)
{
    if (!blk)
        return;

    if (level > 0) {
        uint8_t *p = blk_ptr(fs, blk);
        if (p) {
            uint32_t ppb = fs->block_size / 4;
            for (uint32_t i = 0; i < ppb; i++)
                free_tree(fs, rd32(p + i * 4), level - 1);
            blk_put(fs, p);
        }
    }
    bfree(fs, blk);
}

/*
 * EXT4 extent-tree release.  An extent inode keeps its block map in a B-tree
 * rooted at i_block[]: a 12-byte header (magic/entries/max/depth/generation)
 * followed by either leaf extents (depth 0) or index entries (depth > 0).
 * A leaf extent is {logical, length, start_hi, start_lo}; an index entry is
 * {logical, leaf_lo, leaf_hi, unused} pointing to a child block.
 *
 * Freeing walks the whole tree: every data block named by a leaf goes back
 * through bfree() (which updates bitmap and SB/GD counters), and every index
 * block is released after its subtree.  Unwritten extents still own their
 * blocks, so the high len bit is masked off rather than treated as empty.
 * The root lives inside the inode (borrowed by inode_ptr), so only child
 * index blocks are passed to bfree(), never the root.
 */
static void ext4_free_node(ext2_fs_t *fs, const uint8_t *node, uint16_t depth)
{
    if (depth > 5)
        return; /* corrupt depth: bail out rather than free garbage */

    uint16_t entries = rd16(node + 2);
    for (uint16_t i = 0; i < entries; i++) {
        const uint8_t *e = node + 12 + i * 12;
        if (depth == 0) {
            uint32_t len  = rd16(e + 4) & (EXT4_EXT_MAX_LEN - 1);
            uint64_t phys = rd32(e + 8) | ((uint64_t)rd16(e + 6) << 32);
            if (!len || !phys)
                continue;
            for (uint32_t b = 0; b < len; b++) {
                uint64_t blk = phys + b;
                if (blk > 0xFFFFFFFFull)
                    break;
                bfree(fs, (uint32_t)blk);
            }
        } else {
            uint64_t child = rd32(e + 4) | ((uint64_t)rd16(e + 8) << 32);
            if (!child || child > 0xFFFFFFFFull)
                continue;
            uint8_t *p = blk_ptr(fs, (uint32_t)child);
            if (!p)
                continue;
            if (rd16(p) == EXT4_EH_MAGIC)
                ext4_free_node(fs, p, (uint16_t)(depth - 1));
            blk_put(fs, p);
            bfree(fs, (uint32_t)child); /* the index block itself */
        }
    }
}

/* Release an inode's entire extent tree, then clear its block map. */
static void ext4_free_all(ext2_fs_t *fs, uint8_t *ip)
{
    if (rd16(ip + I_BLOCK) != EXT4_EH_MAGIC || rd16(ip + I_BLOCK + 2) == 0)
        return;
    ext4_free_node(fs, ip + I_BLOCK, rd16(ip + I_BLOCK + 6));
    memset(ip + I_BLOCK, 0, EXT2_N_BLOCKS * 4);
    wr32(ip + I_BLOCKS, 0);
}

void inode_free_blocks(ext2_fs_t *fs, uint8_t *ip)
{
    /* extent inode 的 i_block[] 是 extent tree 的根节点，不是 15 个间接块
     * 指针，必须走专门的树遍历释放，否则会误释放 header 字节指向的块。 */
    if (fs->has_extents && (rd32(ip + I_FLAGS) & EXT4_EXTENTS_FL)) {
        ext4_free_all(fs, ip);
        return;
    }

    for (int i = 0; i < EXT2_NDIR_BLOCKS; i++)
        free_tree(fs, rd32(ip + I_BLOCK + i * 4), 0);

    free_tree(fs, rd32(ip + I_BLOCK + EXT2_IND_BLOCK * 4), 1);
    free_tree(fs, rd32(ip + I_BLOCK + EXT2_DIND_BLOCK * 4), 2);
    free_tree(fs, rd32(ip + I_BLOCK + EXT2_TIND_BLOCK * 4), 3);

    memset(ip + I_BLOCK, 0, EXT2_N_BLOCKS * 4);
    wr32(ip + I_BLOCKS, 0);
}

void inode_add_blocks(ext2_fs_t *fs, uint8_t *ip, uint32_t added)
{
    if (!added)
        return;

    /* i_blocks counts 512-byte sectors, not filesystem blocks. */
    uint32_t per = fs->block_size / 512;
    wr32(ip + I_BLOCKS, rd32(ip + I_BLOCKS) + added * per);
}

/* ---- mount ------------------------------------------------------------ */
/*
 * Validate the superblock and fill the geometry fields of `fs`.  `byte_cap`
 * is the size of the backing store in image mode (0 in disk mode, where the
 * volume size is blocks_count * block_size).  The superblock borrow is the
 * caller's to return.
 */
static int parse_sb(ext2_fs_t *fs, uint8_t *sb, uint64_t byte_cap)
{
    if (rd16(sb + SB_MAGIC) != EXT2_MAGIC)
        return 0;

    /*
     * 1, 2 or 4 KiB.  Linux never uses a block larger than a page on x86, and
     * a directory entry's rec_len is a uint16 -- a 64 KiB block could not even
     * hold one entry spanning it -- so anything bigger is refused.
     */
    uint32_t log = rd32(sb + SB_LOG_BLOCK_SIZE);
    if (log > 2)
        return 0;
    fs->block_size = 1024u << log;

    fs->inodes_count     = rd32(sb + SB_INODES_COUNT);
    fs->blocks_count     = rd32(sb + SB_BLOCKS_COUNT);
    fs->first_data_block = rd32(sb + SB_FIRST_DATA_BLOCK);
    fs->blocks_per_group = rd32(sb + SB_BLOCKS_PER_GROUP);
    fs->inodes_per_group = rd32(sb + SB_INODES_PER_GROUP);

    if (!fs->blocks_per_group || !fs->inodes_per_group || !fs->inodes_count || !fs->blocks_count)
        return 0;

    /*
     * Revision 0 predates the variable inode size and the reserved-inode
     * count, so those two fields are absent and take their historic values.
     */
    if (rd32(sb + SB_REV_LEVEL) == 0) {
        fs->inode_size = EXT2_GOOD_OLD_ISIZE;
        fs->first_ino  = 11;
    } else {
        fs->inode_size = rd16(sb + SB_INODE_SIZE);
        fs->first_ino  = rd32(sb + SB_FIRST_INO);
    }
    if (fs->inode_size < EXT2_GOOD_OLD_ISIZE || fs->inode_size > fs->block_size)
        return 0;
    if (fs->first_ino < 2)
        return 0;

    /*
     * Disk mode borrows one whole block per inode-table read, so an inode
     * may not straddle a block boundary.  Real mke2fs output always has an
     * inode size dividing the block size; refuse the rest on a block device.
     */
    if (fs->blkio.read && fs->block_size % fs->inode_size)
        return 0;

    /*
     * Incompatible features are exactly the ones we may not ignore.  We
     * understand FILETYPE plus the three ext4 bits that change how the
     * volume is laid out but not how its files are addressed: EXTENTS
     * (per-file, handled at inode level), 64BIT (handled by desc_size)
     * and FLEX_BG (only relocates bitmaps inside the group table).
     * Anything further -- meta_bg, journal-awaiting-recovery, verity,
     * casefold, inline data -- would be misread, and refusing is the only
     * safe answer.  Compatible and read-only-compatible bits
     * (has_journal, sparse_super, large_file, metadata_csum...) are
     * ignorable by definition and are ignored.
     */
    uint32_t incompat = rd32(sb + SB_FEATURE_INCOMPAT);
    uint32_t known    = (uint32_t)EXT2_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS |
                     EXT4_FEATURE_INCOMPAT_64BIT | EXT4_FEATURE_INCOMPAT_FLEX_BG;
    if (incompat & ~known)
        return 0;
    fs->has_filetype = (incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) ? 1 : 0;
    fs->has_extents  = (incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) ? 1 : 0;
    fs->has_64bit    = (incompat & EXT4_FEATURE_INCOMPAT_64BIT) ? 1 : 0;

    /*
     * metadata_csum 要求为 superblock、组描述符、inode 和目录块维护 CRC；
     * 我们既不计算也不校验。按 ext4 规则这类卷只能只读挂载，但当前 VFS
     * 没有只读卷标志，所以直接拒绝挂载，避免写入后留下 e2fsck 报错的
     * 镜像。等 checksum 实现落地后再放开。
     */
    if (rd32(sb + SB_FEATURE_ROCOMPAT) & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)
        return 0;

    /*
     * Group descriptor size: 32 bytes on ext2/3, and on a 64BIT volume
     * s_desc_size from byte 254 (64 for the high words).  Some ext4
     * makers leave the volume 64-bit-capable but set desc_size 0; treat
     * that as the 32-byte default rather than as corruption.
     */
    fs->desc_size = GD_SIZE;
    if (fs->has_64bit) {
        uint16_t ds = rd16(sb + SB_DESC_SIZE);
        if (ds == 64 || ds == 32)
            fs->desc_size = ds;
        else if (ds != 0)
            return 0;
    }

    /* Groups cover everything from the first data block onwards. */
    uint32_t span   = fs->blocks_count - fs->first_data_block;
    fs->group_count = (span + fs->blocks_per_group - 1) / fs->blocks_per_group;
    if (!fs->group_count)
        return 0;

    fs->gdt_off     = (fs->first_data_block + 1) * fs->block_size;
    fs->alloc_hint  = fs->first_data_block;
    fs->creator_uid = 0;
    fs->creator_gid = 0;

    if (!byte_cap)
        byte_cap = (uint64_t)fs->blocks_count * fs->block_size;
    if ((uint64_t)fs->gdt_off + (uint64_t)fs->group_count * fs->desc_size > byte_cap)
        return 0;

    return 1;
}

/* The root inode has to be there, and has to be a directory. */
static int root_ok(ext2_fs_t *fs)
{
    uint8_t *root = inode_ptr(fs, EXT2_ROOT_INO);
    if (!root)
        return 0;
    int ok = (rd16(root + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR;
    blk_put(fs, root);
    return ok;
}

int ext2_mount(ext2_fs_t *fs, uint8_t *img, uint32_t img_size)
{
    memset(fs, 0, sizeof(*fs));

    if (!img || img_size < EXT2_SUPER_OFF + 1024)
        return 0;

    fs->img      = img;
    fs->img_size = img_size;

    if (!parse_sb(fs, sb_ptr(fs), img_size))
        return 0;
    return root_ok(fs);
}

int ext2_is_bdev(const ext2_fs_t *fs)
{
    return fs->blkio.read != NULL;
}

/*
 * Mount a filesystem living on a block device.  `blkio` supplies whole-block
 * reads and writes with the block number as the unit; the callbacks must
 * return a negative errno on failure, and may transfer any aligned amount up
 * to block_size bytes.  The superblock lives at byte 1024, which on 1 KiB
 * block filesystems is the whole of block 1, so the raw device read below
 * fetches the first 4 KiB in one go and accepts anything that covers the
 * superblock.
 */
int ext2_mount_bdev(ext2_fs_t *fs, const ext2_blkio_t *blkio)
{
    memset(fs, 0, sizeof(*fs));

    if (!blkio || !blkio->read || !blkio->write)
        return 0;

    fs->blkio = *blkio;
    for (int i = 0; i < EXT2_CACHE_SLOTS; i++)
        fs->cache_blk[i] = 0xFFFFFFFFu;

    uint8_t sb_area[EXT2_MAX_BLOCK];
    if (blkio->read(blkio->ctx, 0, sb_area, sizeof(sb_area)) < EXT2_SUPER_OFF + 1024)
        return 0;

    if (!parse_sb(fs, sb_area + EXT2_SUPER_OFF, 0))
        return 0;
    return root_ok(fs);
}

/* ---- reading ---------------------------------------------------------- */
int ext2_is_dir(const ext2_dirent_t *ent)
{
    return ent && (ent->mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
}

/* Fill a dirent from an inode number plus the name we found it under. */
static void ent_fill(ext2_fs_t *fs, ext2_dirent_t *out, uint32_t ino, const char *name,
                     uint32_t name_len)
{
    memset(out, 0, sizeof(*out));
    out->ino = ino;

    uint32_t n = name_len;
    if (n > EXT2_NAME_MAX - 1)
        n = EXT2_NAME_MAX - 1;
    for (uint32_t i = 0; i < n; i++)
        out->name[i] = name[i];
    out->name[n] = 0;

    uint8_t *ip = inode_ptr(fs, ino);
    if (ip) {
        out->mode = rd16(ip + I_MODE);
        out->size = rd32(ip + I_SIZE);
        out->uid  = rd16(ip + I_UID);
        out->gid  = rd16(ip + I_GID);
        blk_put(fs, ip);
    }
}

/* ---- directory iteration ---------------------------------------------- */
void ext2_opendir(ext2_fs_t *fs, uint32_t ino, ext2_dir_t *dir)
{
    if (!ino)
        ino = EXT2_ROOT_INO;

    dir->fs   = fs;
    dir->ino  = ino;
    dir->off  = 0;
    dir->size = 0;

    uint8_t *ip = inode_ptr(fs, ino);
    if (ip) {
        if ((rd16(ip + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR)
            dir->size = rd32(ip + I_SIZE);
        blk_put(fs, ip);
    }
}

/* Pointer to the raw entry at byte offset `off` of directory `ip`.  The
 * result is a borrow the caller must blk_put(). */
static uint8_t *de_at(ext2_fs_t *fs, uint8_t *ip, uint32_t off)
{
    uint32_t blk = bmap(fs, ip, off / fs->block_size, 0, NULL);
    uint8_t *p   = blk_ptr(fs, blk);
    if (!p)
        return NULL;
    return p + (off % fs->block_size);
}

static int name_is_dot(const uint8_t *de)
{
    uint32_t len = de[DE_NAME_LEN];
    if (len == 1 && de[DE_NAME] == '.')
        return 1;
    if (len == 2 && de[DE_NAME] == '.' && de[DE_NAME + 1] == '.')
        return 1;
    return 0;
}

int ext2_readdir(ext2_dir_t *dir, ext2_dirent_t *out)
{
    if (!dir || !dir->fs || !dir->ino)
        return 0;

    ext2_fs_t *fs = dir->fs;
    uint8_t   *ip = inode_ptr(fs, dir->ino);
    if (!ip)
        return 0;

    while (dir->off + DE_MIN <= dir->size) {
        uint8_t *de = de_at(fs, ip, dir->off);
        if (!de) {
            blk_put(fs, ip);
            return 0;
        }

        uint32_t rec = rd16(de + DE_REC_LEN);
        /* rec_len is what carries us forward; a bad one would loop forever. */
        if (rec < DE_MIN || (rec & 3) || dir->off + rec > dir->size) {
            blk_put(fs, de);
            blk_put(fs, ip);
            return 0;
        }

        uint32_t ino  = rd32(de + DE_INODE);
        uint32_t nlen = de[DE_NAME_LEN];
        char     name[EXT2_NAME_MAX];
        if (nlen >= EXT2_NAME_MAX)
            nlen = EXT2_NAME_MAX - 1;
        memcpy(name, de + DE_NAME, nlen);
        name[nlen] = '\0';
        dir->off += rec;

        /* inode 0 marks a hole left by a deletion; "." and ".." are noise
         * for our callers, who all want the contents rather than the links. */
        if (ino && !name_is_dot(de)) {
            blk_put(fs, de);
            ent_fill(fs, out, ino, name, nlen);
            blk_put(fs, ip);
            return 1;
        }
        blk_put(fs, de);
    }
    blk_put(fs, ip);
    return 0;
}

/* The inode a directory's ".." entry points at.  getdents64 has to emit ".."
 * (with the parent inode number) even though ext2_readdir skips it, so this
 * walks the raw directory blocks the same way dir_find does but looks for the
 * ".." name specifically.  The root directory's parent is itself. */
uint32_t ext2_parent_ino(ext2_fs_t *fs, uint32_t ino)
{
    if (ino == EXT2_ROOT_INO || !ino)
        return EXT2_ROOT_INO;

    uint8_t *ip = inode_ptr(fs, ino);
    if (!ip)
        return 0;
    if ((rd16(ip + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, ip);
        return 0;
    }

    uint32_t size = rd32(ip + I_SIZE);
    uint32_t off  = 0;
    while (off + DE_MIN <= size) {
        uint8_t *de = de_at(fs, ip, off);
        if (!de) {
            blk_put(fs, ip);
            return 0;
        }

        uint32_t rec = rd16(de + DE_REC_LEN);
        if (rec < DE_MIN || (rec & 3) || off + rec > size) {
            blk_put(fs, de);
            blk_put(fs, ip);
            return 0;
        }

        uint32_t ino2 = rd32(de + DE_INODE);
        if (de[DE_NAME_LEN] == 2 && de[DE_NAME] == '.' && de[DE_NAME + 1] == '.' && ino2) {
            blk_put(fs, de);
            blk_put(fs, ip);
            return ino2;
        }

        off += rec;
        blk_put(fs, de);
    }
    blk_put(fs, ip);
    return 0;
}

/* ---- name lookup ------------------------------------------------------ */
static uint32_t comp_len(const char *p)
{
    uint32_t n = 0;
    while (p[n] && p[n] != '/')
        n++;
    return n;
}

/* Find `name` (length `len`) in directory `dino`.  Returns the inode, or 0. */
static uint32_t dir_find(ext2_fs_t *fs, uint32_t dino, const char *name, uint32_t len)
{
    uint8_t *ip = inode_ptr(fs, dino);
    if (!ip)
        return 0;
    if ((rd16(ip + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, ip);
        return 0;
    }

    uint32_t size = rd32(ip + I_SIZE);
    uint32_t off  = 0;

    while (off + DE_MIN <= size) {
        uint8_t *de = de_at(fs, ip, off);
        if (!de) {
            blk_put(fs, ip);
            return 0;
        }

        uint32_t rec = rd16(de + DE_REC_LEN);
        if (rec < DE_MIN || (rec & 3) || off + rec > size) {
            blk_put(fs, de);
            blk_put(fs, ip);
            return 0;
        }

        uint32_t ino = rd32(de + DE_INODE);
        if (ino && de[DE_NAME_LEN] == len && memcmp(de + DE_NAME, name, len) == 0) {
            blk_put(fs, de);
            blk_put(fs, ip);
            return ino;
        }

        off += rec;
        blk_put(fs, de);
    }
    blk_put(fs, ip);
    return 0;
}

/* ---- symbolic links --------------------------------------------------- */
#define SYMLINK_MAX 4096 /* longest target we will store or follow */
#define PW_MAXCOMP  64   /* longest path, in components */
#define PW_LOOP     8    /* max symlink expansions per lookup */

/*
 * Read a symlink's target into buf (cap bytes).  Returns the length, or a
 * negative EXT2_* code.  The target lives in an ordinary data block written by
 * ext2_symlink via ext2_write, so ext2_read fetches it.
 */
static int read_symlink_target(ext2_fs_t *fs, uint32_t ino, char *buf, uint32_t cap)
{
    uint8_t *ip = inode_ptr(fs, ino);
    if (!ip)
        return EXT2_EINVAL;
    if ((rd16(ip + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFLNK) {
        blk_put(fs, ip);
        return EXT2_EINVAL;
    }

    uint32_t size = rd32(ip + I_SIZE);
    uint32_t n    = size < cap ? size : cap - 1;

    /* Fast symlink: a target short enough to live in the inode's own
     * i_block[15] area, which is exactly how mke2fs lays down every link in
     * this initrd.  Reading it through bmap() would take the first four
     * bytes of the target string for a block number and return garbage, so
     * the inline copy must come first.  Linux uses the same size bound. */
    if (size <= 60) {
        memcpy(buf, ip + I_BLOCK, n);
        buf[n] = '\0';
        blk_put(fs, ip);
        return (int)n;
    }

    ext2_dirent_t ent;
    ent.ino  = ino;
    ent.size = size;
    ent.mode = rd16(ip + I_MODE);
    blk_put(fs, ip);

    uint32_t got = ext2_read(fs, &ent, 0, buf, n);
    buf[got]     = '\0';
    return (int)got;
}

/*
 * Walk an absolute path to its final component, following symlinks along the
 * way.  The caller hands over a *mutable* copy of the path: when a symlink is
 * expanded we splice its target into the component list and re-walk.  `follow`
 * controls whether a symlink at the very end is itself returned (0, for
 * lstat/readlink/unlink) or resolved through to its target (1, for open/stat).
 *
 * On success `parent_out`/`leaf_out` describe the *literal* final name (so a
 * creator/unlinker can place or remove it), and the return value is the
 * resolved inode (the target's, when the final symlink was followed).
 */
static uint32_t path_walk(ext2_fs_t *fs, char *path, int follow, uint32_t *parent_out,
                          char *leaf_buf, uint32_t *leaf_len_out)
{
    if (!path || path[0] != '/')
        return 0;

    char comp[PW_MAXCOMP][EXT2_NAME_MAX];
    int  ncomp = 0;

    { /* split the path into components, skipping empty runs of slashes */
        const char *p = path;
        while (*p) {
            while (*p == '/')
                p++;
            if (!*p)
                break;
            if (ncomp >= PW_MAXCOMP)
                return 0;
            uint32_t l = 0;
            while (*p && *p != '/') {
                if (l < EXT2_NAME_MAX - 1)
                    comp[ncomp][l++] = *p;
                p++;
            }
            comp[ncomp][l] = '\0';
            ncomp++;
        }
    }

    if (ncomp == 0) { /* "/" resolves to the root itself */
        if (parent_out)
            *parent_out = EXT2_ROOT_INO;
        if (leaf_buf)
            leaf_buf[0] = '\0';
        if (leaf_len_out)
            *leaf_len_out = 0;
        return EXT2_ROOT_INO;
    }

    uint32_t cwd    = EXT2_ROOT_INO;
    uint32_t cur    = EXT2_ROOT_INO;
    uint32_t parent = cwd;

    for (int i = 0; i < ncomp; i++) {
        uint32_t ino = dir_find(fs, cwd, comp[i], (uint32_t)strlen(comp[i]));
        if (!ino) {
            if (i != ncomp - 1)
                return 0; /* a missing intermediate name */
            parent = cwd;
            cur    = 0; /* the final name does not exist */
            goto found;
        }

        uint8_t *ip = inode_ptr(fs, ino);
        if (!ip)
            return 0;
        uint16_t mt = rd16(ip + I_MODE) & EXT2_S_IFMT;

        if (mt == EXT2_S_IFLNK) {
            if (i == ncomp - 1 && !follow) {
                parent = cwd; /* the symlink name itself */
                cur    = ino;
                blk_put(fs, ip);
                goto found;
            }
            /* Expand the target into the component list and re-walk. */
            if (i >= PW_LOOP) {
                blk_put(fs, ip);
                return 0; /* too many nested symlinks */
            }
            /* SYMLINK_MAX plus two component tables no longer fit on a
             * 32 KiB kernel stack beside comp[]: take them from the heap,
             * in one block so the exits here need a single kfree. */
            char *tgt_scratch = kmalloc(SYMLINK_MAX + 2 * PW_MAXCOMP * EXT2_NAME_MAX);
            if (!tgt_scratch) {
                blk_put(fs, ip);
                return 0;
            }
            char *target = tgt_scratch;
            char(*tcomp)[EXT2_NAME_MAX] =
                (char(*)[EXT2_NAME_MAX])(void *)(tgt_scratch + SYMLINK_MAX);
            char(*save)[EXT2_NAME_MAX] = (char(*)[EXT2_NAME_MAX])(
                void *)(tgt_scratch + SYMLINK_MAX + PW_MAXCOMP * EXT2_NAME_MAX);
            int tlen = read_symlink_target(fs, ino, target, SYMLINK_MAX);
            blk_put(fs, ip);
            if (tlen < 0) {
                kfree(tgt_scratch);
                return 0;
            }

            int nt = 0;
            {
                const char *p = target;
                while (*p) {
                    while (*p == '/')
                        p++;
                    if (!*p)
                        break;
                    if (nt >= PW_MAXCOMP) {
                        kfree(tgt_scratch);
                        return 0;
                    }
                    uint32_t l = 0;
                    while (*p && *p != '/') {
                        if (l < EXT2_NAME_MAX - 1)
                            tcomp[nt][l++] = *p;
                        p++;
                    }
                    tcomp[nt][l] = '\0';
                    nt++;
                }
            }

            /* Rebuild the component list with the symlink spliced in.
             * A relative target keeps the components before the symlink
             * (save[0..i-1]) and after it (save[i+1..]); an absolute target
             * is a complete path of its own and must DISCARD everything
             * before the symlink, or we would end up with e.g.
             * "/a/b" -> "/c" walking as "/a/c". */
            int is_abs = (target[0] == '/');
            memcpy(save, comp, PW_MAXCOMP * EXT2_NAME_MAX);
            int sn = ncomp, k = 0;
            if (!is_abs)
                for (int j = 0; j < i; j++) {
                    strncpy(comp[k], save[j], EXT2_NAME_MAX - 1);
                    comp[k][EXT2_NAME_MAX - 1] = '\0';
                    k++;
                }
            for (int j = 0; j < nt; j++) {
                strncpy(comp[k], tcomp[j], EXT2_NAME_MAX - 1);
                comp[k][EXT2_NAME_MAX - 1] = '\0';
                k++;
            }
            if (!is_abs)
                for (int j = i + 1; j < sn; j++) {
                    strncpy(comp[k], save[j], EXT2_NAME_MAX - 1);
                    comp[k][EXT2_NAME_MAX - 1] = '\0';
                    k++;
                }
            ncomp = k;

            if (is_abs) { /* absolute: restart from root */
                cwd = EXT2_ROOT_INO;
                i   = -1;
            } else { /* relative: continue in cwd */
                i = i - 1;
            }
            kfree(tgt_scratch);
            continue;
        }

        if (mt == EXT2_S_IFDIR) {
            parent = cwd;
            cwd    = ino;
            cur    = ino;
        } else {
            if (i != ncomp - 1) {
                blk_put(fs, ip);
                return 0; /* a non-directory mid-path */
            }
            parent = cwd;
            cur    = ino;
            blk_put(fs, ip);
            goto found;
        }
        blk_put(fs, ip);
    }

found:
    if (parent_out)
        *parent_out = parent;
    if (leaf_buf) {
        strncpy(leaf_buf, comp[ncomp - 1], EXT2_NAME_MAX - 1);
        leaf_buf[EXT2_NAME_MAX - 1] = '\0';
    }
    if (leaf_len_out)
        *leaf_len_out = (uint32_t)strlen(comp[ncomp - 1]);
    return cur;
}

int ext2_lookup_ex(ext2_fs_t *fs, const char *path, ext2_dirent_t *out, int follow_final,
                   uint32_t *parent_out)
{
    if (!fs || !path || path[0] != '/')
        return 0;

    /* path_walk mutates its argument (it splices symlink targets in), so we
     * hand it a private copy rather than the caller's string. */
    char pb[SYMLINK_MAX];
    strncpy(pb, path, sizeof pb - 1);
    pb[sizeof pb - 1] = '\0';

    char     leaf[EXT2_NAME_MAX];
    uint32_t leaf_len = 0;
    uint32_t ino      = path_walk(fs, pb, follow_final, parent_out, leaf, &leaf_len);

    if (!ino)
        return 0;

    if (out) {
        if (leaf_len)
            ent_fill(fs, out, ino, leaf, leaf_len);
        else
            ent_fill(fs, out, ino, "/", 1); /* the root itself */
    }
    return 1;
}

int ext2_lookup(ext2_fs_t *fs, const char *path, ext2_dirent_t *out, int follow_final)
{
    return ext2_lookup_ex(fs, path, out, follow_final, NULL);
}

/* ---- persistent inode objects (tree links) ------------------------------ */
ext2_node_t *ext2_node_get(ext2_fs_t *fs, uint32_t ino, uint32_t parent_ino, const char *name)
{
    if (!fs || !ino)
        return NULL;

    uint32_t h = ino & (EXT2_NODE_HASH - 1);
    for (ext2_node_t *n = fs->node_hash[h]; n; n = n->hash_next)
        if (n->ino == ino) {
            /* 刷新 inode 快照：节点首次登记后元数据可能已变（chmod/chown/
             * truncate），更重要的是已删除的 inode 号会被复用；例如 mkdir()
             * 复用了刚释放的普通文件 inode 时，旧缓存里的 mode 会让 stat()
             * 把新目录报成 S_IFREG（XDG 初始化就会把它当文件处理）。每次
             * 命中都重读 inode；带叶名时同步更新名字，避免沿用旧文件名。 */
            if (name && name[0] && !(name[0] == '/' && name[1] == 0)) {
                ent_fill(fs, &n->ent, ino, name, (uint32_t)strlen(name));
            } else {
                char keep[EXT2_NAME_MAX];
                memcpy(keep, n->ent.name, sizeof keep);
                keep[sizeof keep - 1] = 0;
                ent_fill(fs, &n->ent, ino, keep, (uint32_t)strlen(keep));
            }
            n->is_dir = ext2_is_dir(&n->ent);

            /* ext2_tree_invalidate() drops parent on every non-root node so
             * the tree can be rebuilt after a mutation.  A node reached again
             * through a lookup must get its parent link restored here,
             * otherwise it stays unparented and its directory's
             * ensure_children() skips it (c->parent != dir), leaving entries
             * like /bin permanently missing from the rebuilt child list. */
            if (ino != EXT2_ROOT_INO && !n->parent) {
                uint32_t pin = parent_ino;
                if (n->is_dir) {
                    uint32_t real = ext2_parent_ino(fs, ino);
                    if (real)
                        pin = real;
                }
                /* Attach only to a parent that is already interned: recursing
                 * into ext2_node_get() from inside this hit can loop forever
                 * on mutually unparented nodes after an invalidate.  If the
                 * parent is not interned yet, ensure_children() adopts this
                 * node when the parent is rebuilt. */
                if (pin && pin != ino) {
                    uint32_t ph = pin & (EXT2_NODE_HASH - 1);
                    for (ext2_node_t *p = fs->node_hash[ph]; p; p = p->hash_next)
                        if (p->ino == pin) {
                            n->parent = p;
                            break;
                        }
                }
            }
            return n; /* already interned:保持稳定身份 */
        }

    ext2_node_t *n = kmalloc(sizeof(*n));
    if (!n)
        return NULL;
    memset(n, 0, sizeof(*n));
    n->ino = ino;
    n->fs  = fs;
    ent_fill(fs, &n->ent, ino, name ? name : "/", name ? (uint32_t)strlen(name) : 1u);
    n->is_dir = ext2_is_dir(&n->ent);

    /* Publish before recursing so a malformed ".." cycle terminates. */
    n->hash_next      = fs->node_hash[h];
    fs->node_hash[h]  = n;

    if (ino == EXT2_ROOT_INO) {
        n->parent = n; /* the root is its own parent, as on disk */
    } else {
        uint32_t pin = parent_ino;
        if (n->is_dir) {
            uint32_t real = ext2_parent_ino(fs, ino);
            if (real)
                pin = real;
        }
        if (pin && pin != ino)
            n->parent = ext2_node_get(fs, pin, 0, NULL);
    }
    return n;
}

/* Build one level of children on demand.  Children are interned but their own
 * children are left for a later call, so a single resolve cannot walk the
 * whole volume. */
void ext2_node_ensure_children(ext2_node_t *dir)
{
    if (!dir || !dir->is_dir || dir->children)
        return;

    ext2_dir_t    d;
    ext2_dirent_t e;
    ext2_fs_t    *fs = dir->fs;
    ext2_opendir(fs, dir->ino, &d);
    while (ext2_readdir(&d, &e)) {
        ext2_node_t *c = ext2_node_get(fs, e.ino, dir->ino, e.name);
        if (c && c != dir && !c->parent)
            c->parent = dir; /* re-adopt a node orphaned by invalidate */
        if (!c || c == dir || c->parent != dir)
            continue; /* already claimed by another (hard-link) parent */
        /* 同一目录里可能有多个硬链接指向同一个 inode（例如 git 的众多
         * 子命令）：它们共享同一个 ext2_node，不能再把它挂进 children，
         * 否则尾指针会指向它自己形成环，后续遍历永远出不来。 */
        ext2_node_t **pp = &dir->children;
        while (*pp && *pp != c)
            pp = &(*pp)->sibling;
        if (!*pp)
            *pp = c;
    }
}

void ext2_tree_invalidate(ext2_fs_t *fs)
{
    if (!fs)
        return;
    for (uint32_t h = 0; h < EXT2_NODE_HASH; h++)
        for (ext2_node_t *n = fs->node_hash[h]; n; n = n->hash_next) {
            n->children = NULL;
            n->sibling  = NULL;
            if (n->ino != EXT2_ROOT_INO)
                n->parent = NULL;
        }
}

/* ---- inode metadata (file/metadata ops live in file.c) ---------------- */
void ext2_set_creator(ext2_fs_t *fs, uint32_t uid, uint32_t gid)
{
    if (!fs)
        return;
    fs->creator_uid = uid;
    fs->creator_gid = gid;
}

/* ---- directory mutation ----------------------------------------------- */
/* Fill in an entry's inode, name and type.  rec_len belongs to the caller,
 * who is the only one who knows how much room the slot really spans. */
static void put_entry(ext2_fs_t *fs, uint8_t *de, uint32_t ino, const char *name, uint32_t len,
                      uint8_t ft)
{
    wr32(de + DE_INODE, ino);
    de[DE_NAME_LEN]  = (uint8_t)len;
    de[DE_FILE_TYPE] = fs->has_filetype ? ft : 0;
    memcpy(de + DE_NAME, name, len);
}

/* Map an inode mode to a directory-entry file_type byte. */
static uint8_t mode_to_ft(uint16_t mode)
{
    switch (mode & EXT2_S_IFMT) {
    case EXT2_S_IFDIR:
        return EXT2_FT_DIR;
    case EXT2_S_IFLNK:
        return EXT2_FT_SYMLINK;
    default:
        return EXT2_FT_REG;
    }
}

/* Space an entry with this name actually occupies, rounded as ext2 requires. */
static uint32_t ent_need(uint32_t name_len)
{
    return (DE_MIN + name_len + 3) & ~3u;
}

/*
 * Link `name` to `ino` inside directory `dino`.
 *
 * ext2 has no free list for directory entries: the slack at the end of each
 * entry's rec_len *is* the free space.  So adding a name means finding an
 * entry whose rec_len is bigger than the entry needs, shrinking it to its
 * true size, and building the new entry in the remainder.
 */
static int dir_add(ext2_fs_t *fs, uint32_t dino, const char *name, uint32_t len, uint32_t ino,
                   uint16_t child_mode)
{
    if (!len || len > 255)
        return EXT2_EINVAL;

    uint8_t *dp = inode_ptr(fs, dino);
    if (!dp)
        return EXT2_ENOENT;
    if ((rd16(dp + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, dp);
        return EXT2_ENOTDIR;
    }

    uint8_t ft = mode_to_ft(child_mode);

    uint32_t need = ent_need(len);
    uint32_t size = rd32(dp + I_SIZE);
    uint32_t off  = 0;

    while (off + DE_MIN <= size) {
        uint8_t *de = de_at(fs, dp, off);
        if (!de)
            break;

        uint32_t rec = rd16(de + DE_REC_LEN);
        if (rec < DE_MIN || (rec & 3) || off + rec > size)
            break;

        uint32_t cur  = rd32(de + DE_INODE);
        uint32_t used = cur ? ent_need(de[DE_NAME_LEN]) : 0;

        if (rec - used >= need) {
            uint8_t *slot = de;
            if (used) { /* split the live entry */
                wr16(de + DE_REC_LEN, (uint16_t)used);
                slot = de + used;
                wr16(slot + DE_REC_LEN, (uint16_t)(rec - used));
            }
            put_entry(fs, slot, ino, name, len, ft);
            blk_put(fs, de);
            blk_put(fs, dp);
            return EXT2_OK;
        }
        off += rec;
        blk_put(fs, de);
    }

    /* Every block is packed: give the directory one more. */
    uint32_t added = 0;
    uint32_t blk   = bmap(fs, dp, size / fs->block_size, 1, &added);
    uint8_t *b     = blk ? blk_ptr(fs, blk) : NULL;
    if (!b) {
        blk_put(fs, dp);
        return EXT2_ENOSPC;
    }

    inode_add_blocks(fs, dp, added);
    memset(b, 0, fs->block_size);
    wr16(b + DE_REC_LEN, (uint16_t)fs->block_size);
    put_entry(fs, b, ino, name, len, ft);
    wr32(dp + I_SIZE, size + fs->block_size);
    blk_put(fs, b);
    blk_put(fs, dp);
    return EXT2_OK;
}

/*
 * Unlink a name.  The entry is not erased -- it is swallowed by its
 * predecessor's rec_len, which is how ext2 turns it back into free space.
 * An entry that begins a block has no predecessor to merge with, so it is
 * merely marked unused by zeroing its inode number.
 */
static int dir_remove(ext2_fs_t *fs, uint32_t dino, const char *name, uint32_t len)
{
    uint8_t *dp = inode_ptr(fs, dino);
    if (!dp)
        return EXT2_ENOENT;
    if ((rd16(dp + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, dp);
        return EXT2_ENOTDIR;
    }

    uint32_t size      = rd32(dp + I_SIZE);
    uint32_t off       = 0;
    uint32_t prev_off  = 0;
    int      have_prev = 0;

    while (off + DE_MIN <= size) {
        uint8_t *de = de_at(fs, dp, off);
        if (!de)
            break;

        uint32_t rec = rd16(de + DE_REC_LEN);
        if (rec < DE_MIN || (rec & 3) || off + rec > size)
            break;

        if (rd32(de + DE_INODE) && de[DE_NAME_LEN] == len && memcmp(de + DE_NAME, name, len) == 0) {
            int same_block = have_prev && (prev_off / fs->block_size) == (off / fs->block_size);
            if (same_block) {
                uint8_t *pd = de_at(fs, dp, prev_off);
                if (pd) {
                    wr16(pd + DE_REC_LEN, (uint16_t)(rd16(pd + DE_REC_LEN) + rec));
                    blk_put(fs, pd);
                }
            } else {
                wr32(de + DE_INODE, 0);
            }
            blk_put(fs, de);
            blk_put(fs, dp);
            return EXT2_OK;
        }

        prev_off  = off;
        have_prev = 1;
        off += rec;
        blk_put(fs, de);
    }
    blk_put(fs, dp);
    return EXT2_ENOENT;
}

/* readdir already hides "." and "..", so an empty directory yields nothing. */
static int dir_is_empty(ext2_fs_t *fs, uint32_t dino)
{
    ext2_dir_t    d;
    ext2_dirent_t e;

    ext2_opendir(fs, dino, &d);
    return ext2_readdir(&d, &e) ? 0 : 1;
}

/* ---- create / unlink -------------------------------------------------- */
int ext2_create(ext2_fs_t *fs, const char *path, int isdir, ext2_dirent_t *out)
{
    if (!fs || !path || path[0] != '/')
        return EXT2_EINVAL;

    uint32_t parent = 0;
    char     leaf[EXT2_NAME_MAX];
    uint32_t leaf_len = 0;

    char pb[SYMLINK_MAX];
    strncpy(pb, path, sizeof pb - 1);
    pb[sizeof pb - 1] = '\0';

    if (path_walk(fs, pb, 0, &parent, leaf, &leaf_len))
        return EXT2_EEXIST;
    if (!parent)
        return EXT2_ENOENT; /* a directory along the way is missing */
    if (!leaf_len || leaf_len > 255)
        return EXT2_EINVAL;

    uint8_t *pp = inode_ptr(fs, parent);
    if (!pp)
        return EXT2_ENOENT;
    if ((rd16(pp + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, pp);
        return EXT2_ENOTDIR;
    }

    uint32_t ino = ialloc(fs, isdir);
    if (!ino) {
        blk_put(fs, pp);
        return EXT2_ENOSPC;
    }

    uint8_t *ip = inode_ptr(fs, ino);
    if (!ip) {
        ifree(fs, ino, isdir);
        blk_put(fs, pp);
        return EXT2_EINVAL;
    }

    memset(ip, 0, fs->inode_size);
    wr16(ip + I_MODE, (uint16_t)(isdir ? (EXT2_S_IFDIR | 0755) : (EXT2_S_IFREG | 0644)));
    wr16(ip + I_UID, (uint16_t)fs->creator_uid);
    wr16(ip + I_GID, (uint16_t)fs->creator_gid);
    wr16(ip + I_LINKS, (uint16_t)(isdir ? 2 : 1)); /* a dir links to itself */

    uint32_t now = fs_now(fs);
    wr32(ip + I_ATIME, now);
    wr32(ip + I_CTIME, now);
    wr32(ip + I_MTIME, now);

    if (isdir) {
        uint32_t added = 0;
        uint32_t blk   = bmap(fs, ip, 0, 1, &added);
        uint8_t *b     = blk ? blk_ptr(fs, blk) : NULL;
        if (!b) {
            inode_free_blocks(fs, ip);
            ifree(fs, ino, 1);
            blk_put(fs, ip);
            blk_put(fs, pp);
            return EXT2_ENOSPC;
        }

        inode_add_blocks(fs, ip, added);
        memset(b, 0, fs->block_size);

        /* "." takes the minimum 12 bytes; ".." spans the rest of the block. */
        wr16(b + DE_REC_LEN, 12);
        put_entry(fs, b, ino, ".", 1, 1);

        uint8_t *dd = b + 12;
        wr16(dd + DE_REC_LEN, (uint16_t)(fs->block_size - 12));
        put_entry(fs, dd, parent, "..", 2, 1);

        wr32(ip + I_SIZE, fs->block_size);
        blk_put(fs, b);
    }

    int r = dir_add(fs, parent, leaf, leaf_len, ino,
                    isdir ? (EXT2_S_IFDIR | 0755) : (EXT2_S_IFREG | 0644));
    if (r != EXT2_OK) {
        inode_free_blocks(fs, ip);
        ifree(fs, ino, isdir);
        blk_put(fs, ip);
        blk_put(fs, pp);
        return r;
    }

    /* The new directory's ".." is a second link to the parent. */
    if (isdir)
        wr16(pp + I_LINKS, (uint16_t)(rd16(pp + I_LINKS) + 1));
    blk_put(fs, pp);
    blk_put(fs, ip);

    if (out)
        ent_fill(fs, out, ino, leaf, leaf_len);
    ext2_tree_invalidate(fs); /* children of `parent` changed */
    return EXT2_OK;
}

int ext2_unlink(ext2_fs_t *fs, const char *path)
{
    if (!fs || !path || path[0] != '/')
        return EXT2_EINVAL;

    uint32_t parent = 0;
    char     leaf[EXT2_NAME_MAX];
    uint32_t leaf_len = 0;

    char pb[SYMLINK_MAX];
    strncpy(pb, path, sizeof pb - 1);
    pb[sizeof pb - 1] = '\0';

    uint32_t ino = path_walk(fs, pb, 0, &parent, leaf, &leaf_len);

    if (!ino)
        return EXT2_ENOENT;
    if (!leaf_len || ino == EXT2_ROOT_INO)
        return EXT2_EINVAL; /* "/" is not something we may remove */

    uint8_t *ip = inode_ptr(fs, ino);
    if (!ip)
        return EXT2_ENOENT;

    int isdir = (rd16(ip + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (isdir && !dir_is_empty(fs, ino)) {
        blk_put(fs, ip);
        return EXT2_ENOTEMPTY;
    }

    int r = dir_remove(fs, parent, leaf, leaf_len);
    if (r != EXT2_OK) {
        blk_put(fs, ip);
        return r;
    }

    if (isdir) {
        /* Losing the child costs the parent the link its ".." held. */
        uint8_t *pp = inode_ptr(fs, parent);
        if (pp) {
            if (rd16(pp + I_LINKS) > 1)
                wr16(pp + I_LINKS, (uint16_t)(rd16(pp + I_LINKS) - 1));
            blk_put(fs, pp);
        }
        wr16(ip + I_LINKS, 0);
    } else {
        uint16_t links = rd16(ip + I_LINKS);
        if (links > 0)
            wr16(ip + I_LINKS, (uint16_t)(--links));
        if (links) {
            blk_put(fs, ip);
            ext2_tree_invalidate(fs);
            return EXT2_OK; /* another name still refers to it */
        }
    }

    inode_free_blocks(fs, ip);
    wr32(ip + I_SIZE, 0);
    wr32(ip + I_DTIME, fs_now(fs)); /* a non-zero dtime means "deleted" */
    ifree(fs, ino, isdir);
    blk_put(fs, ip);
    ext2_tree_invalidate(fs);
    return EXT2_OK;
}

/* ---- symlinks ---------------------------------------------------------- */
int ext2_symlink(ext2_fs_t *fs, const char *target, const char *path)
{
    if (!fs || !target || !path || path[0] != '/')
        return EXT2_EINVAL;
    if (strlen(target) == 0 || strlen(target) >= SYMLINK_MAX)
        return EXT2_EINVAL;

    char pb[SYMLINK_MAX];
    strncpy(pb, path, sizeof pb - 1);
    pb[sizeof pb - 1] = '\0';

    uint32_t parent = 0;
    char     leaf[EXT2_NAME_MAX];
    uint32_t leaf_len = 0;
    if (path_walk(fs, pb, 0, &parent, leaf, &leaf_len))
        return EXT2_EEXIST; /* the name already exists */
    if (!parent)
        return EXT2_ENOENT;
    if (!leaf_len || leaf_len > 255)
        return EXT2_EINVAL;

    uint8_t *pp = inode_ptr(fs, parent);
    if (!pp)
        return EXT2_ENOENT;
    if ((rd16(pp + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, pp);
        return EXT2_ENOTDIR;
    }

    uint32_t ino = ialloc(fs, 0);
    if (!ino) {
        blk_put(fs, pp);
        return EXT2_ENOSPC;
    }

    uint8_t *ip = inode_ptr(fs, ino);
    if (!ip) {
        ifree(fs, ino, 0);
        blk_put(fs, pp);
        return EXT2_EINVAL;
    }

    memset(ip, 0, fs->inode_size);
    wr16(ip + I_MODE, (uint16_t)(EXT2_S_IFLNK | 0777));
    wr16(ip + I_UID, (uint16_t)fs->creator_uid);
    wr16(ip + I_GID, (uint16_t)fs->creator_gid);
    wr16(ip + I_LINKS, 1);
    uint32_t now = fs_now(fs);
    wr32(ip + I_ATIME, now);
    wr32(ip + I_CTIME, now);
    wr32(ip + I_MTIME, now);
    blk_put(fs, ip);

    /* The target is stored in an ordinary data block via ext2_write, which
     * keeps i_size and i_blocks honest. */
    ext2_dirent_t ent;
    ent.ino  = ino;
    ent.size = 0;
    ent.mode = (uint16_t)(EXT2_S_IFLNK | 0777);
    strncpy(ent.name, leaf, EXT2_NAME_MAX - 1);
    ent.name[EXT2_NAME_MAX - 1] = '\0';

    uint32_t tlen = (uint32_t)strlen(target);
    uint32_t done = ext2_write(fs, &ent, 0, target, tlen);
    if (done != tlen) {
        ip = inode_ptr(fs, ino);
        if (ip) {
            inode_free_blocks(fs, ip);
            blk_put(fs, ip);
        }
        ifree(fs, ino, 0);
        blk_put(fs, pp);
        return EXT2_ENOSPC;
    }

    ip = inode_ptr(fs, ino);
    if (ip) {
        wr32(ip + I_SIZE, tlen);
        blk_put(fs, ip);
    }

    int r = dir_add(fs, parent, leaf, leaf_len, ino, (uint16_t)(EXT2_S_IFLNK | 0777));
    if (r != EXT2_OK) {
        ip = inode_ptr(fs, ino);
        if (ip) {
            inode_free_blocks(fs, ip);
            blk_put(fs, ip);
        }
        ifree(fs, ino, 0);
        blk_put(fs, pp);
        return r;
    }
    blk_put(fs, pp);
    ext2_tree_invalidate(fs);
    return EXT2_OK;
}

/* ---- hard links -------------------------------------------------------- */
int ext2_link(ext2_fs_t *fs, const char *oldpath, const char *newpath)
{
    if (!fs || !oldpath || !newpath || oldpath[0] != '/' || newpath[0] != '/')
        return EXT2_EINVAL;

    /* Resolve the source inode (no final symlink follow: link(2) links the
     * symlink itself, not its target). */
    ext2_dirent_t src;
    if (!ext2_lookup(fs, oldpath, &src, 0))
        return EXT2_ENOENT;
    if ((src.mode & EXT2_S_IFMT) == EXT2_S_IFDIR)
        return EXT2_EISDIR; /* hard links to dirs are not allowed */

    /* Walk the destination's parent, refusing an existing name. */
    char pb[SYMLINK_MAX];
    strncpy(pb, newpath, sizeof pb - 1);
    pb[sizeof pb - 1] = '\0';

    uint32_t parent = 0;
    char     leaf[EXT2_NAME_MAX];
    uint32_t leaf_len = 0;
    if (path_walk(fs, pb, 0, &parent, leaf, &leaf_len))
        return EXT2_EEXIST; /* the name already exists */
    if (!parent)
        return EXT2_ENOENT;
    if (!leaf_len || leaf_len > 255)
        return EXT2_EINVAL;

    uint8_t *pp = inode_ptr(fs, parent);
    if (!pp)
        return EXT2_ENOENT;
    if ((rd16(pp + I_MODE) & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        blk_put(fs, pp);
        return EXT2_ENOTDIR;
    }

    int r = dir_add(fs, parent, leaf, leaf_len, src.ino, src.mode);
    if (r != EXT2_OK) {
        blk_put(fs, pp);
        return r;
    }
    blk_put(fs, pp);

    /* One more name points at the inode. */
    uint8_t *ip = inode_ptr(fs, src.ino);
    if (ip) {
        wr16(ip + I_LINKS, (uint16_t)(rd16(ip + I_LINKS) + 1));
        blk_put(fs, ip);
    }
    ext2_tree_invalidate(fs);
    return EXT2_OK;
}

int ext2_readlink(ext2_fs_t *fs, const char *path, char *buf, uint32_t cap)
{
    if (!fs || !buf || cap == 0)
        return EXT2_EINVAL;

    char pb[SYMLINK_MAX];
    strncpy(pb, path, sizeof pb - 1);
    pb[sizeof pb - 1] = '\0';

    uint32_t parent = 0;
    char     leaf[EXT2_NAME_MAX];
    uint32_t leaf_len = 0;
    uint32_t ino      = path_walk(fs, pb, 0, &parent, leaf, &leaf_len);
    if (!ino)
        return EXT2_ENOENT;

    return read_symlink_target(fs, ino, buf, cap);
}

/* ---- rename ------------------------------------------------------------ */
int ext2_rename(ext2_fs_t *fs, const char *src, const char *dst)
{
    if (!fs || !src || !dst || src[0] != '/' || dst[0] != '/')
        return EXT2_EINVAL;
    if (strcmp(src, dst) == 0)
        return EXT2_OK;

    /* Resolve both names literally (no trailing-symlink following): rename
     * operates on the source and destination names themselves. */
    char spb[SYMLINK_MAX];
    strncpy(spb, src, sizeof spb - 1);
    spb[sizeof spb - 1] = '\0';
    uint32_t sparent    = 0;
    char     sleaf[EXT2_NAME_MAX];
    uint32_t sleaf_len = 0;
    uint32_t sino      = path_walk(fs, spb, 0, &sparent, sleaf, &sleaf_len);
    if (!sino)
        return EXT2_ENOENT;
    if (sino == EXT2_ROOT_INO)
        return EXT2_EINVAL;

    uint8_t *sip = inode_ptr(fs, sino);
    if (!sip)
        return EXT2_ENOENT;
    uint16_t smode  = rd16(sip + I_MODE);
    int      sisdir = (smode & EXT2_S_IFMT) == EXT2_S_IFDIR;

    char dpb[SYMLINK_MAX];
    strncpy(dpb, dst, sizeof dpb - 1);
    dpb[sizeof dpb - 1] = '\0';
    uint32_t dparent    = 0;
    char     dleaf[EXT2_NAME_MAX];
    uint32_t dleaf_len = 0;
    uint32_t dino      = path_walk(fs, dpb, 0, &dparent, dleaf, &dleaf_len);
    if (dino == EXT2_ROOT_INO) {
        blk_put(fs, sip);
        return EXT2_EINVAL;
    }
    if (!dparent || !dleaf_len) {
        blk_put(fs, sip);
        return EXT2_EINVAL;
    }

    /* A directory cannot be renamed into itself or one of its children. */
    if (sisdir && dparent) {
        size_t sl = strlen(src);
        if (strncmp(dst, src, sl) == 0 && (dst[sl] == '/' || dst[sl] == '\0')) {
            blk_put(fs, sip);
            return EXT2_EINVAL;
        }
    }

    uint8_t *dip    = dino ? inode_ptr(fs, dino) : NULL;
    int      disdir = dip && (rd16(dip + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR;

    /* Type mismatches POSIX rejects: dir over file, file over dir. */
    if (sisdir && dip && !disdir) {
        blk_put(fs, dip);
        blk_put(fs, sip);
        return EXT2_ENOTDIR;
    }
    if (!sisdir && dip && disdir) {
        blk_put(fs, dip);
        blk_put(fs, sip);
        return EXT2_EISDIR;
    }

    if (sisdir && dip && disdir && !dir_is_empty(fs, dino)) {
        blk_put(fs, dip);
        blk_put(fs, sip);
        return EXT2_ENOTEMPTY;
    }

    /* If the destination already existed, drop its old name and (because it
     * had exactly one link) free its inode. */
    if (dino) {
        int r = dir_remove(fs, dparent, dleaf, dleaf_len);
        if (r != EXT2_OK) {
            blk_put(fs, dip);
            blk_put(fs, sip);
            return r;
        }
        if (disdir) {
            uint8_t *pp = inode_ptr(fs, dparent);
            if (pp) {
                if (rd16(pp + I_LINKS) > 1)
                    wr16(pp + I_LINKS, (uint16_t)(rd16(pp + I_LINKS) - 1));
                blk_put(fs, pp);
            }
            wr16(dip + I_LINKS, 0);
            inode_free_blocks(fs, dip);
            wr32(dip + I_SIZE, 0);
            wr32(dip + I_DTIME, fs_now(fs));
            ifree(fs, dino, 1);
        } else {
            uint16_t links = rd16(dip + I_LINKS);
            if (links > 0)
                wr16(dip + I_LINKS, (uint16_t)(--links));
            if (links == 0) {
                inode_free_blocks(fs, dip);
                wr32(dip + I_SIZE, 0);
                wr32(dip + I_DTIME, fs_now(fs));
                ifree(fs, dino, 0);
            }
        }
        blk_put(fs, dip);
    }

    /* Link the source inode under the destination name, then unlink the
     * source name.  The source inode's link count is left untouched: a file
     * keeps its single link, a directory keeps the two it always has. */
    int r = dir_add(fs, dparent, dleaf, dleaf_len, sino, smode);
    if (r != EXT2_OK) {
        blk_put(fs, sip);
        return r;
    }

    r = dir_remove(fs, sparent, sleaf, sleaf_len);
    if (r != EXT2_OK) {
        blk_put(fs, sip);
        return r;
    }

    /* A moved directory's ".." now points at the destination parent. */
    if (sisdir) {
        uint8_t *sp = inode_ptr(fs, sparent);
        if (sp) {
            if (rd16(sp + I_LINKS) > 1)
                wr16(sp + I_LINKS, (uint16_t)(rd16(sp + I_LINKS) - 1));
            blk_put(fs, sp);
        }
        uint8_t *dp = inode_ptr(fs, dparent);
        if (dp) {
            wr16(dp + I_LINKS, (uint16_t)(rd16(dp + I_LINKS) + 1));
            blk_put(fs, dp);
        }
    }
    blk_put(fs, sip);
    ext2_tree_invalidate(fs);
    return EXT2_OK;
}

/* ---- inode identity, for open_by_handle_at(2) -------------------------
 *
 * A file handle has to name an inode, not a path: that is the whole point of
 * name_to_handle_at/open_by_handle_at, where the file may be renamed between
 * the two calls.  Two fields are needed for that: i_generation (which changes
 * when an inode number is reused, so a stale handle is detectably stale) and
 * the parent directory (so a number can be walked back into a path).
 *
 * i_generation sits at offset 100, after i_block[15]; i_dtime at 20 is this
 * driver's own "deleted" marker (see the orphan list comment above), so a
 * non-zero dtime is what makes an inode not-a-file for handle purposes.
 */
#define I_GEN 100

int ext2_inode_info(ext2_fs_t *fs, uint32_t ino, ext2_inode_info_t *out)
{
    if (!fs || !out || !ino || ino >= fs->inodes_count)
        return -1;
    uint8_t *ip = inode_ptr(fs, ino);
    if (!ip)
        return -1;

    uint16_t mode = rd16(ip + I_MODE);
    uint32_t dtime = rd32(ip + I_DTIME);
    if (!mode || dtime) { /* free inode, or one unlink() already retired */
        blk_put(fs, ip);
        return -1;
    }

    out->ino        = ino;
    out->generation = rd32(ip + I_GEN);
    out->size       = rd32(ip + I_SIZE);
    out->mode       = mode;
    out->uid        = rd16(ip + I_UID);
    out->gid        = rd16(ip + I_GID);
    out->links      = rd16(ip + I_LINKS);
    blk_put(fs, ip);

    out->parent = ext2_parent_ino(fs, ino);
    if (!out->parent)
        return -1; /* unlinkable: a handle could never be resolved */
    return 0;
}

int ext2_child_name(ext2_fs_t *fs, uint32_t parent_ino, uint32_t child_ino,
                    char *out, uint32_t cap)
{
    if (!fs || !parent_ino || !out || cap < 2)
        return -1;

    ext2_dir_t d;
    ext2_opendir(fs, parent_ino, &d);

    ext2_dirent_t e;
    while (ext2_readdir(&d, &e) == 1) {
        if (e.ino != child_ino)
            continue;
        /* ext2_readdir already drops "." and "..": anything it yields is a
         * real child of this directory. */
        uint32_t n = (uint32_t)strlen(e.name);
        if (n + 1 > cap)
            return -1;
        memcpy(out, e.name, n + 1);
        return 0;
    }
    return -1;
}

/* ---- durability -------------------------------------------------------
 *
 * Writes do not reach the device when they are issued: blkio_wr() goes into
 * the page cache (pagecache.c), which marks pages dirty and hands them to the
 * device only on flush or eviction.  That is a deliberate write-back policy --
 * it is what makes a burst of directory/inode updates cost one flush instead
 * of N -- but it means a caller that returns to user space has no idea whether
 * anything is on the medium yet.
 *
 * ext2_sync() is the boundary: everything this volume has dirty goes to the
 * device, and the return value says whether it did.  This is the only place
 * the driver promises "it is out".  What it explicitly does NOT promise is
 * *order* between two flushes, or atomicity of a multi-block update -- both
 * need a journal, and ext2 has none.
 *
 * Image-mode mounts (initrd, mount_image) borrow a RAM buffer, which is its
 * own storage: nothing to flush.
 */
int ext2_sync(ext2_fs_t *fs)
{
    if (!fs)
        return -1;
    if (!fs->blkio.write || !fs->blkio.ctx)
        return 0;
    return pagecache_flush_ctx(fs->blkio.ctx) < 0 ? -1 : 0;
}
