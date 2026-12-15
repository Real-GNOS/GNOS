/* SPDX-License-Identifier: GPL-2.0 */
/*
 * file.c — Ext-family file and metadata operations.
 *
 * These routines used to live in ext2.c.  They are common to the whole Ext
 * family (ext2/ext3/ext4): read/write a file, change its size, report usage,
 * chmod/chown.  They operate on the caller-supplied ext2_fs_t and use the
 * on-disk helpers exported by ext2_internal.h.  No behaviour is changed by
 * the split -- in particular, extent inodes remain read-only here.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/ext2.h>
#include <gnos/dcache.h>
#include <gnos/kstring.h>

#include <ext2_internal.h>

uint32_t ext2_read(ext2_fs_t *fs, const ext2_dirent_t *ent, uint32_t off, void *buf, uint32_t len)
{
    if (!fs || !ent || !ent->ino || !buf)
        return 0;

    uint8_t *ip = inode_ptr(fs, ent->ino);
    if (!ip)
        return 0;

    uint32_t size = rd32(ip + I_SIZE);
    if (off >= size) {
        blk_put(fs, ip);
        return 0;
    }
    if (len > size - off)
        len = size - off;

    uint8_t *d    = (uint8_t *)buf;
    uint32_t done = 0;

    while (done < len) {
        uint32_t iblk = (off + done) / fs->block_size;
        uint32_t skip = (off + done) % fs->block_size;
        uint32_t take = fs->block_size - skip;
        if (take > len - done)
            take = len - done;

        uint32_t blk = bmap(fs, ip, iblk, 0, NULL);
        uint8_t *src = blk ? blk_ptr(fs, blk) : NULL;

        /* A hole reads as zeroes, which is exactly what a sparse file means. */
        if (src) {
            memcpy(d + done, src + skip, take);
            blk_put(fs, src);
        } else {
            memset(d + done, 0, take);
        }

        done += take;
    }
    blk_put(fs, ip);
    return done;
}

uint32_t ext2_write(ext2_fs_t *fs, ext2_dirent_t *ent, uint32_t off, const void *buf, uint32_t len)
{
    if (!fs || !ent || !ent->ino || !buf || !len)
        return 0;

    uint8_t *ip = inode_ptr(fs, ent->ino);
    if (!ip)
        return 0;
    if ((rd16(ip + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        blk_put(fs, ip);
        return 0;
    }
    /* An extents inode's i_block[] is a tree; allocating into it as if it
     * were an indirect-block array would corrupt it, so extent files are
     * read-only here and a write simply moves no bytes. */
    if (fs->has_extents && (rd32(ip + I_FLAGS) & EXT4_EXTENTS_FL)) {
        blk_put(fs, ip);
        return 0;
    }

    const uint8_t *s     = (const uint8_t *)buf;
    uint32_t       done  = 0;
    uint32_t       added = 0;

    while (done < len) {
        uint32_t iblk = (off + done) / fs->block_size;
        uint32_t skip = (off + done) % fs->block_size;
        uint32_t take = fs->block_size - skip;
        if (take > len - done)
            take = len - done;

        uint32_t blk = bmap(fs, ip, iblk, 1, &added);
        uint8_t *dst = blk ? blk_ptr(fs, blk) : NULL;
        if (!dst)
            break; /* the volume is full */

        memcpy(dst + skip, s + done, take);
        blk_put(fs, dst);
        done += take;
    }

    inode_add_blocks(fs, ip, added);

    uint32_t end = off + done;
    if (end > rd32(ip + I_SIZE))
        wr32(ip + I_SIZE, end);

    ent->size = rd32(ip + I_SIZE);
    blk_put(fs, ip);
    dcache_flush(); /* a write moved a file size; cached stats went stale */
    return done;
}

int ext2_truncate(ext2_fs_t *fs, ext2_dirent_t *ent)
{
    if (!fs || !ent || !ent->ino)
        return EXT2_EINVAL;

    uint8_t *ip = inode_ptr(fs, ent->ino);
    if (!ip)
        return EXT2_ENOENT;
    if ((rd16(ip + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        blk_put(fs, ip);
        return EXT2_EINVAL;
    }
    /* extent inode 的 i_block[] 不是间接块数组；释放前必须拒绝，
     * 否则 inode_free_blocks() 会按字节内容误释放块。 */
    if (fs->has_extents && (rd32(ip + I_FLAGS) & EXT4_EXTENTS_FL)) {
        blk_put(fs, ip);
        return EXT2_EROFS;
    }

    inode_free_blocks(fs, ip);
    wr32(ip + I_SIZE, 0);
    ent->size = 0;
    blk_put(fs, ip);
    dcache_flush(); /* truncation invalidates every cached stat of the file */
    return EXT2_OK;
}

/* statfs(2) fodder: the four superblock counters df(1) actually prints.  Read
 * live rather than cached in ext2_fs_t because the free counts move on every
 * allocation. */
void ext2_usage(ext2_fs_t *fs, uint64_t *blocks, uint64_t *bfree, uint64_t *files, uint64_t *ffree)
{
    uint8_t *sb = sb_ptr(fs);
    *blocks     = sb ? rd32(sb + SB_BLOCKS_COUNT) : 0;
    *bfree      = sb ? rd32(sb + SB_FREE_BLOCKS) : 0;
    *files      = sb ? rd32(sb + SB_INODES_COUNT) : 0;
    *ffree      = sb ? rd32(sb + SB_FREE_INODES) : 0;
    if (sb)
        blk_put(fs, sb);
}

/*
 * truncate(2)/ftruncate(2) to an arbitrary length.
 *
 * Growing is free: ext2_read() already reads an unmapped block as zeroes, so
 * the new tail is simply a hole and not one block has to be allocated.  That
 * is not a shortcut, it is what a sparse file *is*.
 *
 * Shrinking to something other than zero keeps the blocks past the new end of
 * file allocated to the inode and only zeroes them.  Walking the indirect
 * tree backwards to hand them back is the honest thing to do and this driver
 * cannot yet do it -- but zeroing is what makes the result *correct* rather
 * than merely cheap: without it, growing the file again would resurrect the
 * bytes that were just truncated away.  The space comes back when the file is
 * unlinked or truncated to zero, which is the path everything but truncate(1)
 * actually takes.
 */
int ext2_setsize(ext2_fs_t *fs, ext2_dirent_t *ent, uint64_t len)
{
    if (!fs || !ent || !ent->ino)
        return EXT2_EINVAL;
    /* i_size_high is the directory-ACL field in rev-0 ext2 and this driver
     * never writes it, so 4 GiB is a hard ceiling rather than a policy. */
    if (len > 0xFFFFFFFFULL)
        return EXT2_EINVAL;

    uint8_t *ip = inode_ptr(fs, ent->ino);
    if (!ip)
        return EXT2_ENOENT;
    if ((rd16(ip + I_MODE) & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        blk_put(fs, ip);
        return EXT2_EINVAL;
    }
    /* extent inode 的 i_block[] 不是间接块数组；释放前必须拒绝，
     * 否则 inode_free_blocks() 会按字节内容误释放块。 */
    if (fs->has_extents && (rd32(ip + I_FLAGS) & EXT4_EXTENTS_FL)) {
        blk_put(fs, ip);
        return EXT2_EROFS;
    }

    uint32_t nlen = (uint32_t)len;
    uint32_t cur  = rd32(ip + I_SIZE);

    if (nlen == 0) {
        blk_put(fs, ip);
        return ext2_truncate(fs, ent); /* the one path that frees blocks */
    }

    for (uint32_t off = nlen; off < cur;) {
        uint32_t skip = off % fs->block_size;
        uint32_t take = fs->block_size - skip;
        if (take > cur - off)
            take = cur - off;

        uint32_t blk = bmap(fs, ip, off / fs->block_size, 0, NULL);
        uint8_t *p   = blk ? blk_ptr(fs, blk) : NULL;
        if (p) {
            memset(p + skip, 0, take);
            blk_put(fs, p);
        }
        off += take;
    }

    wr32(ip + I_SIZE, nlen);
    ent->size = nlen;
    blk_put(fs, ip);
    return EXT2_OK;
}

/*
 * Replace the permission bits of an inode, leaving the file-type bits alone.
 * Only the low 12 bits (rwx, setuid/setgid/sticky) are the caller's to set;
 * clobbering EXT2_S_IFMT would turn a directory into a regular file as far as
 * every later lookup is concerned, so we mask it off rather than trust it.
 */
int ext2_chmod(ext2_fs_t *fs, ext2_dirent_t *ent, uint16_t mode)
{
    if (!fs || !ent || !ent->ino)
        return EXT2_EINVAL;

    uint8_t *ip = inode_ptr(fs, ent->ino);
    if (!ip)
        return EXT2_ENOENT;

    uint16_t cur = rd16(ip + I_MODE);
    uint16_t new = (uint16_t)((cur & EXT2_S_IFMT) | (mode & 0x0FFF));

    wr16(ip + I_MODE, new);
    wr32(ip + I_CTIME, fs_now(fs));
    ent->mode = new;
    blk_put(fs, ip);
    return EXT2_OK;
}

/*
 * Change an inode's owner and/or group.  A component of (uint32_t)-1 means
 * "leave this one alone", exactly as chown(2) specifies.  ext2 rev 0 keeps
 * only the low sixteen bits of each id in i_uid/i_gid (the high halves live
 * in the osd2 area, which we do not use), so ids above 65535 are refused
 * rather than silently truncated to something that would name a different
 * user.
 *
 * Like Linux we drop the setuid/setgid bits on a successful chown of a file
 * that anyone can execute: leaving them would let the previous owner keep a
 * setuid binary that now runs as somebody else.
 */
int ext2_chown(ext2_fs_t *fs, ext2_dirent_t *ent, uint32_t uid, uint32_t gid)
{
    if (!fs || !ent || !ent->ino)
        return EXT2_EINVAL;
    if ((uid != (uint32_t)-1 && uid > 0xFFFFu) || (gid != (uint32_t)-1 && gid > 0xFFFFu))
        return EXT2_EINVAL;

    uint8_t *ip = inode_ptr(fs, ent->ino);
    if (!ip)
        return EXT2_ENOENT;

    if (uid != (uint32_t)-1) {
        wr16(ip + I_UID, (uint16_t)uid);
        ent->uid = (uint16_t)uid;
    }
    if (gid != (uint32_t)-1) {
        wr16(ip + I_GID, (uint16_t)gid);
        ent->gid = (uint16_t)gid;
    }

    uint16_t m = rd16(ip + I_MODE);
    if ((m & EXT2_S_IFMT) != EXT2_S_IFDIR && (m & 0111)) {
        m &= (uint16_t)~06000;
        wr16(ip + I_MODE, m);
        ent->mode = m;
    }

    wr32(ip + I_CTIME, fs_now(fs));
    return EXT2_OK;
}
