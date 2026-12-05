/* SPDX-License-Identifier: GPL-2.0 */
/*
 * klog.c — compatibility shim over the printk() record ring.  (GPLv2)
 *
 * The old kmalloc()'d 256 KB *byte* ring was superseded by printk.c's
 * static .bss record ring.  dbg_puts()/printk_compat_emit() already feed
 * that ring with one KERN_INFO record per newline-terminated line, so the
 * four public klog_* symbols are kept only for their existing callers
 * (syslog(2), sys_klog(443), /dev/kmsg) and now operate on the record ring.
 * klog_init() is a no-op: the ring exists from the first instruction.
 */
#include <stdint.h>

#include <gnos/klog.h>
#include <gnos/printk.h>
#include <gnos/kstring.h>

void klog_append(const char *s, uint32_t len)
{
    if (s && len)
        printk_compat_emit(s, len);
}

void klog_dbg_line(const char *s)
{
    if (s)
        klog_append(s, (uint32_t)strlen(s));
}

void klog_init(void)
{
    /* The record ring is static .bss; printk_init() applies loglevels and
     * registers the consoles. */
}

/* Classic sys_klog(443) / syslog(2) reshuffle.  printk_syslog() has the
 * exact same op contract: 0 read+drain, 2 read, 3 clear unread tail,
 * 6 clear whole ring, 9/10 write a line from user space. */
int64_t klog_syscall(uint64_t op, uint64_t buf, uint64_t len)
{
    return printk_syslog(op, buf, len);
}
