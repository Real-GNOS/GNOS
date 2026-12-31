/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cgroup_internal.h - shared state for the cgroup core, controllers and
 * cgroupfs.  Not a public interface; include cgroup.h from callers outside
 * src/kernel/cgroup/.
 */
#ifndef GNOS_CGROUP_INTERNAL_H
#define GNOS_CGROUP_INTERNAL_H

#include <stdint.h>

#include <gnos/cgroup.h>
#include <gnos/smp.h> /* spinlock_t for the cgroup lock (stage 2) */

typedef struct cgroup {
    int  parent;      /* cg slot; -1 for the root */
    int  first_child; /* child slots, singly linked */
    int  next_sibling;
    char name[CG_NAME_MAX + 1];

    uint32_t weight;      /* cpu.weight, 1..10000 */
    int32_t  latency;     /* cpu.latency, CG_LATENCY_MIN..CG_LATENCY_MAX */
    uint32_t subtree_ctl; /* controllers enabled for our children */

    /* ---- cpu accounting (real ticks; SCHED_HZ = 100) ----------------- */
    uint64_t usage_total;     /* lifetime CPU of the subtree, for cpu.stat */
    uint64_t used_period;     /* CPU used since period_start */
    uint64_t period_start;    /* tick the current period began on */
    uint32_t period_ticks;    /* period length, in ticks */
    uint64_t quota_ticks;     /* cpu.max quota in ticks; 0 = unlimited */
    int      throttled;       /* quota exhausted until the period rolls over */
    uint64_t throttle_start;  /* tick throttling began */
    uint64_t throttled_total; /* ticks spent throttled, for cpu.stat */
    uint32_t nr_throttled;    /* times the quota has been exhausted */

    /* ---- pids / freezer / events -------------------------------------- */
    int nprocs;         /* direct member tasks */
    int pids_max;       /* subtree task cap; -1 = unlimited */
    int frozen;         /* cgroup.freeze state for this node */
    int populated;      /* cached: subtree has at least one task */
    int events_pending; /* cgroup.events changed since last read */

    /* ---- cgroup.kill --------------------------------------------------- */
    /* Number of SIGKILL rounds this cgroup has issued.  Not a Linux field;
     * it exists so a write to cgroup.kill is observably idempotent (kill of
     * an empty subtree does nothing) while still letting a trace see that
     * the write landed. */
    uint32_t kill_seq;

    /* ---- cgroup.type --------------------------------------------------- */
    /* 0 = "domain" (the usual case), 1 = "domain threaded" (this cgroup was
     * converted to a threaded subtree root), 2 = "threaded" (member of one).
     * GNOS keeps thread-group members in one cgroup, so 1 and 2 behave
     * alike at the filesystem level except for the string rendered. */
    uint8_t type_mode;

    /* ---- cgroup.max.depth / cgroup.max.descendants --------------------- */
    int32_t max_depth; /* CG_LIMIT_MAX (-1) = unlimited */
    int32_t max_desc;  /* CG_LIMIT_MAX (-1) = unlimited */

    /* ---- cpuset -------------------------------------------------------- */
    /* cpuset.cpus / cpuset.mems as written; 0 = "inherit from the parent".
     * The effective value is recomputed by walking the chain, never cached,
     * so a parent's change is visible to a child that has not written its
     * own mask. */
    uint32_t cpus_allowed;
    uint32_t mems_allowed;

    /* ---- cgroup.pressure (PSI, "some" line only) ----------------------- */
    /* Exponential moving averages in units of percent*100 (0..10000) plus
     * the cumulative stall time.  Sampled once per PSI_WINDOW_TICKS by the
     * timer tick; "some" means at least one task in the subtree was
     * runnable but not running, i.e. the subtree wanted more CPU than the
     * cpuset gave it. */
    uint32_t psi_avg10;   /* last ~10 s */
    uint32_t psi_avg60;   /* last ~60 s */
    uint32_t psi_avg300;  /* last ~300 s */
    uint64_t psi_total;   /* cumulative stalled usec */
    uint8_t  psi_last;    /* last window's sample (0/1) */

    /* ---- memory (real accounting with hierarchical charging) ---------- */
    uint64_t mem_max;   /* bytes; ~0ULL = unlimited */
    uint64_t mem_bytes; /* directly charged bytes (this cgroup only;
                         * subtree total = sum of all descendants) */
    uint64_t mem_anon;  /* anonymous pages charged (for memory.stat) */
    uint64_t mem_file;  /* file-backed pages charged (for memory.stat) */

    /* Tasks parked (WAIT_CGROUP) until this cgroup's period rolls over.
     * pid-based singly linked list through proc_t.cg_park_next. */
    int park_head;

    /* bpf device filter: prog_id + 1 of the BPF_PROG_TYPE_CGROUP_DEVICE
     * program attached here, 0 = none.  Encoded as id+1 so a zeroed static
     * table means "nothing attached" without an init pass.  The cgroup pool
     * never reuses a slot within a boot, which is what lets the device-open
     * path walk the parent chain without the scheduler lock. */
    int bpf_dev_prog;

    int live;
} cgroup_t;

extern cgroup_t g_cgs[MAX_CGS];
extern int      g_nlive; /* live cgroups, for /proc/cgroups */

/* cgroup.pressure is sampled once every PSI_WINDOW_TICKS scheduler ticks
 * (SCHED_HZ 100 -> a 100 ms window).  The averages are EWMA over the three
 * Linux time constants (10 s / 60 s / 300 s) expressed in windows:
 * 100 / 600 / 3000.  Keeping the divisor a power-of-two-friendly small
 * integer keeps the update a single multiply-shift per window. */
#define PSI_WINDOW_TICKS 10
#define PSI_N10  100
#define PSI_N60  600
#define PSI_N300 3000

/* One PSI sampling pass over the whole tree.  Called from cg_tick_refresh()
 * every PSI_WINDOW_TICKS ticks with the sched lock held. */
void cg_psi_tick_locked(void);

/* Core helpers.  All of these require the scheduler lock. */
int  cg_member_count(int cg);
int  cg_subtree_tasks_locked(int cg);
int  cg_ctrl_usable(int cg, uint32_t bit);
void cg_refresh_weights_locked(void);
int  cg_move_tgid_locked(int pid, int cg);

/* cpu controller helper for a cpu.max write; caller holds the lock. */
void cg_cpu_set_max(cgroup_t *g, uint64_t quota_ticks, uint32_t period_ticks);

/* Release tasks parked on a cgroup (cpu.max period rollover or thaw).
 * Caller holds the sched lock. */
void cg_release_parked(int cg);

/* Effective freeze state (this cgroup or any ancestor).  Caller holds the
 * sched lock. */
int cg_frozen_effective(int cg);

/* Set this cgroup's freezer state and notify cgroup.events readers.  Caller
 * holds the sched lock. */
void cg_set_frozen(int cg, int frozen);

/* Stage 2 of the scheduler-lock split.  cgroup state has its own lock;
 * the order is ALWAYS sched_lock() (g_proc_lock) THEN cg_lock().  Both are
 * held on every cgroupfs entry point, so behaviour is unchanged for now --
 * stage 3 drops the outer lock from the scheduler's cgroup paths. */
void cg_lock(void);
void cg_unlock(void);

#endif /* GNOS_CGROUP_INTERNAL_H */
