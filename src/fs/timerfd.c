/* SPDX-License-Identifier: GPL-2.0 */
/*
 * timerfd.c — timerfd_create/settime/gettime, the Linux 7.3.1 timerfd ABI.
 *
 * The kernel has one clock at SCHED_HZ (10 ms) granularity: timer_ticks() is
 * monotonic and timer_boot_epoch() turns it into wall time.  A timerfd is a
 * deadline plus a period in ticks of the clock it was created for.  The PIT
 * handler calls timerfd_tick() once per real tick to advance deadlines and
 * wake sleepers; read() drains the count of expirations, poll() reports
 * POLLIN while that count is non-zero, and blocking reads ride WAIT_PIPE
 * like eventfd/pipe readers do.
 *
 * Where Linux 7.3.1 uses an hrtimer callback and lazy forward/restart on
 * access (fs/timerfd.c), the tick handler here counts every missed expiry
 * immediately -- at 100 Hz there is at most one per tick, so the DoS that
 * Linux avoids by deferring the rearm cannot happen here.
 */
#include <stddef.h>
#include <stdint.h>
#include <gnos/vfs.h>
#include <gnos/heap.h>
#include <gnos/proc.h>
#include <gnos/kstring.h>
#include <gnos/syscall.h>
#include <gnos/timer.h>
#include <gnos/vmm.h>
#include <gnos/anonfd.h>
#include <gnos/capabilities.h>

/* Linux UAPI (include/uapi/linux/timerfd.h). */
#define TFD_TIMER_ABSTIME       1
#define TFD_TIMER_CANCEL_ON_SET 2
#define TFD_CLOEXEC             O_CLOEXEC
#define TFD_NONBLOCK            O_NONBLOCK
#define TFD_CREATE_FLAGS        (TFD_CLOEXEC | TFD_NONBLOCK)
#define TFD_SETTIME_FLAGS       (TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)
#define TFD_SHARED_FCNTL_FLAGS  (TFD_CLOEXEC | TFD_NONBLOCK)

/* _IOW('T', 0, __u64), gated by CONFIG_CHECKPOINT_RESTORE on Linux. */
#define TFD_IOC_SET_TICKS 0x40085400ULL

#define TIMERFD_MAX    32
#define NS_PER_TICK    (1000000000ULL / SCHED_HZ)
#define CANCELED_MOFFS UINT64_MAX /* ctx->moffs == KTIME_MAX in Linux */

typedef struct {
    int      armed;        /* deadline valid */
    uint64_t next;         /* next expiry, absolute ticks of ctx->clockid */
    uint64_t period;       /* interval in ticks; 0 = one-shot */
    uint64_t ticks;        /* expirations not yet drained by read() */
    int      nonblock;     /* O_NONBLOCK mirror, also settable via fcntl */
    int      clockid;      /* CLOCK_* this timer counts */
    uint64_t moffs;        /* realtime offset when armed; CANCELED_MOFFS on cancel */
    int      might_cancel; /* TFD_TIMER_CANCEL_ON_SET was requested */
} timerfd_t;

/* Registry the tick handler walks.  Nodes are added at create and removed
 * at release with interrupts disabled (last unref), so the tick handler
 * never sees a half-built entry. */
static timerfd_t *g_timers[TIMERFD_MAX];

/* Timespec/timerspec as user space sends them (x86-64 Linux ABI). */
typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} k_timespec_t;

typedef struct {
    k_timespec_t it_interval;
    k_timespec_t it_value;
} k_itimerspec_t; /* 32 bytes */

/* ---- clock arithmetic -------------------------------------------------- */

static uint64_t realtime_epoch_ticks(void)
{
    return timer_boot_epoch() * (uint64_t)SCHED_HZ;
}

static int timerfd_capable(void)
{
    proc_t *me = proc_current();
    if (!me)
        return 0;
    cap_set_t caps = {me->cap_effective, me->cap_permitted, me->cap_inheritable};
    return cap_have(&caps, CAP_WAKE_ALARM);
}

static uint64_t clock_now(int clockid, uint64_t mono)
{
    if (clockid == CLOCK_REALTIME || clockid == CLOCK_REALTIME_ALARM)
        return mono + realtime_epoch_ticks();
    return mono; /* MONOTONIC, BOOTTIME and the BOOTTIME alarm */
}

static uint64_t timerfd_now(timerfd_t *t)
{
    return clock_now(t->clockid, timer_ticks());
}

/* Round up: a timer must never fire before the requested delay has passed. */
static int ts_to_ticks(const k_timespec_t *ts, uint64_t *out)
{
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L)
        return -1;
    uint64_t sec   = (uint64_t)ts->tv_sec;
    uint64_t extra = ((uint64_t)ts->tv_nsec + NS_PER_TICK - 1) / NS_PER_TICK;

    /* Linux accepts huge tv_sec as an effectively infinite deadline --
     * systemd arms its time-change timer with LONG_MAX.  Saturate instead
     * of rejecting the overflow, leaving room for the relative base the
     * caller adds below. */
    if (sec > (UINT64_MAX / 2 - extra) / (uint64_t)SCHED_HZ) {
        *out = UINT64_MAX / 2;
        return 0;
    }
    *out = sec * (uint64_t)SCHED_HZ + extra;
    return 0;
}

static void ticks_to_ts(uint64_t ticks, k_timespec_t *ts)
{
    ts->tv_sec  = (int64_t)(ticks / (uint64_t)SCHED_HZ);
    ts->tv_nsec = (int64_t)((ticks % (uint64_t)SCHED_HZ) * NS_PER_TICK);
}

/* Count every expiry that has happened up to `now` and move the deadline
 * past it, the way Linux's hrtimer_forward_now() does on access. */
static int timerfd_catch_up(timerfd_t *t, uint64_t now)
{
    uint64_t n;

    if (!t->armed || now < t->next)
        return 0;
    n = 1;
    if (t->period)
        n += (now - t->next) / t->period;
    if (t->ticks > UINT64_MAX - n)
        t->ticks = UINT64_MAX;
    else
        t->ticks += n;

    if (!t->period) {
        t->armed = 0;
        t->next  = 0;
    } else {
        uint64_t adv = n * t->period;
        t->next += adv;
        if (t->next <= now) /* overflow safety */
            t->next = now + t->period;
    }
    return 1;
}

static uint64_t timerfd_remaining(timerfd_t *t, uint64_t now)
{
    if (!t->armed)
        return 0;
    return t->next > now ? t->next - now : 0;
}

/* TFD_TIMER_CANCEL_ON_SET on an absolute realtime timer: a change of the
 * realtime offset invalidates the deadline and wakes the reader with
 * ECANCELED, exactly like Linux's timerfd_canceled(). */
static int timerfd_canceled(timerfd_t *t)
{
    if (!t->might_cancel || t->moffs == CANCELED_MOFFS)
        return t->might_cancel && t->moffs == CANCELED_MOFFS;
    if (t->moffs != realtime_epoch_ticks()) {
        t->moffs = CANCELED_MOFFS;
        return 1;
    }
    return 0;
}

static void timerfd_setup_cancel(timerfd_t *t, int flags)
{
    int real = t->clockid == CLOCK_REALTIME || t->clockid == CLOCK_REALTIME_ALARM;

    if (real && (flags & TFD_TIMER_ABSTIME) && (flags & TFD_TIMER_CANCEL_ON_SET))
        t->might_cancel = 1;
    else
        t->might_cancel = 0;
}

/* Called by the timekeeping path if/when GNOS gains clock_settime(). */
void timerfd_clock_was_set(void)
{
    for (int i = 0; i < TIMERFD_MAX; i++) {
        timerfd_t *t = g_timers[i];
        if (!t || !t->might_cancel || t->moffs == CANCELED_MOFFS)
            continue;
        if (t->moffs != realtime_epoch_ticks()) {
            t->moffs = CANCELED_MOFFS;
            t->ticks++;
            sched_wake_reason(WAIT_PIPE);
        }
    }
}

/* ---- node ops ----------------------------------------------------------- */

static int32_t timerfd_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)off;
    if (len < 8)
        return -E_INVAL;
    if (!user_ptr_ok((uint64_t)(uintptr_t)buf, 8))
        return -E_FAULT;

    timerfd_t *t  = (timerfd_t *)n->priv;
    proc_t    *me = proc_current();

    asm volatile("cli");
    for (;;) {
        timerfd_catch_up(t, timerfd_now(t));

        if (timerfd_canceled(t)) {
            t->ticks = 0;
            asm volatile("sti");
            return -E_CANCELED;
        }
        if (t->ticks) {
            uint64_t got = t->ticks;
            t->ticks     = 0;
            asm volatile("sti");
            memcpy(buf, &got, 8);
            return 8;
        }
        if (t->nonblock) {
            asm volatile("sti");
            return -E_AGAIN;
        }
        if (!me || proc_pending_signals(me)) {
            asm volatile("sti");
            return -E_INTR;
        }
        /* Interrupts are off, so an expiry between the check above and the
         * park below cannot be lost: the tick handler cannot run here. */
        sched_block_irqoff(WAIT_PIPE);
        asm volatile("cli");
    }
}

static int32_t timerfd_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    (void)len;
    return -E_INVAL; /* timerfds are read-only */
}

static int32_t timerfd_ioctl(vfs_node_t *n, uint64_t cmd, uint64_t arg)
{
    timerfd_t *t = (timerfd_t *)n->priv;

    if (cmd != TFD_IOC_SET_TICKS)
        return -E_NOTTY;
    if (!user_ptr_ok(arg, 8))
        return -E_FAULT;
    uint64_t ticks;
    memcpy(&ticks, (const void *)(uintptr_t)arg, 8);
    if (!ticks)
        return -E_INVAL;

    asm volatile("cli");
    if (timerfd_canceled(t)) {
        asm volatile("sti");
        return -E_CANCELED;
    }
    t->ticks = ticks;
    sched_wake_reason(WAIT_PIPE);
    asm volatile("sti");
    return 0;
}

static int timerfd_poll(vfs_node_t *n, int16_t events, int16_t *revents)
{
    timerfd_t *t = (timerfd_t *)n->priv;
    int16_t    r = 0;

    timerfd_catch_up(t, timerfd_now(t));
    if ((events & POLLIN) && t->ticks)
        r |= POLLIN;
    *revents = r;
    return 0;
}

static void timerfd_release(vfs_node_t *n)
{
    timerfd_t *t = (timerfd_t *)n->priv;
    for (int i = 0; i < TIMERFD_MAX; i++)
        if (g_timers[i] == t)
            g_timers[i] = NULL;
    kfree(t);
    n->priv = NULL;
}

static const vfs_ops_t g_timerfd_ops = {
    .read    = timerfd_read,
    .write   = timerfd_write,
    .ioctl   = timerfd_ioctl,
    .poll    = timerfd_poll,
    .release = timerfd_release,
};

/* ---- tick handler ------------------------------------------------------- */

void timerfd_tick(void)
{
    static uint64_t last_tick;
    uint64_t        mono = timer_ticks();
    int             woke = 0;

    /* Both the BSP and the APs call this from their timer IRQ while the BSP
     * owns the single monotonic counter; process a given tick only once. */
    if (mono == last_tick)
        return;
    last_tick = mono;

    for (int i = 0; i < TIMERFD_MAX; i++) {
        timerfd_t *t = g_timers[i];
        if (t && timerfd_catch_up(t, clock_now(t->clockid, mono)))
            woke = 1;
    }
    if (woke)
        sched_wake_reason(WAIT_PIPE);
}

/* ---- syscalls ----------------------------------------------------------- */

int64_t sys_timerfd_create(uint64_t clockid, uint64_t flags)
{
    if ((flags & ~TFD_CREATE_FLAGS) ||
        (clockid != CLOCK_MONOTONIC && clockid != CLOCK_REALTIME && clockid != CLOCK_BOOTTIME &&
         clockid != CLOCK_REALTIME_ALARM && clockid != CLOCK_BOOTTIME_ALARM))
        return -E_INVAL;

    if (clockid == CLOCK_REALTIME_ALARM || clockid == CLOCK_BOOTTIME_ALARM)
        if (!timerfd_capable())
            return -E_PERM;

    timerfd_t *t = kmalloc(sizeof(timerfd_t));
    if (!t)
        return -E_NOMEM;
    memset(t, 0, sizeof(*t));
    t->clockid  = (int)clockid;
    t->nonblock = (flags & TFD_NONBLOCK) != 0;
    t->moffs    = realtime_epoch_ticks();

    int slot = -1;
    for (int i = 0; i < TIMERFD_MAX; i++)
        if (!g_timers[i]) {
            slot = i;
            break;
        }
    if (slot < 0) {
        kfree(t);
        return -E_NOMEM;
    }
    g_timers[slot] = t;

    int h = vfs_anon_open(VFS_ANON, &g_timerfd_ops, t, O_RDWR | (flags & TFD_SHARED_FCNTL_FLAGS));
    if (h < 0) {
        g_timers[slot] = NULL;
        kfree(t);
        return h;
    }
    return anon_bind(h, flags & TFD_CLOEXEC);
}

/* Linux distinguishes a closed descriptor (EBADF) from one of the wrong
 * type (EINVAL). */
static timerfd_t *fd_timerfd(int fd, int64_t *err)
{
    int h = fd_handle(fd);
    if (h < 0) {
        *err = -E_BADF;
        return NULL;
    }
    const vfs_node_t *n = vfs_file_node(h);
    if (!n || n->ops != &g_timerfd_ops) {
        *err = -E_INVAL;
        return NULL;
    }
    return (timerfd_t *)n->priv;
}

int64_t sys_timerfd_settime(uint64_t fd, uint64_t flags, uint64_t uin, uint64_t uout)
{
    /* Linux reads the new setting before it looks at the descriptor, so a
     * bad pointer is EFAULT even when fd is also closed. */
    if (flags & ~TFD_SETTIME_FLAGS)
        return -E_INVAL;
    if (!uin || !user_ptr_ok(uin, sizeof(k_itimerspec_t)))
        return -E_FAULT;

    k_itimerspec_t in;
    memcpy(&in, (const void *)(uintptr_t)uin, sizeof(in));

    uint64_t value, interval;
    if (ts_to_ticks(&in.it_value, &value) || ts_to_ticks(&in.it_interval, &interval))
        return -E_INVAL;

    int64_t    err = -E_BADF;
    timerfd_t *t   = fd_timerfd((int)fd, &err);
    if (!t)
        return err;

    if (t->clockid == CLOCK_REALTIME_ALARM || t->clockid == CLOCK_BOOTTIME_ALARM)
        if (!timerfd_capable())
            return -E_PERM;

    asm volatile("cli");
    uint64_t now = timerfd_now(t);
    timerfd_catch_up(t, now);

    /* Hand back the previous setting before reprogramming, as Linux does. */
    k_itimerspec_t out;
    ticks_to_ts(timerfd_remaining(t, now), &out.it_value);
    ticks_to_ts(t->period, &out.it_interval);

    timerfd_setup_cancel(t, (int)flags);
    t->ticks  = 0;
    t->period = interval;
    t->armed  = value != 0;
    t->next   = 0;
    if (value) {
        uint64_t base = (flags & TFD_TIMER_ABSTIME) ? 0 : now;
        if (value > UINT64_MAX - base) {
            asm volatile("sti");
            return -E_INVAL;
        }
        t->next = base + value;
        /* An absolute deadline in the past has already expired. */
        timerfd_catch_up(t, timerfd_now(t));
    }
    int canceled = timerfd_canceled(t);
    asm volatile("sti");

    sched_wake_reason(WAIT_PIPE);
    if (canceled)
        return -E_CANCELED;

    if (uout) {
        /* Like Linux, the timer is already set when a bad old-value pointer
         * is discovered -- the caller still gets the errno. */
        if (!user_ptr_ok(uout, sizeof(k_itimerspec_t)))
            return -E_FAULT;
        memcpy((void *)(uintptr_t)uout, &out, sizeof(out));
    }
    return 0;
}

int64_t sys_timerfd_gettime(uint64_t fd, uint64_t uout)
{
    int64_t    err = -E_BADF;
    timerfd_t *t   = fd_timerfd((int)fd, &err);
    if (!t)
        return err;
    if (!uout || !user_ptr_ok(uout, sizeof(k_itimerspec_t)))
        return -E_FAULT;

    asm volatile("cli");
    uint64_t now = timerfd_now(t);
    timerfd_catch_up(t, now);
    k_itimerspec_t out;
    ticks_to_ts(timerfd_remaining(t, now), &out.it_value);
    ticks_to_ts(t->period, &out.it_interval);
    asm volatile("sti");

    memcpy((void *)(uintptr_t)uout, &out, sizeof(out));
    return 0;
}

/* fcntl(F_SETFL) mirror, called from syscall.c. */
int timerfd_is_timerfd(const vfs_node_t *n)
{
    return n && n->kind == VFS_ANON && n->ops == &g_timerfd_ops;
}

void timerfd_set_nonblock(vfs_node_t *n, int nb)
{
    if (timerfd_is_timerfd(n))
        ((timerfd_t *)n->priv)->nonblock = nb;
}
