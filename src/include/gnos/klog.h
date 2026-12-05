/* SPDX-License-Identifier: GPL-2.0 */
/*
 * klog.h — the kernel log ring (dmesg-style), readable from user space.
 * (GPLv2)
 */
#ifndef GNUCOS_KLOG_H
#define GNUCOS_KLOG_H

#include <stdint.h>

/* Compatibility append into the printk() record ring. */
void klog_append(const char *s, uint32_t len);
void klog_dbg_line(const char *s);

/* No-op: the record ring is static .bss (printk_init() applies loglevels). */
void klog_init(void);

/* sys_klog(443): op 0 read+drain, 2 read, 3 clear tail, 6 clear all,
 * 9/10 write a line from user space. */
int64_t klog_syscall(uint64_t op, uint64_t buf, uint64_t len);

#endif
