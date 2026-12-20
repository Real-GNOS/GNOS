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
#include <gnos/syscall_impl.h> /* buf_ok: user-buffer validation before copy */
#include <gnos/printk.h>
#include <drm/drm_vsnprintf.h> /* plogk (registration / OOM messages) */

#define KMSG_MAJOR 1
#define KMSG_MINOR 11

/* One read cursor and one write buffer per open file description, like Linux:
 * journald keeps its own position in the ring and a concurrent `dmesg` must
 * not advance it; likewise each writer accumulates its own partial line, so a
 * byte-at-a-time writer (systemd's console_target kmsg mode) is not turned
 * into one truncated record per byte.  Both live in n->priv, allocated in the
 * open hook and dropped in close (the same per-open pattern the DRM node
 * uses).  The write buffer is Linux's devkmsg_write line buffer: bytes pile up
 * until a newline, then the whole line becomes one record. */
#define KMSG_WBUF 1024

typedef struct {
    uint64_t seq;     /* read cursor */
    char     wbuf[KMSG_WBUF]; /* write line buffer */
    uint32_t wlen;    /* bytes buffered so far */
    int      wlevel;  /* parsed <n> priority, -1 = none yet */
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
    c->seq   = printk_first_seq();
    c->wlen  = 0;
    c->wlevel = -1;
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

/* Writes accumulate per open file description and emit one record per
 * complete line, exactly Linux's devkmsg_write: bytes pile into the per-open
 * buffer, a leading "<n>" syslog priority is parsed once at the start of a
 * line, and a newline flushes the whole line as one record.  This is what
 * keeps a byte-at-a-time writer (systemd's console_target kmsg mode) from
 * turning every single byte into a truncated record -- the old code emitted
 * immediately, so systemd's write(fd, &c, 1) loop "succeeded" 370k times
 * without ever producing a log line it could move past. */
static void kmsg_emit_line(kmsg_cursor_t *c)
{
    const char *text = c->wbuf;
    int         level = (c->wlevel >= 0) ? c->wlevel : LOGLEVEL_INFO;

    if (c->wlen == 0)
        return;
    /* A record with no payload is not a record; drop the bare newline. */
    if (c->wlen > 0 && c->wbuf[c->wlen - 1] == '\n')
        c->wlen--;
    if (c->wlen > 0)
        printk_emit_user(text, c->wlen, level);
    c->wlen   = 0;
    c->wlevel = -1;
}

static int64_t kmsg_write(kmsg_cursor_t *c, const void *buffer, size_t size)
{
    /* The caller's buffer is a *user* pointer: the syscall layer validated it
     * with buf_ok() before it reached the VFS, but this function still must
     * not dereference it byte-by-byte in ring 0 -- a buffer whose last page is
     * not present (systemd's iovec runs to the image end, cr2 lands exactly on
     * a page boundary) faults the kernel fatall.  Copy the whole range into a
     * kernel scratch first; the line-buffer logic then runs over kernel
     * memory, where a short page can not trap.  This is the same shape the old
     * immediate-emit code had (kmalloc + memcpy), kept because the line buffer
     * needs the bytes twice: once to scan for '\n', once to hand to
     * printk_emit_user. */
    char       *kbuf;
    const char *p;
    size_t     left = size;
    size_t     i;

    if (!buffer && size)
        return -E_INVAL;
    if (!size)
        return 0;
    if (!c)
        return -E_INVAL;
    if (size > 8192)
        return -E_INVAL;
    /* belt-and-braces: the syscall layer already ran buf_ok(), but a direct
     * vfs_file_write() caller (selftest, a future ioctl) would not have. */
    if (!buf_ok((uint64_t)(uintptr_t)buffer, size, 0))
        return -E_INVAL;

    kbuf = kmalloc(size);
    if (!kbuf) {
        plogk("kmsg: out of memory.\n");
        return -E_NOMEM;
    }
    memcpy(kbuf, buffer, size);
    p = kbuf;

    while (left) {
        /* An over-long partial line is flushed rather than dropped, so a
         * writer that never terminates still makes progress (Linux does the
         * same: the buffer is 1024 bytes and a longer line is cut). */
        if (c->wlen >= KMSG_WBUF - 1)
            kmsg_emit_line(c);

        /* `i` ends at the newline index when one was consumed (break), or at
         * `left` when the whole remainder buffered without one.  The +1 below
         * skips past the newline ONLY in the former case; applying it
         * unconditionally underflowed `left` (size_t) to SIZE_MAX whenever the
         * write carried no trailing newline -- systemd's "<28>" priority-prefix
         * segment is exactly that -- and while(left) spun forever walking `p`
         * off the end of the kernel buffer.  That is the writev wedge that froze
         * PID 1 before main(). */
        int hit_nl = 0;
        for (i = 0; i < left; i++) {
            char ch = p[i];
            if (c->wlen == 0) {
                /* Priority prefix only counts at the very start of a line. */
                if (ch == '<' && left - i >= 3 && p[i + 1] >= '0' && p[i + 1] <= '7' &&
                    p[i + 2] == '>') {
                    c->wlevel = p[i + 1] - '0';
                    i += 2;
                    continue;
                }
            }
            c->wbuf[c->wlen++] = ch;
            if (ch == '\n') {
                kmsg_emit_line(c);
                hit_nl = 1;
                break;
            }
        }
        size_t consumed = i + (hit_nl ? 1 : 0);
        p   += consumed;
        left -= consumed;
    }
    kfree(kbuf);
    return (int64_t)size;
}

static int32_t kmsg_vfs_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)off;
    return (int32_t)kmsg_read_from(n ? (kmsg_cursor_t *)n->priv : NULL, buf, (size_t)len);
}

static int32_t kmsg_vfs_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)off;
    return (int32_t)kmsg_write(n ? (kmsg_cursor_t *)n->priv : NULL, buf, (size_t)len);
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
    /* Linux ships /dev/kmsg as 0644 (crw-r--r--): write is root-only, but the
     * read end is world-readable so `dmesg`, journald's server_read_dev_kmsg()
     * and any unprivileged log collector can drain the ring.  The old 0600 made
     * the read end root-only -- a non-root `dmesg`/journald got EACCES, the
     * "klog missing" symptom.  GID 0 (root) matches Linux's root:root default;
     * the kmsg group is cosmetic and GNOS has no group database to map it to. */
    if (cdev_add_vfs("", "kmsg", KMSG_MAJOR, KMSG_MINOR, 1, 0644, 0, 0, &g_kmsg_vfs_ops, NULL) !=
        EOK)
        plogk("chrdev: Cannot register /dev/kmsg\n");
}
