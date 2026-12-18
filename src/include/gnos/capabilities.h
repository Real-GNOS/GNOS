/* SPDX-License-Identifier: GPL-2.0 */
/*
 * capabilities.h — Linux capability bits and the per-process sets. (GPLv2)
 *
 * A capability is a unit of privilege.  Root owns them all; an unprivileged
 * process owns none unless a setuid binary or capset(2) granted them.  Splitting
 * privilege this way is what lets a process raise one ability without becoming
 * uid 0 -- and what lets us check "may signal another user" with a bit instead
 * of the uid==0 shortcut everywhere.
 *
 * The wire format is Linux's: cap_user_header_t {pid, version} and
 * cap_user_data_t {effective, permitted, inheritable} with 32-bit words.
 * Only word 0 (caps 0..31) exists here; GNOS implements the common low bits.
 */
#ifndef GNUCOS_CAPABILITIES_H
#define GNUCOS_CAPABILITIES_H

#include <stdint.h>

#define CAP_CHOWN            0
#define CAP_DAC_OVERRIDE     1
#define CAP_DAC_READ_SEARCH  2
#define CAP_FOWNER           3
#define CAP_FSETID           4
#define CAP_KILL             5
#define CAP_SETGID           6
#define CAP_SETUID           7
#define CAP_SETPCAP          8
#define CAP_NET_BIND_SERVICE 10
#define CAP_NET_ADMIN        12
#define CAP_NET_RAW          13
#define CAP_IPC_LOCK         14
#define CAP_SYS_CHROOT       18
#define CAP_SYS_PTRACE       19
#define CAP_SYS_ADMIN        21
#define CAP_SYS_BOOT         22
#define CAP_SYS_NICE         23
#define CAP_SYS_TIME         25
#define CAP_WAKE_ALARM       29

#define CAP_TO_BIT(cap) ((uint64_t)1 << (cap))
#define CAP_FULL        0xFFFFFFFFFFFFFFFFULL

/* Effective / permitted / inheritable sets.  The kernel uses `effective`;
 * `permitted` is the ceiling capset may raise into, and `inheritable` is
 * what a child can receive across exec. */
typedef struct {
    uint64_t effective;
    uint64_t permitted;
    uint64_t inheritable;
} cap_set_t;

static inline int cap_have(const cap_set_t *c, int cap)
{
    return c && (c->effective & CAP_TO_BIT(cap)) != 0;
}

#endif /* GNUCOS_CAPABILITIES_H */
