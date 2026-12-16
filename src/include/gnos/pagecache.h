/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pagecache.h — a block-device page cache below the filesystems. (GPLv2)
 *
 * Keyed by (device context, byte_offset >> 12) over 4 KiB pages, with an
 * LRU victim list.  Reads are cached; writes are write-BACK: the page is
 * updated in memory and marked dirty, and the device sees nothing until a
 * flush (pagecache_flush_ctx / _all, eviction, or fsync/sync) runs.  There is
 * no writeback thread yet, so nothing flushes in the background -- a caller
 * that wants durability has to ask for it.
 */
#ifndef GNUCOS_PAGECACHE_H
#define GNUCOS_PAGECACHE_H

#include <stdint.h>

/* Device accessors, exactly the shape ext2's ext2_blkio_t takes. */
typedef int (*pc_dev_read_t)(void *ctx, uint64_t off, void *buf, uint32_t len);
typedef int (*pc_dev_write_t)(void *ctx, uint64_t off, const void *buf, uint32_t len);

void pagecache_init(void);
int  pagecache_read(void *ctx, pc_dev_read_t rd, uint64_t off, void *buf, uint32_t len);
int  pagecache_write(void *ctx, pc_dev_read_t rd, pc_dev_write_t wr, uint64_t off, const void *buf,
                     uint32_t len);
/* Invalidate a device's cached pages.  Dirty pages are flushed first; a
 * page whose flush fails is kept and -1 returned. */
int pagecache_invalidate(void *ctx);
/* Write-back: flush dirty pages.  sync(2) uses the _all form. */
int  pagecache_flush_ctx(void *ctx);
int  pagecache_flush_all(void);
void pagecache_stats(uint32_t *hits, uint32_t *misses, uint32_t *evicts, uint32_t *pages);
void pagecache_wb_stats(uint32_t *dirty_now, uint32_t *writebacks);
void pagecache_selftest(void);

#endif
