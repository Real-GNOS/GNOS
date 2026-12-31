/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cgroup.h — Linux-style control groups, v2 (unified) layout. (GPLv2)
 *
 * A cgroup is a node in a single global hierarchy whose filesystem view
 * ("cgroup2") is mounted at /sys/fs/cgroup and mountable anywhere else by
 * name.  Directories create child cgroups; the well-known files in each
 * directory carry the controller state:
 *
 *     cgroup.procs            rw   move a thread group here by PID
 *     cgroup.threads          rw   move a single thread here by TID
 *     cgroup.controllers      ro   controllers usable on this cgroup
 *     cgroup.subtree_control  rw   +cpu / -pids ... for this cgroup's children
 *     cgroup.events           ro   populated/frozen; poll for changes
 *     cgroup.freeze           rw   1 freezes the subtree, 0 thaws it
 *     cgroup.kill             -w   SIGKILL every task in the subtree
 *     cgroup.type             rw   domain / threaded
 *     cgroup.max.depth        rw   deepest descendant level allowed below us
 *     cgroup.max.descendants  rw   cap on live descendants in our subtree
 *     cgroup.pressure         ro   PSI "some" pressure of the subtree
 *     cgroup.stat             ro   nr_descendants / nr_dying_descendants
 *     cpuset.cpus             rw   CPUs tasks in the subtree may run on
 *     cpuset.mems             rw   memory nodes the subtree may allocate from
 *     cpuset.cpus.effective   ro   cpuset.cpus intersected down the chain
 *     cpuset.mems.effective   ro   cpuset.mems intersected down the chain
 *     cpu.weight              rw   hierarchical share weight (1..10000)
 *     cpu.latency             rw   latency priority (0..19, default 0;
 *                                 higher = lower scheduling latency)
 *     cpu.max                 rw   quota/period bandwidth cap in usec
 *     cpu.stat                ro   usage_usec throttled_usec nr_throttled
 *     pids.max                rw   task-count cap ("max" = unlimited)
 *     pids.current            ro   tasks in this subtree
 *     memory.current          ro   resident bytes of member address spaces
 *     memory.max              rw   limit knob (accounting only, no reclaim)
 *     memory.stat             ro   anon/file breakdown (approximate)
 *
 * Controller files appear in a directory only while the controller is
 * enabled all the way down from the root (Linux's "no internal processes"
 * visibility rule is honoured for +cpu/-cpu subtree_control writes).
 *
 * The hierarchy is a fixed static pool, exactly like the proc table and the
 * tmpfs node pool: slots are never reused within a boot, so a vfs_node that
 * was resolved once never dangles, at the cost of leaking a few hundred
 * bytes per rmdir'd cgroup -- acceptable for one boot, and it keeps every
 * control file's priv pointer valid for as long as an fd holds it.
 *
 * Synchronisation is deliberately single-lock: every cgroup tree/state
 * mutation AND every read that renders state takes the scheduler's
 * g_proc_lock (through sched_lock()/sched_unlock() below).  The scheduler
 * already holds that lock at its charge sites, so the accounting helpers
 * here never take a lock themselves ("lock held by caller").  The one
 * per-page counter added to addrspace_t for the memory controller is
 * updated without the lock (aligned u32/u64 stores are atomic on x86-64),
 * which is good enough for statistics.
 */
#ifndef GNUCOS_CGROUP_H
#define GNUCOS_CGROUP_H

#include <stdint.h>
#include <gnos/vfs.h>
#include <gnos/proc.h>

/* ---- controllers -------------------------------------------------------- */
#define CG_CTRL_CPU    0
#define CG_CTRL_PIDS   1
#define CG_CTRL_MEM    2
#define CG_CTRL_CPUSET 3
#define CG_NCTRLS      4
#define CG_CTRL_BIT(n) (1u << (n))

#define CG_ALL_CTRLS                                                           \
    (CG_CTRL_BIT(CG_CTRL_CPU) | CG_CTRL_BIT(CG_CTRL_PIDS) |                     \
     CG_CTRL_BIT(CG_CTRL_MEM) | CG_CTRL_BIT(CG_CTRL_CPUSET))

/* ---- tree limits -------------------------------------------------------- */
#define MAX_CGS     512 /* static pool; slots are never reused */
#define CG_ROOT     0   /* the root cgroup lives at slot 0 */
#define CG_NAME_MAX 31  /* component names (VFS_NAME_MAX is 32) */

/* ---- cpu controller ------------------------------------------------------ */
#define CG_WEIGHT_MIN     1
#define CG_WEIGHT_MAX     10000
#define CG_WEIGHT_DEFAULT 100

/* cpu.latency is a latency *priority* (0..19), not a latency budget: a
 * higher value requests a shorter EEVDF slice and therefore lower
 * scheduling latency.  A task's effective value is the maximum along its
 * cgroup ancestor chain, so a latency-sensitive parent protects its whole
 * subtree (children may only become more sensitive). */
#define CG_LATENCY_MIN     0
#define CG_LATENCY_MAX     19
#define CG_LATENCY_DEFAULT 0

/* Effective weight of a default (weight 100) task, the NICE_0 anchor every
 * virtual-time accounting rate is scaled against. */
#define CG_NICE0 1024

/* Bounds on the hierarchical effective weight a task can end up with.
 * 16 is ~1/64 of a default task, 262144 is 256x one; both keep the
 * fixed-point virtual-time deltas at least 1 unit per scheduler tick and
 * stop a deep, hostile hierarchy from overflowing the u64 clocks. */
#define CG_EFF_MIN 16
#define CG_EFF_MAX 262144

/* Controller timers are quantised to scheduler ticks (SCHED_HZ = 100).
 * cpu.max defaults to unlimited; when a quota is written the period
 * defaults to 100000 usec == 10 ticks, the Linux default. */
#define CG_PERIOD_DEFAULT_TICKS 10

/* ---- cpuset controller --------------------------------------------------- */
/* cpuset.cpus / cpuset.mems are machine-wide masks that bind tighter as you
 * descend: a level's effective set is the intersection of its own set with
 * its parent's effective set.  An empty set at any level means "inherit the
 * parent"; an empty chain means "every CPU the machine has".  The mask is a
 * u32, matching proc_cpu_mask_all()/proc_set_cpu_mask() so a cpuset write
 * can be pushed straight into the scheduler's affinity. */
#define CG_CPUSET_MAX_CPUS 32

/* The machine is UMA, so exactly one memory node exists (node 0) and
 * cpuset.mems can only ever name it. */
#define CG_CPUSET_MEM_NODES 1

/* ---- cgroup.max.depth / cgroup.max.descendants --------------------------- */
/* -1 means "max": no limit.  max.depth counts levels below the cgroup that
 * owns it (a cgroup with max.depth=0 may not create children), and
 * max.descendants caps the live descendant count of the whole subtree.  A
 * mkdir that would violate either limit on any ancestor fails with -E_NOSPC,
 * the same errno Linux uses. */
#define CG_LIMIT_MAX (-1)

/* ---- exported tree shape (read-only) ------------------------------------ */
int cgroup_init(void);
int cg_count(void); /* live cgroups, for /proc/cgroups */

/* Enumerate a cgroup's children: return the child index at 0-based slot
 * `i`, or -1 when exhausted.  Caller holds the sched lock. */
int cg_child(int cg, int i);
int cg_parent(int cg);
int cg_live(int cg);

/* Path of a cgroup ("/" for the root, "/a/b" otherwise) rendered into buf.
 * Returns the length.  Caller holds the sched lock. */
int cg_path(int cg, char *buf, int cap);

/* Controllers currently usable on cg (enabled all the way from the root),
 * as a CG_CTRL_BIT mask; plus which of them are enabled for cg's own
 * children (cg's subtree_control).  Caller holds the sched lock. */
uint32_t cg_controllers(int cg);
uint32_t cg_subtree(int cg);

/* Weight and the effective (hierarchical) weight of a task in this cgroup;
 * used by the scheduler's charge hook.  Caller holds the sched lock. */
uint32_t cg_weight(int cg);
uint32_t cg_eff_weight(int cg);

/* ---- cpuset ------------------------------------------------------------- */
/* The raw mask written to cpuset.cpus (0 = "inherit from the parent"), and
 * the effective mask after intersecting down the chain (never 0: an empty
 * chain falls back to every online CPU).  Caller holds the sched lock. */
uint32_t cg_cpus_locked(int cg);
uint32_t cg_eff_cpus_locked(int cg);
/* Effective memory-node mask; always node 0 on this UMA machine. */
uint32_t cg_eff_mems_locked(int cg);
/* Re-derive the effective mask for cg's subtree and push it into the
 * scheduler affinity of every member task.  Caller holds the sched lock. */
void cg_cpuset_apply_locked(int cg);

/* ---- tree geometry and limits ------------------------------------------- */
/* Levels below the root (root = 0). */
int cg_depth_locked(int cg);
/* Live descendants of cg (not counting cg itself). */
int cg_descendants_locked(int cg);
/* Deepest level below cg (0 when cg has no children). */
int cg_subtree_max_depth_locked(int cg);
/* Whether adding one more child level under cg would violate max.depth or
 * max.descendants on cg or any ancestor.  Returns 0 when it is allowed. */
int cg_limit_check_locked(int cg);

/* ---- cgroup.kill -------------------------------------------------------- */
/* SIGKILL every live task in cg's subtree, children included.  Returns the
 * number of tasks signalled, or a negative errno.  Caller holds the sched
 * lock. */
int cg_kill_subtree_locked(int cg);

/* Effective (hierarchical) cpu.latency of a task in this cgroup: the
 * maximum (most latency-sensitive) value along the ancestor chain.  The
 * _locked form is for the scheduler, which already holds g_proc_lock. */
int32_t cg_eff_latency(int cg);
int32_t cg_eff_latency_locked(int cg);

/* ---- lifecycle ---------------------------------------------------------- */

/* Attach a freshly created process (never attached before) to cgroup `cg`.
 * Enforces the pids controller: returns 0, or -E_AGAIN when the subtree is
 * at its pids.max.  Caller holds the sched lock; p->cg must be -1. */
int cg_attach_new(proc_t *p, int cg);

/* Detach a process that is leaving (exit).  Caller holds the sched lock;
 * p->cg is reset to -1. */
void cg_detach(proc_t *p);

/* Move the thread group containing pid `pid` into cgroup `cg`.  Returns 0
 * or a negative errno.  pids.max of the destination is enforced. */
int cg_move_tgid(int pid, int cg);

/* Move exactly one task into `cg` (the cgroup.threads write path); the
 * caller has already verified that the task's thread group lives there.
 * Caller holds the sched lock. */
int cg_move_proc_locked(proc_t *q, int cg);

/* Recompute every task's cached effective weight after a weight write,
 * mkdir/rmdir or subtree_control change.  Caller holds the sched lock. */
void cg_refresh_weights(void);

/* ---- scheduler hooks (caller holds g_proc_lock) -------------------------- */

/* Charge `used` real ticks of CPU time to every cgroup on p's path (the
 * chain from p's leaf to the root).  Maintains usage accounting and the
 * cpu.max budget; returns 1 when the leaf chain is throttled right now
 * (the caller should not leave p runnable), 0 otherwise. */
int cg_charge_runtime(proc_t *p, uint64_t used);

/* Whether p's cgroup chain is currently throttled. */
int cg_chain_throttled(proc_t *p);

/* Whether p's cgroup chain is currently frozen by cgroup.freeze. */
int cg_chain_frozen(proc_t *p);

/* Park a runnable-but-throttled-or-frozen task: mark it BLOCKED
 * (WAIT_CGROUP) and link it on the root-most throttled/frozen cgroup's
 * parked list so the period rollover or thaw can release it.  Caller holds
 * the sched lock. */
void cg_park(proc_t *p);

/* Roll over exhausted periods and release anything parked on them.  Called
 * from the timer tick with the sched lock held. */
void cg_tick_refresh(void);

/* ---- memory hooks (called from VMM fault/alloc/unmap paths) --------------- */

/* Charge `bytes` resident memory to every cgroup on `cg`'s ancestor chain.
 * Returns 0 on success, -ENOMEM when any ancestor would exceed its
 * memory.max.  Caller must hold the BKL (already held at every call site).
 * When this returns 0, the caller MUST later call cg_mem_discharge() with
 * the same bytes when the pages are freed. */
int cg_mem_charge(int cg, uint64_t bytes);

/* Discharge (un-charge) `bytes` from every cgroup on `cg`'s ancestor chain.
 * Called when resident pages are freed or an address space is destroyed. */
void cg_mem_discharge(int cg, uint64_t bytes);

/* ---- cgroupfs ------------------------------------------------------------ */
/* Path relative to the cgroupfs mount root (always starts with '/') is
 * resolved/enumerated exactly like the tmpfs calls of the same shape. */
int cgfs_resolve(const char *rel, vfs_node_t *out);
int cgfs_readdir(const char *rel, uint32_t index, char *name, uint8_t *type);
int cgfs_mkdir(const char *rel);
int cgfs_rmdir(const char *rel);
#ifdef SYSTRACE
void cgfs_selftest(void);
#endif

/* ---- per-process queries (procfs) ---------------------------------------- */
/* cgroup path of process `p`, e.g. "0::/a/b" (the v2 unified layout of
 * /proc/<pid>/cgroup).  Rendered into buf; returns length. */
int cg_proc_cgroup_line(proc_t *p, char *buf, int cap);
/* pid of the member task at 0-based slot `i` of cgroup `cg` (direct
 * members only), or -1.  Caller holds the sched lock. */
int cg_member_pid(int cg, int i);
/* Total live tasks in the subtree rooted at `cg` (pids.current). */
int cg_subtree_tasks(int cg);

#endif
