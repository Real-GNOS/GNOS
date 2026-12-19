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
#include <gnos/vfs.h> /* E_* */
#include <gnos/sysnum.h> /* POLLIN */
#include <gnos/printk.h>
#include <drm/drm_vsnprintf.h> /* plogk (registration / OOM messages) */

#define KMSG_MAJOR 1
#define KMSG_MINOR 11

/* One read cursor per open file description, like Linux: journald keeps its
 * own position in the ring and a concurrent `dmesg` must not advance it.
 * The cursor lives in n->priv, allocated in the open hook and dropped in
 * close (the same per-open pattern the DRM node uses). */
typedef struct {
    uint64_t seq;
} kmsg_cursor_t;

static int64_t kmsg_read_from(kmsg_cursor_t *c, void *buffer, size_t size)
{
    char     tmp[1200]; /* LOG_LINE_MAX (1024) + prefix + NUL */
    uint64_t first, seq;
    int      n;

    if (!size)
        return 0;
    if (!c || !buffer)
        return -E_INVAL;

    /* Records the ring has already wrapped past are gone; report from the
     * oldest live one rather than stalling on a dead sequence number. */
    first = printk_first_seq();
    seq   = (c->seq < first) ? first : c->seq;
    n     = printk_read_kmsg(seq, tmp, sizeof(tmp));
    if (n <= 0)
        return -E_AGAIN;
    if ((size_t)n > size)
        n = (int)size; /* caller's buffer too small: truncate this record */
    memcpy(buffer, tmp, (size_t)n);
    c->seq = seq + 1;
    return (int64_t)n;
}

/* A blocking reader has to be woken when a record appears.  journald polls
 * this fd (epoll) after every EAGAIN, so without a poll hook it would read
 * once and never come back. */
static int kmsg_poll(vfs_node_t *n, int16_t events, int16_t *revents)
{
    kmsg_cursor_t *c = n ? (kmsg_cursor_t *)n->priv : NULL;

    (void)events;
    if (!c || !revents)
        return -E_INVAL;
    if (c->seq < printk_next_seq())
        *revents |= POLLIN;
    return 0;
}

static int kmsg_open(vfs_node_t *n)
{
    kmsg_cursor_t *c;

    if (!n)
        return -E_INVAL;
    c = kmalloc(sizeof(*c));
    if (!c)
        return -E_NOMEM;
    /* Start at the oldest live record, not at 0: a fresh reader of a ring
     * that started at sequence 900 should see everything still buffered. */
    c->seq  = printk_first_seq();
    n->priv = c;
    return 0;
}

static void kmsg_close(vfs_node_t *n)
{
    if (n && n->priv) {
        kfree(n->priv);
        n->priv = NULL;
    }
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
    (void)off;
    return (int32_t)kmsg_read_from(n ? (kmsg_cursor_t *)n->priv : NULL, buf, (size_t)len);
}

static int32_t kmsg_vfs_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)n;
    return (int32_t)kmsg_write(NULL, NULL, 0, buf, (size_t)off, (size_t)len);
}

static const vfs_ops_t g_kmsg_vfs_ops = {
    .read  = kmsg_vfs_read,
    .write = kmsg_vfs_write,
    .poll  = kmsg_poll,
    .open  = kmsg_open,
    .close = kmsg_close,
};

/* Register the /dev/kmsg character device. */
void kmsgdev_init(void)
{
    if (cdev_add_vfs("", "kmsg", KMSG_MAJOR, KMSG_MINOR, 1, 0600, 0, 0, &g_kmsg_vfs_ops, NULL) !=
        EOK)
        plogk("chrdev: Cannot register /dev/kmsg\n");
}
