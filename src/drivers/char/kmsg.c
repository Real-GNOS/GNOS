/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kmsg.c — /dev/kmsg character device.  (GPL-2.0)
 *
 * Reads return one record at a time from the printk() record ring, in
 * Linux's "level,seq,timestamp,flags;text\n" format.  Writes accept an
 * optional leading "<n>" syslog priority and become a record at that level.
 */

#include <gnos/chrdev.h>
#include <gnos/heap.h>
#include <gnos/kstring.h>
#include <gnos/vfs.h>          /* E_* */
#include <gnos/printk.h>
#include <drm/drm_vsnprintf.h> /* plogk (registration / OOM messages) */

#define KMSG_MAJOR 1
#define KMSG_MINOR 11

/* One shared read cursor.  A per-open cursor would need chrdev private
 * data; it is clamped to the oldest live record on every read so a wrapped
 * 256 KB ring never stalls the reader on a stale sequence number. */
static uint64_t g_kmsg_seq;

static int64_t kmsg_read(void *ctx, void *private_data, uint64_t flags, void *buffer, size_t offset,
                         size_t size)
{
    char     tmp[1200]; /* LOG_LINE_MAX (1024) + prefix + NUL */
    uint64_t first, seq;
    int      n;

    (void)ctx;
    (void)private_data;
    (void)flags;
    (void)offset;
    if (!size)
        return 0;
    if (!buffer)
        return -E_INVAL;

    first = printk_first_seq();
    seq   = (g_kmsg_seq < first) ? first : g_kmsg_seq;
    n     = printk_read_kmsg(seq, tmp, sizeof(tmp));
    if (n <= 0)
        return -E_AGAIN;
    if ((size_t)n > size)
        n = (int)size; /* caller's buffer too small: truncate this record */
    memcpy(buffer, tmp, (size_t)n);
    g_kmsg_seq = seq + 1;
    return (int64_t)n;
}

/* Writes accept an optional leading "<n>" syslog priority. */
static int64_t kmsg_write(void *ctx, void *private_data, uint64_t flags, const void *buffer,
                          size_t offset, size_t size)
{
    char       *message;
    const char *text;
    int         level = LOGLEVEL_INFO;

    (void)ctx;
    (void)private_data;
    (void)flags;
    (void)offset;

    if (!buffer && size)
        return -E_INVAL;
    if (!size)
        return 0;
    if (size > 8192)
        return -E_INVAL;

    message = kmalloc(size + 1);
    if (!message) {
        plogk("kmsg: out of memory.\n");
        return -E_NOMEM;
    }
    memcpy(message, buffer, size);
    message[size] = '\0';

    text = message;
    if (text[0] == '<' && text[1] >= '0' && text[1] <= '7' && text[2] == '>') {
        level = text[1] - '0';
        text += 3;
    }
    printk_emit_user(text, (unsigned)strlen(text), level);
    kfree(message);
    return (int64_t)size;
}

static int32_t kmsg_vfs_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)n;
    return (int32_t)kmsg_read(NULL, NULL, 0, buf, (size_t)off, (size_t)len);
}

static int32_t kmsg_vfs_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)n;
    return (int32_t)kmsg_write(NULL, NULL, 0, buf, (size_t)off, (size_t)len);
}

static const vfs_ops_t g_kmsg_vfs_ops = {
    .read  = kmsg_vfs_read,
    .write = kmsg_vfs_write,
};

/* Register the /dev/kmsg character device. */
void kmsgdev_init(void)
{
    if (cdev_add_vfs("", "kmsg", KMSG_MAJOR, KMSG_MINOR, 1, 0600, 0, 0, &g_kmsg_vfs_ops, NULL) !=
        EOK)
        plogk("chrdev: Cannot register /dev/kmsg\n");
}
