/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cgroup.c - Linux-style control groups, v2 (unified) hierarchy. (GPLv2)
 *
 * The implementation is split by responsibility:
 *   cgroup.c       tree, weights, membership, procfs ABI
 *   cgroup_cpu.c   cpu.max accounting and throttling
 *   cgroup_mem.c   hierarchical memory charge/discharge
 *   cgroup_fs.c    cgroupfs directories and control files
 *
 * One global tree of cgroups.  Directories in the mounted cgroupfs create
 * child cgroups; control files in a directory expose the state of the cpu,
 * pids and memory controllers for the tasks in that cgroup's subtree.
 *
 * Controller semantics follow cgroup v2:
 *   - controllers are enabled level by level through cgroup.subtree_control
 *     ("+cpu", "-pids", ...).  The root starts with every controller enabled
 *     (a convenience: on Linux the root starts empty and the init system
 *     enables them after moving itself into a leaf), so the tree is usable
 *     the moment /sys/fs/cgroup appears.  Disabling one recursively clears
 *     it from every descendant's subtree_control, and controller files
 *     disappear from a directory once the controller is no longer usable
 *     on it (enabled all the way down from the root).
 *   - enabling a controller on a non-root cgroup is refused while that
 *     cgroup still holds member tasks (the "no internal processes" rule).
 *   - the pids controller counts every live task in a subtree and refuses
 *     forks/moves past pids.max with -E_AGAIN, exactly like Linux.
 *   - the cpu controller has both halves Linux v2 has: cpu.weight is a
 *     hierarchical share that the scheduler turns into proportional CPU
 *     time, and cpu.max is a quota/period cap enforced by throttling.
 *   - the memory controller tracks resident bytes of member address spaces
 *     through hierarchical charge/uncharge hooks in the VMM: every page
 *     allocated for a cgroup member is charged up the ancestor chain, and
 *     every page freed is discharged.  memory.max is enforced at charge
 *     time -- an allocation that would push any ancestor past its limit is
 *     refused with -ENOMEM.  memory.current reads the per-cgroup counter
 *     directly (no proc-table scan).  memory.stat reports the anon/file
 *     breakdown maintained alongside the byte counter.
 *
 * Locking: all cgroup state lives under the scheduler's run-queue lock
 * (g_proc_lock, taken through sched_lock()/sched_unlock()).  The scheduler
 * charge hooks run with that lock already held, so they never take it
 * themselves; every entry point from outside (the cgroupfs node ops, the
 * procfs generators, mount-time init) takes it for the duration of its
 * work.  Nothing under this lock may sleep or take the BKL.
 */
#include <stdint.h>

#include <gnos/cgroup_internal.h>
#include <gnos/kstring.h>

cgroup_t g_cgs[MAX_CGS];
int      g_nlive; /* live cgroups, for /proc/cgroups */

/* Stage 2: cgroup's own lock.  Every cgroupfs entry takes g_proc_lock first
 * and cg_lock second, so the order is uniform and no existing caller's
 * behaviour changes.  Stage 3 will remove g_proc_lock from these paths. */
spinlock_t g_cg_lock;

void cg_lock(void)
{
    spin_lock_irq(&g_cg_lock);
}

void cg_unlock(void)
{
    spin_unlock_irq(&g_cg_lock);
}

/* ------------------------------------------------------------------ */
/* Raw tree walks (caller holds the sched lock)                       */
/* ------------------------------------------------------------------ */

int cg_live(int cg)
{
    return cg >= 0 && cg < MAX_CGS && g_cgs[cg].live;
}

int cg_parent(int cg)
{
    return cg_live(cg) ? g_cgs[cg].parent : -1;
}

int cg_child(int cg, int i)
{
    if (!cg_live(cg))
        return -1;
    int c = g_cgs[cg].first_child;
    while (c != -1 && i-- > 0)
        c = g_cgs[c].next_sibling;
    return (c != -1 && g_cgs[c].live) ? c : -1;
}

int cg_count(void)
{
    return g_nlive;
}

/* Direct member tasks of cg (g_procs scan; caller holds the lock). */
int cg_member_count(int cg)
{
    return g_cgs[cg].nprocs;
}

/* Live tasks in the whole subtree (pids.current; caller holds the lock). */
int cg_subtree_tasks_locked(int cg)
{
    int n = cg_member_count(cg);
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling)
        n += cg_subtree_tasks_locked(c);
    return n;
}

/* Effective freeze state: cgroup.freeze applies to the whole subtree, so a
 * child is frozen when it or any ancestor has frozen=1.  Caller holds the
 * sched lock. */
int cg_frozen_effective(int cg)
{
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (!cg_live(c))
            return 0;
        if (g_cgs[c].frozen)
            return 1;
        if (c == CG_ROOT)
            break;
    }
    return 0;
}

/* Whether p's cgroup chain is frozen (scheduler hook, lock held). */
int cg_chain_frozen(proc_t *p)
{
    if (!p || p->cg < 0)
        return 0;
    return cg_frozen_effective(p->cg);
}

/* Mark cgroup.events changed on cg and every descendant; a freeze/thaw
 * changes the effective frozen value seen by the whole subtree.  Caller
 * holds the sched lock and is responsible for one poller wake. */
static void cg_event_subtree(int cg)
{
    g_cgs[cg].events_pending = 1;
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling)
        if (g_cgs[c].live)
            cg_event_subtree(c);
}

/* Update the cached populated bit on cg's ancestor chain after membership
 * changed, marking cgroup.events and waking pollers if it flipped.  Caller
 * holds the sched lock. */
static void cg_update_populated(int cg)
{
    int changed = 0;
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (!cg_live(c))
            break;
        int populated = cg_subtree_tasks_locked(c) > 0;
        if (g_cgs[c].populated != populated) {
            g_cgs[c].populated      = populated;
            g_cgs[c].events_pending = 1;
            changed                 = 1;
        }
        if (c == CG_ROOT)
            break;
    }
    if (changed)
        sched_wake_poll_channels_locked();
}

/* Apply cgroup.freeze.  Freezing parks tasks at their next scheduling point;
 * thawing releases everything parked on this node.  Caller holds the sched
 * lock. */
void cg_set_frozen(int cg, int frozen)
{
    if (!cg_live(cg))
        return;
    frozen = !!frozen;
    if (g_cgs[cg].frozen == frozen)
        return;
    g_cgs[cg].frozen = frozen;
    cg_event_subtree(cg);
    if (!frozen)
        cg_release_parked(cg);
    sched_wake_poll_channels_locked();
}

/* Full path of cg ("/", "/a", "/a/b") into buf.  Caller holds the lock. */
static int render_path(int cg, char *buf, int cap)
{
    /* Recurse up, then copy the components down in order.  The root is the
     * only cgroup whose path is just "/". */
    if (cg == CG_ROOT) {
        if (cap > 0) {
            buf[0] = '/';
            if (cap > 1)
                buf[1] = 0;
        }
        return 1;
    }
    int  parent = g_cgs[cg].parent;
    char pbuf[GNUOS_PATH_MAX];
    int  plen = render_path(parent, pbuf, (int)sizeof(pbuf));
    if (plen <= 0)
        return plen;
    int need = plen + 1 + (int)strlen(g_cgs[cg].name) + 1;
    if (need > cap)
        return -E_NOSPC;
    int o = 0;
    if (plen > 1) { /* "/a" -> copy "a"; root adds nothing */
        memcpy(buf, pbuf + 1, (size_t)(plen - 1));
        o = plen - 1;
    }
    buf[o++]      = '/';
    const char *n = g_cgs[cg].name;
    while (*n)
        buf[o++] = *n++;
    buf[o] = 0;
    return o;
}

int cg_path(int cg, char *buf, int cap)
{
    sched_lock();
    cg_lock();
    int r = (cg_live(cg) || cg == CG_ROOT) ? render_path(cg, buf, cap) : -E_NOENT;
    cg_unlock();
    sched_unlock();
    return r;
}
/* ------------------------------------------------------------------ */
/* Controllers and weights (caller holds the sched lock)              */
/* ------------------------------------------------------------------ */

/* Is controller `bit` usable on cg?  It must be enabled in the
 * subtree_control of every ancestor from cg's parent up to (and including)
 * the root.  The root itself always sees every controller. */
int cg_ctrl_usable(int cg, uint32_t bit)
{
    if (cg == CG_ROOT)
        return 1;
    for (int c = g_cgs[cg].parent; c != -1; c = g_cgs[c].parent) {
        if (!(g_cgs[c].subtree_ctl & bit))
            return 0;
        if (c == CG_ROOT)
            break;
    }
    return 1;
}

uint32_t cg_controllers(int cg)
{
    sched_lock();
    cg_lock();
    uint32_t m = 0;
    if (cg_live(cg)) {
        for (int k = 0; k < CG_NCTRLS; k++)
            if (cg_ctrl_usable(cg, CG_CTRL_BIT(k)))
                m |= CG_CTRL_BIT(k);
    }
    cg_unlock();
    sched_unlock();
    return m;
}

uint32_t cg_subtree(int cg)
{
    sched_lock();
    cg_lock();
    uint32_t m = cg_live(cg) ? g_cgs[cg].subtree_ctl : 0;
    cg_unlock();
    sched_unlock();
    return m;
}

uint32_t cg_weight(int cg)
{
    sched_lock();
    cg_lock();
    uint32_t w = (cg_live(cg) && cg != CG_ROOT) ? g_cgs[cg].weight : CG_WEIGHT_DEFAULT;
    cg_unlock();
    sched_unlock();
    return w;
}

/* Hierarchical effective weight of cg, in CG_NICE0 units.  Each level of
 * the tree that has the cpu controller enabled splits that level's share of
 * the CPU among its children in proportion to their weights, so a task's
 * effective weight is the product of the (child-weight / siblings-sum)
 * ratios along its path -- the same decomposition Linux computes with
 * calc_group_shares().  Caller holds the sched lock. */
static uint32_t eff_weight(int cg)
{
    if (!cg_live(cg))
        return CG_NICE0;

    uint64_t eff = CG_NICE0;
    int      cur = cg;
    while (cur != CG_ROOT) {
        int pa = g_cgs[cur].parent;
        if (pa == -1 || (g_cgs[pa].subtree_ctl & CG_CTRL_BIT(CG_CTRL_CPU))) {
            /* Sibling weights are relative to each other at this level;
             * a lone child inherits its parent's whole share. */
            uint64_t sum = 0;
            for (int s = g_cgs[pa].first_child; s != -1; s = g_cgs[s].next_sibling)
                if (g_cgs[s].live)
                    sum += g_cgs[s].weight;
            if (sum == 0)
                sum = 1;
            eff = eff * g_cgs[cur].weight / sum;
            if (eff < CG_EFF_MIN)
                eff = CG_EFF_MIN;
            if (eff > CG_EFF_MAX)
                eff = CG_EFF_MAX;
        }
        cur = pa;
    }
    return (uint32_t)eff;
}

uint32_t cg_eff_weight(int cg)
{
    sched_lock();
    cg_lock();
    uint32_t w = eff_weight(cg);
    cg_unlock();
    sched_unlock();
    return w;
}

/* Effective cpu.latency of cg: the most latency-sensitive (maximum) value
 * on the path from cg up to and including the root.  CG_LATENCY_MIN (0, the
 * default) is the neutral element, so an ancestor with no explicit setting
 * never makes a descendant more sensitive than its own value.  Caller holds
 * the sched lock. */
int32_t cg_eff_latency_locked(int cg)
{
    if (!cg_live(cg))
        return CG_LATENCY_DEFAULT;
    int32_t eff = CG_LATENCY_MIN;
    for (int c = cg; c != -1 && cg_live(c); c = g_cgs[c].parent) {
        if (g_cgs[c].latency > eff)
            eff = g_cgs[c].latency;
    }
    return eff;
}

int32_t cg_eff_latency(int cg)
{
    sched_lock();
    cg_lock();
    int32_t v = cg_eff_latency_locked(cg);
    cg_unlock();
    sched_unlock();
    return v;
}

/* Recompute the cached scheduler weight of every live task.  Cheap enough
 * to run after any topology/weight change: one pass over the proc table,
 * each entry a short walk up its cgroup chain.  Caller holds the lock. */
void cg_refresh_weights_locked(void)
{
    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *p = proc_at(i);
        if (p->state == PROC_UNUSED || p->cg < 0)
            continue;
        p->sched_weight = eff_weight(p->cg);
    }
}

void cg_refresh_weights(void)
{
    sched_lock();
    cg_lock();
    cg_refresh_weights_locked();
    cg_unlock();
    sched_unlock();
}
/* ------------------------------------------------------------------ */
/* Membership (caller holds the sched lock)                           */
/* ------------------------------------------------------------------ */

/* Enforce pids.max along cg's whole ancestor chain: adding one task to cg
 * also adds it to every ancestor's subtree.  Returns -E_AGAIN when any
 * level is at its cap. */
static int pids_allow_one(int cg)
{
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (g_cgs[c].pids_max >= 0 && cg_subtree_tasks_locked(c) >= g_cgs[c].pids_max) {
            extern void dbg_puts(const char *);
            extern void dbg_puts_dec(uint32_t);
            dbg_puts("PIDS: deny c=");
            dbg_puts_dec((uint32_t)c);
            dbg_puts(" max=");
            dbg_puts_dec((uint32_t)g_cgs[c].pids_max);
            dbg_puts(" tasks=");
            dbg_puts_dec((uint32_t)cg_subtree_tasks_locked(c));
            dbg_puts("\r\n");
            return -E_AGAIN;
        }
        if (c == CG_ROOT)
            break;
    }
    return 0;
}

int cg_attach_new(proc_t *p, int cg)
{
    sched_lock();
    cg_lock();
    int r;
    if (!p || p->cg != -1 || !cg_live(cg)) {
        r = -E_INVAL;
    } else if ((r = pids_allow_one(cg)) != 0) {
        /* keep p unattached */
    } else {
        p->cg           = cg;
        p->sched_weight = eff_weight(cg);
        g_cgs[cg].nprocs++;
        cg_update_populated(cg);
        /* Propagate the cgroup to the address space so the VMM memory
         * controller can charge page allocations against the right tree. */
        if (p->as)
            p->as->cg = cg;
        r = 0;
    }
    cg_unlock();
    sched_unlock();
    return r;
}

void cg_detach(proc_t *p)
{
    if (!p)
        return;
    sched_lock();
    cg_lock();
    if (p->cg >= 0 && p->cg < MAX_CGS && g_cgs[p->cg].live) {
        if (g_cgs[p->cg].nprocs > 0)
            g_cgs[p->cg].nprocs--;
        cg_update_populated(p->cg);
    }
    p->cg           = -1;
    p->cg_park_next = -1;
    cg_unlock();
    sched_unlock();
}

/* Lock-free body of cg_move_tgid; caller holds the sched lock. */
int cg_move_tgid_locked(int pid, int cg)
{
    if (!cg_live(cg))
        return -E_NOENT;

    /* Writing a thread id moves the whole thread group; find its leader. */
    proc_t *leader = NULL;
    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *q = proc_at(i);
        if (q->state == PROC_UNUSED)
            continue;
        if (q->pid == pid) {
            leader = q;
            break;
        }
    }
    if (!leader)
        return -E_SRCH;
    int tgid = leader->tgid;

    /* Count how many live members of the group will actually move. */
    int moving = 0;
    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *q = proc_at(i);
        if (q->state == PROC_UNUSED || q->tgid != tgid)
            continue;
        if (q->cg >= 0 && q->cg != cg)
            moving++;
    }
    if (moving == 0)
        return 0; /* already all here */

    /* The destination chain must fit `moving` more tasks. */
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (g_cgs[c].pids_max >= 0 && cg_subtree_tasks_locked(c) + moving > g_cgs[c].pids_max)
            return -E_AGAIN;
        if (c == CG_ROOT)
            break;
    }

    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *q = proc_at(i);
        if (q->state == PROC_UNUSED || q->tgid != tgid)
            continue;
        if (q->cg >= 0 && q->cg != cg) {
            int old_cg = q->cg;
            g_cgs[old_cg].nprocs--;
            cg_update_populated(old_cg);
            q->cg = cg;
            g_cgs[cg].nprocs++;
            cg_update_populated(cg);
        }
        q->sched_weight = eff_weight(cg);
        /* Propagate the new cgroup to shared address spaces. */
        if (q->as)
            q->as->cg = cg;
    }
    return 0;
}

int cg_move_tgid(int pid, int cg)
{
    sched_lock();
    cg_lock();
    int r = cg_move_tgid_locked(pid, cg);
    cg_unlock();
    sched_unlock();
    return r;
}

/* Move exactly one task into cg without touching its thread-group siblings.
 * This is the cgroup.threads write path; the caller has already checked
 * Linux's precondition that the task's thread group lives in cg.  Caller
 * holds the sched lock. */
int cg_move_proc_locked(proc_t *q, int cg)
{
    if (!cg_live(cg))
        return -E_NOENT;
    if (!q || q->state == PROC_UNUSED)
        return -E_SRCH;
    if (q->cg == cg)
        return 0;
    /* pids.max of every cgroup that would gain this task. */
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (g_cgs[c].pids_max >= 0 &&
            cg_subtree_tasks_locked(c) + 1 > g_cgs[c].pids_max)
            return -E_AGAIN;
        if (c == CG_ROOT)
            break;
    }
    if (q->cg >= 0) {
        int old = q->cg;
        g_cgs[old].nprocs--;
        cg_update_populated(old);
    }
    q->cg = cg;
    g_cgs[cg].nprocs++;
    cg_update_populated(cg);
    q->sched_weight = eff_weight(cg);
    if (q->as)
        q->as->cg = cg;
    return 0;
}

int cg_member_pid(int cg, int i)
{
    sched_lock();
    cg_lock();
    int found = -1;
    if (cg_live(cg)) {
        for (int k = 0; k < proc_capacity(); k++) {
            proc_t *q = proc_at(k);
            if (q->state == PROC_UNUSED || q->cg != cg)
                continue;
            if (i-- == 0) {
                found = q->pid;
                break;
            }
        }
    }
    cg_unlock();
    sched_unlock();
    return found;
}

int cg_subtree_tasks(int cg)
{
    sched_lock();
    cg_lock();
    int n = cg_live(cg) ? cg_subtree_tasks_locked(cg) : 0;
    cg_unlock();
    sched_unlock();
    return n;
}
/* cgroup v2 exposes one hierarchy; /proc/cgroups reports the single
 * hierarchy with all three controllers on it. */
int cg_proc_cgroup_line(proc_t *p, char *buf, int cap)
{
    if (!p || cap <= 0)
        return -E_INVAL;
    sched_lock();
    cg_lock();
    int len;
    if (p->cg >= 0 && cg_live(p->cg)) {
        char path[GNUOS_PATH_MAX];
        int  plen = render_path(p->cg, path, (int)sizeof(path));
        if (plen < 0) {
            cg_unlock();
            sched_unlock();
            return plen;
        }
        const char *prefix = "0::";
        int         need   = 3 + plen + 2; /* "0::" + path + '\n' + NUL */
        if (need > cap) {
            cg_unlock();
            sched_unlock();
            return -E_NOSPC;
        }
        memcpy(buf, prefix, 3);
        memcpy(buf + 3, path, (size_t)plen);
        buf[3 + plen]     = '\n';
        buf[3 + plen + 1] = 0;
        len               = 3 + plen + 1;
    } else {
        /* unattached (zombie): report the root */
        if (cap < 4) {
            cg_unlock();
            sched_unlock();
            return -E_NOSPC;
        }
        memcpy(buf, "0::/\n", 5);
        len = 4;
    }
    cg_unlock();
    sched_unlock();
    return len;
}

/* ------------------------------------------------------------------ */
/* Tree geometry, limits and the cpuset controller                    */
/* ------------------------------------------------------------------ */

int cg_depth_locked(int cg)
{
    int d = 0;
    for (int c = g_cgs[cg].parent; c != -1; c = g_cgs[c].parent) {
        d++;
        if (c == CG_ROOT)
            break;
    }
    return d;
}

int cg_descendants_locked(int cg)
{
    int n = 0;
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling)
        if (g_cgs[c].live)
            n += 1 + cg_descendants_locked(c);
    return n;
}

/* Deepest level below cg (0 when cg has no children).  A max.depth write
 * smaller than this would leave the tree violating its own limit, so it is
 * refused -- the same reason Linux returns -EBUSY there. */
int cg_subtree_max_depth_locked(int cg)
{
    int m = 0;
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling) {
        if (!g_cgs[c].live)
            continue;
        int d = 1 + cg_subtree_max_depth_locked(c);
        if (d > m)
            m = d;
    }
    return m;
}

/* Would creating one more child under `cg` break max.depth or
 * max.descendants on cg or any ancestor?  cgroup v2 makes the limit apply
 * to the whole subtree that owns it, so every level between the new node
 * and the root has to agree.  Caller holds the sched lock. */
int cg_limit_check_locked(int cg)
{
    if (!cg_live(cg))
        return -E_NOENT;
    int new_depth = cg_depth_locked(cg) + 1;
    for (int a = cg; a != -1; a = g_cgs[a].parent) {
        if (!cg_live(a))
            break;
        if (g_cgs[a].max_depth != CG_LIMIT_MAX &&
            new_depth - cg_depth_locked(a) > g_cgs[a].max_depth)
            return -E_NOSPC;
        if (g_cgs[a].max_desc != CG_LIMIT_MAX &&
            cg_descendants_locked(a) + 1 > g_cgs[a].max_desc)
            return -E_NOSPC;
        if (a == CG_ROOT)
            break;
    }
    return 0;
}

uint32_t cg_cpus_locked(int cg)
{
    return cg_live(cg) ? g_cgs[cg].cpus_allowed : 0;
}

/* cpuset.cpus effective value: intersect every non-empty level from cg up to
 * the root.  An empty level inherits its parent, and an empty chain means the
 * machine's full set, which is exactly Linux's rule.  Never returns 0. */
uint32_t cg_eff_cpus_locked(int cg)
{
    uint32_t acc = 0;
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (!cg_live(c))
            break;
        if (g_cgs[c].cpus_allowed)
            acc = acc ? (acc & g_cgs[c].cpus_allowed) : g_cgs[c].cpus_allowed;
        if (c == CG_ROOT)
            break;
    }
    uint32_t all = proc_cpu_mask_all();
    return acc ? (acc & all) : all;
}

uint32_t cg_eff_mems_locked(int cg)
{
    uint32_t acc = 0;
    for (int c = cg; c != -1; c = g_cgs[c].parent) {
        if (!cg_live(c))
            break;
        if (g_cgs[c].mems_allowed)
            acc = acc ? (acc & g_cgs[c].mems_allowed) : g_cgs[c].mems_allowed;
        if (c == CG_ROOT)
            break;
    }
    return acc ? acc : 1u; /* UMA: node 0 is the only node there is */
}

/* Push the effective cpuset.cpus of `cg` into the scheduler affinity of every
 * task in its subtree.  The scheduler then honours the cpuset without any
 * further hook: proc_cpu_mask_of() is what rq_enqueue() consults.
 *
 * Note this narrows the per-task mask in place.  Linux keeps two independent
 * masks (the task's sched_setaffinity mask and the cpuset's), so widening a
 * cpuset restores a task's original affinity there; here a task that was
 * narrowed by a cpuset write stays narrow.  That asymmetry is deliberate: it
 * keeps one mask instead of two, at the cost of not being able to hand back
 * CPUs a cpuset had taken away. */
void cg_cpuset_apply_locked(int cg)
{
    if (!cg_live(cg))
        return;
    uint32_t eff = cg_eff_cpus_locked(cg);
    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *q = proc_at(i);
        if (q->state == PROC_UNUSED || q->cg < 0)
            continue;
        int in_subtree = 0;
        for (int c = q->cg; c != -1; c = g_cgs[c].parent) {
            if (c == cg) {
                in_subtree = 1;
                break;
            }
            if (c == CG_ROOT)
                break;
        }
        if (!in_subtree)
            continue;
        uint32_t m = proc_cpu_mask_of(q) & eff;
        if (m) /* never install an empty mask: it would park the task */
            proc_set_cpu_mask(q, m);
    }
}

/* cgroup.kill: SIGKILL every task in the subtree.  Returns the number of
 * tasks that were signalled.  Caller holds the sched lock. */
int cg_kill_subtree_locked(int cg)
{
    if (!cg_live(cg))
        return -E_NOENT;
    int n = 0;
    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *q = proc_at(i);
        if (q->state == PROC_UNUSED || q->cg < 0)
            continue;
        int in_subtree = 0;
        for (int c = q->cg; c != -1; c = g_cgs[c].parent) {
            if (c == cg) {
                in_subtree = 1;
                break;
            }
            if (c == CG_ROOT)
                break;
        }
        if (!in_subtree)
            continue;
        proc_signal(q, SIGKILL);
        n++;
    }
    if (cg_live(cg))
        g_cgs[cg].kill_seq++;
    return n;
}

/* ------------------------------------------------------------------ */
/* cgroup.pressure: one PSI window per call                           */
/* ------------------------------------------------------------------ */

/* "some" pressure for a cgroup means at least one task in its subtree was
 * sitting in the run queue without a CPU to run on.  GNOS has no per-task
 * run-queue wait accounting, so this samples the state at the window
 * boundary: a subtree counts as pressured when the number of PROC_READY
 * (runnable, not running) tasks in it is at least the number of CPUs its
 * cpuset allows.  That is the same quantity Linux reports, measured at
 * 100 ms instead of continuously.
 *
 * The three averages are EWMA with the Linux constants expressed in windows
 * (10 s / 60 s / 300 s at 100 ms = 100 / 600 / 3000).  Using signed deltas
 * keeps the arithmetic correct when the sample drops below the average. */
void cg_psi_tick_locked(void)
{
    static int32_t ready[MAX_CGS];

    memset(ready, 0, sizeof(ready));
    for (int i = 0; i < proc_capacity(); i++) {
        proc_t *q = proc_at(i);
        if (q->state != PROC_READY || q->cg < 0)
            continue;
        for (int c = q->cg; c != -1; c = g_cgs[c].parent) {
            if (!cg_live(c))
                break;
            ready[c]++;
            if (c == CG_ROOT)
                break;
        }
    }

    for (int i = 0; i < MAX_CGS; i++) {
        cgroup_t *g = &g_cgs[i];
        if (!g->live)
            continue;
        uint32_t mask = cg_eff_cpus_locked(i);
        int      ncpu = 0;
        for (uint32_t m = mask; m; m >>= 1)
            ncpu += (int)(m & 1u);
        int some = (ncpu > 0 && ready[i] >= ncpu) ? 1 : 0;

        g->psi_last = (uint8_t)some;
        int32_t s   = some ? 10000 : 0;
        g->psi_avg10  = (uint32_t)((int32_t)g->psi_avg10 +
                                  (s - (int32_t)g->psi_avg10) / PSI_N10);
        g->psi_avg60  = (uint32_t)((int32_t)g->psi_avg60 +
                                  (s - (int32_t)g->psi_avg60) / PSI_N60);
        g->psi_avg300 = (uint32_t)((int32_t)g->psi_avg300 +
                                  (s - (int32_t)g->psi_avg300) / PSI_N300);
        if (some)
            g->psi_total += (uint64_t)PSI_WINDOW_TICKS * 10000ULL; /* ticks -> usec */
    }
}

int cgroup_init(void)
{
    memset(g_cgs, 0, sizeof(g_cgs));

    cgroup_t *root     = &g_cgs[CG_ROOT];
    root->parent       = -1;
    root->first_child  = -1;
    root->next_sibling = -1;
    root->name[0]      = 0;
    root->weight       = CG_WEIGHT_DEFAULT;
    root->latency      = CG_LATENCY_DEFAULT;
    /* The root starts with every controller enabled for its children so the
     * hierarchy is usable immediately (see the file header). */
    root->subtree_ctl  = CG_ALL_CTRLS;
    root->period_ticks = CG_PERIOD_DEFAULT_TICKS;
    root->quota_ticks  = 0;
    root->pids_max     = -1;
    root->mem_max      = ~0ULL;
    root->max_depth    = CG_LIMIT_MAX;
    root->max_desc     = CG_LIMIT_MAX;
    root->park_head    = -1;
    root->live         = 1;
    g_nlive            = 1;
    return 0;
}
