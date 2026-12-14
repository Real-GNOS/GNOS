/* SPDX-License-Identifier: GPL-2.0 */
/*
 * log.c — Ext-family journal module, targeting ext4.
 *
 * This is scaffolding, not a working journalling layer.  It is not wired into
 * VFS or into the ext2 mount/write path, so mounting and reading ext2/ext3
 * images behaves exactly as before.  ext4 journal replay, descriptor blocks
 * and commit records remain a separate piece of work (see
 * GNOS-WIP-PORT-PLAN.md, P3), at which point the stubs below get real bodies.
 */
#include <stddef.h>
#include <stdint.h>

#include "ext_journal.h"

int ext_journal_open(ext_journal_t *j, ext2_fs_t *fs)
{
    if (!j || !fs)
        return EXT_JOURNAL_EINVAL;
    j->fs    = fs;
    j->flags = 0;
    return EXT_JOURNAL_OK;
}

int ext_journal_replay(ext_journal_t *j)
{
    (void)j;
    return EXT_JOURNAL_ENOSYS;
}

int ext_journal_commit(ext_journal_t *j)
{
    (void)j;
    return EXT_JOURNAL_ENOSYS;
}

void ext_journal_close(ext_journal_t *j)
{
    if (!j)
        return;
    j->fs    = NULL;
    j->flags = 0;
}
