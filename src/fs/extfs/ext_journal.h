/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ext_journal.h — journal interface for the Ext family (ext4).
 *
 * ext2 has no journal: ext3 keeps its journal in an ordinary inode behind a
 * compatible feature flag that the driver may ignore, and the current ext4
 * support is read-only for extent files.  This header defines the small
 * interface that a future ext4 write path will use; the implementation in
 * log.c is deliberately a stub so that today's images are untouched.
 */
#ifndef EXT_JOURNAL_H
#define EXT_JOURNAL_H

#include <stdint.h>

#include <gnos/ext2.h>

#define EXT_JOURNAL_OK    0
#define EXT_JOURNAL_EINVAL (-1)
#define EXT_JOURNAL_ENOSYS (-2) /* journal/replay not implemented yet */

/* Opaque-to-callers handle: the ext4 driver owns one per mounted volume. */
typedef struct ext_journal {
    ext2_fs_t *fs;    /* volume this journal belongs to */
    uint32_t   flags; /* reserved for ext4 journal feature bits */
} ext_journal_t;

int  ext_journal_open(ext_journal_t *j, ext2_fs_t *fs);
int  ext_journal_replay(ext_journal_t *j);
int  ext_journal_commit(ext_journal_t *j);
void ext_journal_close(ext_journal_t *j);

#endif /* EXT_JOURNAL_H */
