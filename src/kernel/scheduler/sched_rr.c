/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sched_rr.c — 通用调度核心：运行队列、锁、上下文切换、阻塞/唤醒。
 *
 * 从 proc.c 拆出的调度骨架。EEVDF 策略（treap、虚拟时钟、slice/vlag、
 * 入队/挑选）在 sched_eevdf.c；进程表、slot 位图以及 fork/exec/wait/
 * signal 仍留在 proc.c。本文件里的代码与原来的 proc.c 逐字等价，只是
 * 跨文件的符号改为 proc.h 中的共享声明。
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/proc.h>
#include <gnos/cgroup.h>
#include <gnos/timer.h>
#include <gnos/debugcon.h>
#include <gnos/syscall.h> /* posix_timers_sweep */

/* switch.asm */
extern void switch_context(uint64_t *save_rsp, uint64_t load_rsp);

/* One clean FPU/SSE state, captured once at boot, copied into every new
 * process so it starts with the default MXCSR and zeroed XMM registers. */
static void fpu_save(uint8_t *area)
{
    asm volatile("fxsave (%0)" ::"r"(area) : "memory");
}

static void fpu_load(uint8_t *area)
{
    asm volatile("fxrstor (%0)" ::"r"(area) : "memory");
}

/* ---- EEVDF run queue --------------------------------------------------
 * A binary min-heap of runnable processes keyed on virtual deadline,
 * guarded by g_proc_lock -- the one lock every core can contend for, so it
 * is held only for the few instructions of a heap step and never across a
 * context switch (see schedule()). */
spinlock_t g_proc_lock;

/* Wake generation.  Bumped on every wakeup attempt (whether or not it found a
 * task to wake), so a sleeper that had to scan a condition OUTSIDE this lock
 * can tell whether anything happened in the window between its scan and its
 * park.  poll(2) is the caller: do_ppoll walks up to 4096 descriptors, each
 * with its own probe (a tty buffer, a socket receive queue, a pipe count), and
 * cannot hold g_proc_lock across that -- a produce on another core firing in
 * between used to be a wakeup nobody was listening for yet, and the sleeper
 * then parked forever.  With the generation it re-scans instead.  Written only
 * under g_proc_lock; read lock-free (a single aligned 8-byte load). */
static volatile uint64_t g_wake_seq;

uint64_t sched_wake_seq(void)
{
    return g_wake_seq;
}

/* ---- per-CPU run queues ------------------------------------------------
 * One EEVDF run queue per core: a treap of runnable tasks keyed on
 * (virtual deadline, pid), a private virtual clock, and a placement floor.
 * Tasks are enqueued on the caller's CPU and stolen by an idle core when
 * its own queue runs dry.  All queue operations run under g_proc_lock. */
rq_t g_rqs[NR_RQ];

/* Make a brand-new process runnable.  Used by fork/clone/init so all three
 * share the "fresh task" rules. */
void proc_make_runnable(proc_t *p)
{
    spin_lock_irq(&g_proc_lock);
    enqueue_fresh(p);
    spin_unlock_irq(&g_proc_lock);
}

/* ---- cgroup-facing scheduler exports ------------------------------------
 * The cgroup module keeps its own tree and counters under g_proc_lock (see
 * cgroup.h), so it needs the lock exported, plus a runnable-maker that
 * honours the cpu.max throttle: a task whose cgroup quota is exhausted is
 * parked as WAIT_CGROUP instead of joining the queue, and the period
 * rollover (cg_tick_refresh) releases it later.  All three assume the
 * caller either holds g_proc_lock (sched_enqueue) or wants it taken
 * (sched_lock/sched_unlock). */
void sched_lock(void)
{
    spin_lock_irq(&g_proc_lock);
}

void sched_unlock(void)
{
    spin_unlock_irq(&g_proc_lock);
}

void sched_enqueue(proc_t *p)
{
    if (cg_chain_frozen(p) || cg_chain_throttled(p)) {
        cg_park(p);
        return;
    }
    enqueue_fresh(p);
}

/* Best-effort wake for the [klogd] deferred-console thread (printk.c).
 * printk() can be entered while this CPU already holds g_proc_lock, so a
 * blocking spin_lock() would deadlock and schedule() is forbidden from that
 * context.  A non-blocking acquire keeps the wake safe: a lost race is
 * harmless because printk_tick() retries on the next timer tick. */
int proc_try_wake_klogd(void *p)
{
    proc_t       *k        = (proc_t *)p;
    uint32_t      expected = 0;
    unsigned long f;

    if (!k)
        return -1;
    local_irq_save(f);
    if (!__atomic_compare_exchange_n(&g_proc_lock.v, &expected, 1u, 0, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED)) {
        local_irq_restore(f);
        return -1;
    }
    if (k->state == PROC_BLOCKED)
        sched_enqueue(k); /* caller holds g_proc_lock */
    spin_unlock(&g_proc_lock);
    local_irq_restore(f);
    return 0;
}

/*
 * Hand the current CPU to the next runnable process.  Called voluntarily
 * (sched_yield, sched_block) and from the timer interrupt (sched_tick).
 * Returns 1 if the CPU context was switched away (and this frame resumed
 * later), 0 if nothing was runnable and the caller may carry on.
 *
 * g_proc_lock is held *across* switch_context and released on the resume
 * path, Xv6-style: the parking side never runs again until another core
 * picks its process, so the release is always performed by whoever comes
 * back.  That closes the race where a task marked READY but not yet saved
 * would be picked by another core -- the picker cannot take the lock until
 * the switch that saved it has finished.
 */
/* schedule() with g_proc_lock already held: sched_block* must store
 * BLOCKED and park the stack inside one critical section, so a waker
 * (which needs the same lock) can never observe BLOCKED before
 * switch_context has saved rsp -- otherwise a second core could resume
 * the task from a stale saved_rsp and run two cores on one kernel stack.
 * Same return contract as schedule(). */
static int schedule_locked(void)
{
    proc_t *prev = cpu_self()->current;

    /* Account the outgoing task's CPU time.  Virtual time only advances
     * while a process actually runs; the idle context (prev == NULL)
     * contributes nothing.  The vruntime step is scaled by the task's
     * cgroup weight (a heavier cgroup's tasks age slower, so they are
     * picked more often), and the real ticks are also charged to the
     * cgroup's cpu.max budget. */
    if (prev) {
        uint64_t now  = timer_ticks();
        uint64_t used = now - prev->last_run_tick;
        /* prev is cpu_self()->current, so it ran on THIS core; charge its
         * time to that core's queue (not to a stale on_cpu label). */
        int      pc = (int)cpu_self()->id % NR_RQ;
        rq_t    *pq = &g_rqs[pc];
        uint64_t dv = virt_delta(used, proc_eff_weight(prev));
        prev->vruntime += dv;
        pq->vtime += used * VIRT_UNIT;
        prev->vlag          = (int64_t)pq->vtime - (int64_t)prev->vruntime;
        prev->last_run_tick = now;
        if (prev->state == PROC_RUNNING) {
            prev->state = PROC_READY;
            /* A slice that has been fully consumed earns a fresh deadline
             * when it goes back on the queue; one that still has time left
             * keeps it, so the remainder is owed to the task (EEVDF). */
            if (prev->vruntime >= prev->deadline)
                prev->deadline = prev->vruntime + prev->slice;
            /* Quota exhausted?  Park the task instead of returning it to
             * the queue; the cpu.max period rollover releases it. */
            if (cg_charge_runtime(prev, used) || cg_chain_frozen(prev) || cg_chain_throttled(prev))
                cg_park(prev);
            else {
                /* Queued ⟺ not running: drop the "on a cpu" label so the
                 * invariant holds and the picker can never run a task that
                 * is already running on another core. */
                prev->on_cpu = -1;
                rq_enqueue(pq, prev);
            }
        }
    }
    /* prev (if any) is no longer running on this core regardless of whether
     * it was re-queued or parked: clear its "on a cpu" label. */
    if (prev)
        prev->on_cpu = -1;

    /* Pick from this core's queue; an idle queue steals from the fullest
     * other one (per-CPU queues, work-stealing fallback). */
    int     mycpu = (int)cpu_self()->id % NR_RQ;
    proc_t *next  = rq_pick_dispatch(&g_rqs[mycpu]);
    if (next) {
        next->rq_cpu = mycpu;
    } else {
        rq_t *best = NULL;
        for (int i = 0; i < NR_RQ; i++) {
            if (i == mycpu)
                continue;
            if (g_rqs[i].count && (!best || g_rqs[i].count > best->count))
                best = &g_rqs[i];
        }
        if (best) {
            next = rq_pick_dispatch(best);
            if (next) {
                /* Re-base the stolen task onto this queue's clock: its
                 * vlag was finalised against the source queue's clock. */
                next->vruntime = (uint64_t)((int64_t)g_rqs[mycpu].vtime - next->vlag);
                next->rq_cpu   = mycpu;
            }
        }
    }
    /* Guard: a task whose saved return slot is 0 would make switch_context
     * ret into the null page (RING0 #PF at rip=0).  Catch it here and park
     * the task instead of crashing the kernel.  This is a functional safety
     * check, NOT a debug print, so it is compiled unconditionally -- gating
     * it behind SYSTRACE let the kernel crash/hang whenever a routine zero
     * return slot appeared (openrc's frame gets clobbered in place by its own
     * deep syscalls, so this trips on a real switch, next != prev, where the
     * saved frame is actually read).
     *
     * Only a REAL switch (next != prev) resumes next's frame, so the guard is
     * skipped on a self-repick (next == prev): there the saved frame is never
     * read. */
    if (next && next != prev) {
        uint64_t *sp     = (uint64_t *)(uintptr_t)next->saved_rsp;
        uint64_t  retrip = sp[6]; /* 6 callee-saved regs above saved_rsp */
        if (retrip == 0) {
#ifdef SYSTRACE
            dbg_puts("BADSW next='");
            dbg_puts(next->name);
            dbg_puts("' pid=");
            dbg_puts_dec((uint32_t)next->pid);
            dbg_puts(" saved_rsp=");
            dbg_puts_hex(next->saved_rsp);
            dbg_puts("\r\n");
#endif
            next->state = PROC_BLOCKED; /* don't re-pick a dead frame */
            spin_unlock_irq(&g_proc_lock);
            return 0;
        }
    }
#ifdef SYSTRACE
    if (next && next->name[0] == 'd' && next->name[1] == 'r' && next->name[2] == 'm') {
        extern void dbg_puts(const char *);
        dbg_puts("PICK drm-refresh\n");
    }
#endif
    if (!next) {
        /* Nothing runnable.  A caller that is still RUNNING may simply
         * carry on; a blocked one parks this CPU's context in the idle
         * slot until something wakes it. */
        if (!prev || prev->state == PROC_RUNNING) {
            spin_unlock_irq(&g_proc_lock);
            return 0;
        }
        if (prev->bkl_held) {
            prev->bkl_held   = 0;
            prev->bkl_pending = 1;
            bkl_release();
        }
        cpu_self()->current = NULL;
        vmm_switch_kernel();
        prev->ever_saved = 1; /* resume returns into schedule() (spin_unlock) */
        switch_context(&prev->saved_rsp, cpu_self()->sched_rsp);
        spin_unlock_irq(&g_proc_lock); /* resumed: we are the idle context */
        return 1;
    }

    next->state = PROC_RUNNING;
    if (next == prev) {
        /* The queue held nothing else: we pushed and re-picked ourselves.
         * Nothing to load, nothing to park.  The BKL is still held from the
         * interrupt entry (isr_dispatch) or was dropped by bkl_leave_for_switch;
         * either way the caller's bkl_return_from_switch() will re-take it, so
         * hand it back here instead of deadlocking on our own acquisition. */
        next->on_cpu = cpu_self()->id; /* keep the running-core label honest */
        if (prev && prev->bkl_held) {
            prev->bkl_held   = 0;
            prev->bkl_pending = 1;
            bkl_release();
        }
        spin_unlock_irq(&g_proc_lock);
        return 1;
    }

    next->deadline      = next->vruntime + next->slice; /* fresh slice */
    next->last_run_tick = timer_ticks();
    /* A task that has never been saved as a ctx-switch prev (ever_saved==0)
     * resumes into its fabricated frame, whose entry stub
     * (ret_to_user_fresh / kthread_trampoline) drops g_proc_lock on the new
     * stack.  A re-run task resumes into schedule() and drops it there. */
    next->on_cpu        = cpu_self()->id;
    cpu_self()->current = next;

    /* Park the outgoing FPU state, then switch the stack, the TLS base,
     * the page tables and the FPU of the incoming task. */
    if (prev)
        fpu_save(prev->fpu);
    tss_set_rsp0(next->kstack_top);
    proc_set_fs(next);
    vmm_switch(next->as);
    fpu_load(next->fpu);

    /* A parked process never owns the big kernel lock: whoever resumes it
     * re-takes it (sched_tick/sched_block/sched_yield all do).  Dropping
     * it here is what stops one core's timer interrupt from spinning
     * forever on a lock a descheduled process is holding. */
    if (prev && prev->bkl_held) {
        prev->bkl_held   = 0;
        prev->bkl_pending = 1;
        bkl_release();
    }

    /* A brand-new task's stack returns into ret_to_user_fresh (or
     * kthread_trampoline), which releases g_proc_lock on the new task's own
     * stack before it starts running.  The lock must stay held across
     * switch_context() here: dropping it before prev->saved_rsp is written
     * lets a waker on another core observe the outgoing task as BLOCKED and
     * enqueue it with a stale saved_rsp -- it can then be picked and resumed
     * from an old frame that its own subsequent syscalls have long since
     * overwritten (seen with openrc-run's vfork parent waking while its
     * saved frame had been clobbered to zeros). */
    uint64_t *save = prev ? &prev->saved_rsp : &cpu_self()->sched_rsp;
    /* prev is about to be parked: its resume will return into this very
     * schedule() (the spin_unlock just below), so it now owns a schedule()
     * frame and is no longer "fresh". */
    if (prev)
        prev->ever_saved = 1;
    switch_context(save, next->saved_rsp);
    spin_unlock_irq(&g_proc_lock); /* resumed: inherit this core's lock */
    return 1;
}

static void bkl_return_from_switch(void);

int schedule(void)
{
    /* A core that wakes or time-slices after a panic must never resume
     * scheduling on a dead kernel: park it, Linux-style, instead. */
    if (g_panicked)
        for (;;)
            asm volatile("cli; hlt");
    spin_lock_irq(&g_proc_lock);
    int r = schedule_locked();
    /* Re-take the BKL for a caller that owned it before this switch.  The
     * explicit bkl_return_from_switch() in sched_yield/sched_tick becomes a
     * no-op because the pending flag was consumed here. */
    bkl_return_from_switch();
    return r;
}

/* Drop a PI boost: the waiter left the owner's list and the owner's
 * effective weight falls back to the strongest remaining waiter. */
void futex_pi_unregister(proc_t *p)
{
    proc_t *owner = p->pi_owner;
    if (!owner)
        return;
    if (owner->pi_waiters == p) {
        owner->pi_waiters = p->pi_wnext;
    } else {
        proc_t *w = owner->pi_waiters;
        while (w && w->pi_wnext != p)
            w = w->pi_wnext;
        if (w)
            w->pi_wnext = p->pi_wnext;
    }
    p->pi_owner = p->pi_wnext = NULL;
    uint32_t best             = 0;
    for (proc_t *w = owner->pi_waiters; w; w = w->pi_wnext)
        if (proc_eff_weight(w) > best)
            best = proc_eff_weight(w);
    owner->pi_boost = best;
}

/* Drop the BKL before parking this process's kernel execution and re-take
 * it on resume, so the lock never rides a descheduled context. */
static void bkl_leave_for_switch(proc_t *p)
{
    if (p && p->bkl_held) {
        p->bkl_held    = 0;
        p->bkl_pending = 1;
        bkl_release();
    }
}

static void bkl_return_from_switch(void)
{
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    proc_t *p = cpu_self()->current;
    if (p && p->bkl_pending) {
        bkl_acquire();
        p->bkl_pending = 0;
        p->bkl_held    = 1;
    }
    if (flags & 0x200)
        asm volatile("sti" ::: "memory");
}

/* Called once by a freshly created task's entry stub (ret_to_user_fresh or
 * kthread_trampoline) before it starts running.  schedule_locked() carries
 * g_proc_lock across the switch_context() that launched us so the outgoing
 * task's saved_rsp is committed before any waker can run; we own that lock
 * now and drop it with interrupts re-enabled. */
void sched_fresh_switch_done(void)
{
    spin_unlock_irq(&g_proc_lock);
}

void sched_yield(void)
{
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags));

    bkl_leave_for_switch(cpu_self()->current);
    schedule();
    bkl_return_from_switch();

    if (flags & 0x200)
        asm volatile("sti");
}

void sched_tick(void)
{
    /* Already inside an interrupt gate, so interrupts are off.  The BKL was
     * taken on entry from ring 3 (see isr_dispatch); a preempted task's
     * frame parks without it and re-takes it on resume below. */
    proc_t *cur = cpu_self()->current;
    if (!cur)
        return;

    spin_lock_irq(&g_proc_lock);
    uint64_t now  = timer_ticks();
    uint64_t used = now - cur->last_run_tick;
    /* cur is cpu_self()->current, so it ran on THIS core; charge its queue
     * directly rather than trusting a possibly-stale on_cpu label. */
    int   tc = (int)cpu_self()->id % NR_RQ;
    rq_t *tq = &g_rqs[tc];
    cur->vruntime += virt_delta(used, proc_eff_weight(cur));
    tq->vtime += used * VIRT_UNIT;
    cur->vlag          = (int64_t)tq->vtime - (int64_t)cur->vruntime;
    cur->last_run_tick = now;
    /* Real CPU time is charged to the cgroup's cpu.max budget; the moment
     * the quota runs out the running task must give the CPU back so it can
     * be parked. */
    int throttled = cg_charge_runtime(cur, used);
    int frozen    = cg_chain_frozen(cur);
    /* Preempt on quota/slice exhaustion, or when an eligible task owes
     * the CPU (deadline earlier than ours) -- eligibility first, exactly
     * as EEVDF picks. */
    proc_t *owed = rq_pick_dispatch(tq);
    if (owed) {
        rq_enqueue(tq, owed);
    }
    int preempt =
        frozen ||                                                    /* cgroup frozen */
        throttled ||                                                 /* quota gone */
        (cur->vruntime >= cur->deadline) ||                          /* slice gone */
        (owed && owed->vlag <= 0 && owed->deadline < cur->deadline); /* eligible owed task */
    spin_unlock_irq(&g_proc_lock);

    if (preempt) {
        /* A timer interrupt does NOT take the BKL itself: it runs inside the
         * preempted ring-3 task's kernel execution, whose bkl_held records
         * whether that task still owns it.  schedule() only drops the BKL on
         * paths that actually park a context -- on a self-repick (next == prev)
         * or when nothing else is runnable it returns without releasing it.
         * Re-taking unconditionally would then deadlock on our own lock, so
         * release explicitly here (as sched_yield/sched_block already do) and
         * let bkl_return_from_switch() re-acquire it on resume. */
        bkl_leave_for_switch(cur);
        schedule();
        bkl_return_from_switch();
    }
}

void sched_block(wait_reason_t why)
{
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags));

    proc_t *cur = cpu_self()->current;
    if (cur) {
        cur->wait_reason = why;
        cur->wait_mask   = 0; /* single channel: the mask must not linger */
        bkl_leave_for_switch(cur);
        /* BLOCKED goes on the record inside the same critical section that
         * parks the stack: a waker needs g_proc_lock to observe it, and by
         * then switch_context has already saved rsp.  Set outside, a second
         * core could resume this task from a stale saved_rsp and run two
         * cores on one kernel stack. */
        spin_lock_irq(&g_proc_lock);
        cur->state = PROC_BLOCKED;
        schedule_locked();
        bkl_return_from_switch();
    }

    if (flags & 0x200)
        asm volatile("sti");
}

void sched_block_irqoff(wait_reason_t why)
{
    proc_t *cur = cpu_self()->current;
    if (!cur)
        return;
    cur->wait_reason = why;
    cur->wait_mask   = 0; /* single channel: the mask must not linger */
    bkl_leave_for_switch(cur);
    spin_lock_irq(&g_proc_lock); /* state store inside the park lock: see sched_block */
    cur->state = PROC_BLOCKED;
    schedule_locked();
    bkl_return_from_switch();
}

/* See proc.h: the caller published PROC_BLOCKED under g_proc_lock and has
 * already released it.  Only the context switch is left. */
/* Park the current task with g_proc_lock ALREADY HELD and its state ALREADY
 * set to PROC_BLOCKED -- the condition test, the state store and the stack
 * switch then form one critical section, exactly like sched_block_irqoff().
 * Returning with the lock released (schedule_locked() drops it on the resume
 * path).
 *
 * The split shape -- store BLOCKED, unlock, then call schedule() -- is wrong
 * and was tried: between the unlock and schedule() a waker on another core
 * finds the task BLOCKED, enqueue_fresh()es it and another core picks it up
 * from its stale saved_rsp while this core is still executing in its stack.
 * Two cores, one kernel stack.  Callers that must test their condition under
 * the lock (the pipe hooks) therefore need this entry point, not that one. */
void sched_park_locked(void)
{
    proc_t *cur = cpu_self()->current;
    if (cur)
        bkl_leave_for_switch(cur);
    schedule_locked();
    bkl_return_from_switch();
}

/* See proc.h.  Park on any of several channels, with an optional deadline, and
 * only if nothing woke in the meantime: `seq` is the value sched_wake_seq()
 * returned before the caller scanned its condition.  Returns 1 when parked (so
 * the caller must re-scan on return), 0 when a wakeup landed in between and
 * the caller should just scan again right away. */
int sched_block_any(uint32_t mask, uint64_t ticks, uint64_t seq)
{
    proc_t *cur = cpu_self()->current;
    if (!cur)
        return 0;

    bkl_leave_for_switch(cur);
    spin_lock_irq(&g_proc_lock);
    if (g_wake_seq != seq) {
        /* Somebody produced between our scan and now.  They could not wake us:
         * we were not BLOCKED yet.  Swallow the sleep, let the caller look. */
        spin_unlock_irq(&g_proc_lock);
        bkl_return_from_switch();
        return 0;
    }
    cur->wait_mask   = mask;
    cur->wait_reason = WAIT_NONE; /* the mask carries the identity */
    cur->wake_tick   = ticks ? timer_ticks() + ticks : 0;
    cur->state       = PROC_BLOCKED;
    schedule_locked();
    bkl_return_from_switch();
    cur->wake_tick = 0;
    cur->wait_mask = 0;
    return 1;
}

void sched_block_timeout(wait_reason_t why, uint64_t ticks)
{
    proc_t *p = cpu_self()->current;
    if (!p)
        return;
    p->wait_reason = why;
    p->wake_tick   = timer_ticks() + (ticks ? ticks : 1);
    bkl_leave_for_switch(p);
    spin_lock_irq(&g_proc_lock); /* state store inside the park lock: see sched_block */
    p->state = PROC_BLOCKED;
    schedule_locked();
    bkl_return_from_switch();
    p->wake_tick = 0;
}

/* Wake one task; caller holds g_proc_lock. */
void sched_wake_locked(proc_t *p)
{
    if (!p)
        return;
    g_wake_seq++; /* any wake, even one that wakes nobody: see g_wake_seq */
    if (p->state == PROC_BLOCKED) {
        p->wait_reason = WAIT_NONE;
        p->wait_mask   = 0;
        p->wake_tick   = 0;
        enqueue_fresh(p);
    }
}

void sched_wake(proc_t *p)
{
    if (!p)
        return;
    spin_lock_irq(&g_proc_lock);
    sched_wake_locked(p);
    spin_unlock_irq(&g_proc_lock);
}

void sched_expire_timeouts(void)
{
#ifdef SYSTRACE
    { /* Track the drm-refresh kernel thread through its lifecycle: the
       * name scan is O(MAX_PROCS) once a second, cheap enough here. */
        static unsigned dq;
        if (++dq <= 5 || (dq & 2047) == 0) {
            for (int i = 0; i < MAX_PROCS; i++) {
                proc_t *q = proc_at(i);
                if (q->name[0] == 'd' && q->name[1] == 'r' && q->name[2] == 'm') {
                    extern void dbg_puts(const char *);
                    extern void dbg_puts_dec(uint32_t);
                    dbg_puts("RTHRD state=");
                    dbg_puts_dec((uint32_t)q->state);
                    dbg_puts(" rq=");
                    dbg_puts_dec((uint32_t)(q->rq_cpu + 1));
                    dbg_puts("\n");
                }
            }
        }
    }
#endif
    /* cpu.max quota periods roll over here -- on every tick of every core,
     * ring 0 included -- so throttled tasks are released even when the
     * machine is idle and no user-mode tick ever fires. */
    spin_lock_irq(&g_proc_lock);
    cg_tick_refresh();
    spin_unlock_irq(&g_proc_lock);

    uint64_t now = timer_ticks();
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = proc_at(i);

        /* ITIMER_REAL fires regardless of what state its owner is in, so it
         * is checked before the sleeper test rather than inside it.  Re-arm
         * from `now` and not from the old deadline: a periodic timer whose
         * process was starved should not then fire in a burst catching up. */
        if (p->itimer_expire && now >= p->itimer_expire) {
            p->itimer_expire = p->itimer_interval ? now + p->itimer_interval : 0;
            proc_signal(p, SIGALRM);
        }

        if (p->state == PROC_BLOCKED && p->wake_tick && now >= p->wake_tick)
            sched_wake(p);
    }

    /* timer_create(2) family rides the same tick pass, once per tick (the
     * sweep walks its own timer table): a periodic POSIX timer re-arms from
     * `now`, a fire swallowed by a still-pending signal becomes an overrun. */
    posix_timers_sweep(now);
}

/*
 * Wake every channel a poll()/select() sleeper might be riding.  A poll set
 * mixes fd kinds -- sockets ride WAIT_PIPE, tty devices WAIT_TTY, network
 * stacks WAIT_NET -- but do_ppoll() can only block on ONE of them (the first
 * kind it saw).  An event delivered through a different channel than the one
 * the sleeper picked would never reach it: the compositor polled its input
 * devices and its wayland client socket together, slept on WAIT_TTY, and the
 * client's write -- which only woke WAIT_PIPE -- sat unanswered forever.
 * Waking all three turns the extra passes into harmless rescans. */
void sched_wake_poll_channels_locked(void)
{
    sched_wake_reason_locked(WAIT_PIPE);
    sched_wake_reason_locked(WAIT_NET);
    sched_wake_reason_locked(WAIT_TTY);
}

void sched_wake_poll_channels(void)
{
    spin_lock_irq(&g_proc_lock);
    sched_wake_poll_channels_locked();
    spin_unlock_irq(&g_proc_lock);
}

void sched_wake_reason_locked(wait_reason_t why)
{
    /* Bump before looking: a producer that fires while nobody is parked yet
     * must still move the generation, or a poll() that scanned just before
     * this call would park believing nothing had happened. */
    g_wake_seq++;
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = proc_at(i);
        if (q->state != PROC_BLOCKED)
            continue;
        /* A multi-source sleeper (poll over a tty + a socket + a pipe) owns a
         * mask; waking it needs only that `why` is one of its channels.  The
         * single-source sleepers keep the exact comparison. */
        if (q->wait_mask ? (q->wait_mask & (1u << (unsigned)why))
                         : (q->wait_reason == why))
            sched_wake_locked(q);
    }
}

void sched_wake_reason(wait_reason_t why)
{
    spin_lock_irq(&g_proc_lock);
    sched_wake_reason_locked(why);
    spin_unlock_irq(&g_proc_lock);
}

void sched_wake_queue(void *q)
{
    spin_lock_irq(&g_proc_lock);
    g_wake_seq++;
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *p = proc_at(i);
        if (p->state == PROC_BLOCKED && p->wait_q == q)
            sched_wake_locked(p);
    }
    spin_unlock_irq(&g_proc_lock);
}

/*
 * The boot thread of every core becomes the same idle loop.  It never
 * dies: whenever every process is blocked, schedule() comes back here and
 * we halt until the next interrupt makes somebody runnable again.
 */
void sched_start(void)
{
    dbg_puts("SCHED: entering the run loop\r\n");

    for (;;) {
        asm volatile("cli");
        if (!schedule()) {
            /* sti and hlt must be adjacent: sti only unmasks after the next
             * instruction, which closes the wake-up race. */
            asm volatile("sti; hlt");
        }
    }
}
