/* SPDX-License-Identifier: GPL-2.0 */
/*
 * bpf.h — the cgroup device-filter slice of bpf(2). (GPLv2)
 *
 * GNOS implements exactly the part of the eBPF subsystem a Linux service
 * manager needs to enforce DeviceAllow=: one program type
 * (BPF_PROG_TYPE_CGROUP_DEVICE), attached to a cgroup, consulted when a
 * device node is opened.  Nothing else is claimed: maps, helper calls,
 * other program types and other attach points report -ENOSYS, because a
 * half-working map or helper would be worse than a clean "not here".
 *
 * See src/kernel/bpf.c for the interpreter, the load-time checks and the
 * honest statement of what the checker does *not* prove.
 */
#ifndef GNUCOS_BPF_H
#define GNUCOS_BPF_H

#include <stdint.h>

#include <gnos/vfs.h>
#include <gnos/proc.h>

/* ---- uapi values this slice understands --------------------------------- */
#define BPF_PROG_TYPE_CGROUP_DEVICE 15

#define BPF_CGROUP_DEVICE 6 /* attach_type for PROG_ATTACH/PROG_QUERY */

/* bpf_cgroup_dev_ctx.access_type is (access << 16) | type. */
#define BPF_DEVCG_DEV_BLOCK 1
#define BPF_DEVCG_DEV_CHAR  2
#define BPF_DEVCG_ACC_MKNOD 1
#define BPF_DEVCG_ACC_READ  2
#define BPF_DEVCG_ACC_WRITE 4

/* Mount-time probe: always 0, kept so main.c has something to call in the
 * same place the other subsystems' init hooks live. */
int bpf_init(void);

/*
 * Device-open gate.  Called from vfs_file_open() for every character or
 * block node that carries an rdev, before a handle is handed out.  Walks
 * the caller's cgroup chain from the leaf to the root; every cgroup with a
 * device program attached gets a vote, and the first "deny" (program
 * returns 0) wins with -E_PERM.  Returns 0 when nothing is attached, which
 * is the overwhelmingly common case and costs one branch.
 */
int bpf_device_guard(const vfs_node_t *node, const char *path, int open_flags);

/* Boot-time proof that the interpreter, the attach bookkeeping and the gate
 * all work: loads a deny-1:3 program, checks three verdicts, enforces and
 * detaches.  Prints "BPF: ... self-test PASS/FAIL". */
int bpf_selftest(void);

#endif /* GNUCOS_BPF_H */
