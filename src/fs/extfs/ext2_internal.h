/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ext2_internal.h — helpers shared between the ext2 driver and the Ext-family
 * file-operation layer (file.c).  Not part of the public <gnos/ext2.h> API.
 *
 * These used to be file-static in ext2.c.  They are exported here so the
 * file/metadata operations can live in their own translation unit without
 * duplicating the on-disk format logic.  The borrow discipline documented in
 * ext2.c applies to every pointer returned by sb_ptr()/blk_ptr()/inode_ptr():
 * the caller must hand it back with blk_put().
 */
#ifndef EXT2_INTERNAL_H
#define EXT2_INTERNAL_H

#include <stdint.h>

#include <gnos/ext2.h>

/* shared on-disk field offsets (used by ext2.c and file.c) */
#define SB_INODES_COUNT 0
#define SB_BLOCKS_COUNT 4
#define SB_FREE_BLOCKS  12
#define SB_FREE_INODES  16

#define I_MODE   0
#define I_UID    2 /* low 16 bits of the owner uid */
#define I_SIZE   4
#define I_CTIME  12
#define I_GID    24 /* low 16 bits of the owning group */
#define I_FLAGS  32

/* little-endian field access */
uint16_t rd16(const uint8_t *p);
uint32_t rd32(const uint8_t *p);
void     wr16(uint8_t *p, uint16_t v);
void     wr32(uint8_t *p, uint32_t v);

/* borrowed-block pointers (release with blk_put) */
uint8_t *sb_ptr(ext2_fs_t *fs);
uint8_t *blk_ptr(ext2_fs_t *fs, uint64_t blk);
uint8_t *inode_ptr(ext2_fs_t *fs, uint32_t ino);
void     blk_put(ext2_fs_t *fs, uint8_t *p);

uint32_t fs_now(ext2_fs_t *fs);

/* block map + inode block accounting */
uint32_t bmap(ext2_fs_t *fs, uint8_t *ip, uint32_t iblk, int alloc, uint32_t *added);
void     inode_free_blocks(ext2_fs_t *fs, uint8_t *ip);
void     inode_add_blocks(ext2_fs_t *fs, uint8_t *ip, uint32_t added);

#endif /* EXT2_INTERNAL_H */
