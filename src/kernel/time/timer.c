/* SPDX-License-Identifier: GPL-2.0 */
/*
 * timer.c — PIT channel 0 driving the scheduler. (GPLv2)
 */
#include <stdint.h>

#include <gnos/timer.h>
#include <gnos/swap.h>
#include <gnos/timerfd.h>
#include <gnos/idt.h>
#include <gnos/net.h>
#include <gnos/proc.h>
#include <gnos/panic.h>
#include <gnos/debugcon.h>
#include <gnos/lapic.h>
#include <gnos/usb_hid.h>
#include <gnos/serial8250.h> /* serial8250_poll: polled RX for console=ttyS0 */
#include <gnos/printk.h>     /* printk_tick: [klogd] wake backstop */

#define PIT_CH0  0x40
#define PIT_CH2  0x42
#define PIT_CMD  0x43
#define PIT_BASE 1193182u /* the ancient 1.193182 MHz crystal */

/* Port 0x61: bit 0 is channel 2's gate input, bit 1 enables the speaker
 * amplifier, and bit 5 reads channel 2's output pin back. */
#define PORT_61 0x61

static volatile uint64_t g_ticks;

/* ---- /proc/stat CPU time accounting -------------------------------------
 * One tick counter per core, charged from the timer interrupt: the tick
 * lands while some task owns the core, and the ring it landed in says which
 * bucket the tick belongs to -- ring 3 is user time, ring 0 is system time,
 * and an idle task (swapper, the only PROC_UNUSED one) is idle time.  Linux
 * keeps these per core and sums them into the "cpu " line /proc/stat renders;
 * GNOS does the same with three counters per core and no IRQ/softirq split
 * (those read zero -- systemd's procfs_cpu_get_usage only insists on the
 * first five fields and treats the rest as optional).
 *
 * The tick interrupt already runs with interrupts disabled and the scheduler
 * is not touching these, so plain loads/stores are enough; the reader
 * (/proc/stat) may see a torn 64-bit on a 32-bit host, but x86-64 stores are
 * atomic and this kernel is x86-64 only. */
static uint64_t g_cpu_ticks[MAX_CPUS][3]; /* [core][user|system|idle] */

enum { CPUCT_USER = 0, CPUCT_SYSTEM = 1, CPUCT_IDLE = 2 };

/* Charge one tick to this core, into the bucket the interrupted ring and the
 * current task say.  Called from both timer_irq (BSP) and ap_timer_irq (AP). */
static void cpu_tick_account(regs_t *r)
{
    int      core = cpu_self()->id;
    proc_t  *cur  = cpu_self()->current;
    uint64_t bucket;

    if (core < 0 || core >= MAX_CPUS)
        return;
    if ((r->cs & 3) == 3)
        bucket = CPUCT_USER;          /* interrupted user mode */
    else if (!cur || cur->state == PROC_UNUSED)
        bucket = CPUCT_IDLE;         /* ring 0 with no task: the idle loop */
    else
        bucket = CPUCT_SYSTEM;       /* ring 0 running a kernel task */

    g_cpu_ticks[core][bucket]++;
}

/* Total ticks charged to a core, for /proc/stat's per-CPU rows. */
uint64_t cpu_tick_total(int core)
{
    if (core < 0 || core >= MAX_CPUS)
        return 0;
    return g_cpu_ticks[core][0] + g_cpu_ticks[core][1] + g_cpu_ticks[core][2];
}

/* The three buckets of a core, for /proc/stat's "cpu N" rows. */
void cpu_tick_buckets(int core, uint64_t *user, uint64_t *system, uint64_t *idle)
{
    if (core < 0 || core >= MAX_CPUS || !user || !system || !idle)
        return;
    *user   = g_cpu_ticks[core][CPUCT_USER];
    *system = g_cpu_ticks[core][CPUCT_SYSTEM];
    *idle   = g_cpu_ticks[core][CPUCT_IDLE];
}

/* Defined below, next to the rest of the real-time-clock code. */
static void rtc_read_boot_epoch(void);

static inline void outb(uint16_t port, uint8_t v)
{
    asm volatile("outb %0, %1" ::"a"(v), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void timer_irq(regs_t *r)
{
#ifdef SYSTRACE
    { /* Heartbeat: when these stop, every tick-driven mechanism -- CFS
       * preemption, timeouts, the DRM refresh thread -- dies silently. */
        static unsigned long tk;
        if ((++tk & 1023) == 0) {
            extern void          dbg_puts(const char *);
            extern void          dbg_puts_hex(uint64_t);
            extern unsigned long pmm_free_frames(void);
            dbg_puts("TICK ");
            dbg_puts_hex((uint64_t)tk);
            dbg_puts(" free=");
            dbg_puts_hex((uint64_t)pmm_free_frames());
            dbg_puts("\n");
        }
    }
#endif
    g_ticks++;
    cpu_tick_account(r);

    /* [klogd] backstop: a wake_up_klogd() whose CAS lost the race with the
     * park (or a printk that landed after the last drain) is retried here, so
     * consoles never sit on records longer than one tick. */
    printk_tick();

    /* Serial console RX: the 16550 has interrupts disabled, so drain its
     * FIFO here and feed the bytes into the current terminal.  Poll on both
     * ring-3 and ring-0 ticks -- a shell blocked in read() is often the
     * only runnable task and would otherwise never see its input. */
    serial8250_poll();

    /* Memory pressure: swap out a few anonymous pages when free frames dip
     * under the low-water mark.  Checked every 64 ticks (~0.6 s), well off
     * the fast path; vmm_swap_scan() itself no-ops when swap is disabled. */
    if ((g_ticks & 63) == 0) {
        extern int           vmm_swap_scan(void);
        extern int           swap_ready(void);
        extern unsigned long pmm_free_frames(void);
        if (swap_ready() && (unsigned long)pmm_free_frames() < SWAP_LOWMARK_FRAMES)
            vmm_swap_scan();
    }

    /* Deadlines have to be checked even when the interrupt landed in kernel
     * mode: a VTIME sleeper is often the *only* thing on the machine, so the
     * idle loop -- which runs at ring 0 -- is exactly who we interrupt. */
    sched_expire_timeouts();
    timerfd_tick();

    /*
     * Only pre-empt a task that was interrupted in user mode.  The kernel's
     * shared state is serialised by the big kernel lock, but a pre-empted
     * kernel-mode frame has already parked that process's BKL claim in
     * sched_tick; switching away from a task that is halfway through a system
     * call is still unsafe for other reasons (its syscall bookkeeping), so
     * kernel code only ever gives up the CPU where it says so itself
     * (sched_block / sched_yield).
     */
    if ((r->cs & 3) == 3) {
        /*
         * ARP expiry, TCP retransmission and the receive poll ride the same
         * guard, and for a stronger reason than pre-emption: net_poll() also
         * runs inside system calls, and with no locks anywhere, firing it
         * from an interrupt taken in ring 0 could re-enter it mid-way and
         * hand one packet to a socket twice.  A task blocked on a socket
         * polls on its own wakeup (see sock.c), so nothing depends on this
         * running while the machine is idle.
         */
        net_tick();
        usb_hid_poll();
        sched_tick();
    }
}

/*
 * The APs' clock: the same housekeeping as timer_irq, minus the global tick
 * counter, which the BSP's PIT owns.  The LAPIC itself already did the EOI
 * (idt.c routes LAPIC_TIMER_VECTOR).  sched_tick() on an AP parks and
 * resumes tasks with the BKL handed over like any other core.
 */
static void ap_timer_irq(regs_t *r)
{
    cpu_tick_account(r);
    sched_expire_timeouts();
    timerfd_tick();

    if ((r->cs & 3) == 3) {
        net_tick();
        sched_tick();
    }
}

void timer_init(unsigned hz)
{
    if (hz == 0)
        hz = 100;

    uint32_t divisor = PIT_BASE / hz;
    if (divisor == 0)
        divisor = 1;
    if (divisor > 0xFFFF)
        divisor = 0xFFFF;

    /* 0x36 = channel 0, lobyte/hibyte, mode 3 (square wave), binary. */
    outb(PIT_CMD, 0x36);
    outb(PIT_CH0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CH0, (uint8_t)(divisor >> 8));

    irq_install(0, timer_irq, "timer");
    lapic_timer_install(ap_timer_irq);
    rtc_read_boot_epoch();

    dbg_puts("TIMER: PIT at ");
    dbg_puts_dec(hz);
    dbg_puts(" Hz (divisor ");
    dbg_puts_dec(divisor);
    dbg_puts(")\r\n");
}

uint64_t timer_ticks(void)
{
    return g_ticks;
}

/* ---- the CMOS real-time clock -----------------------------------------
 *
 * The PIT counts, but it does not know what time it is.  The date comes
 * from the battery-backed clock behind ports 0x70/0x71, read exactly once
 * at boot: it is a slow, byte-at-a-time interface, and re-reading it on
 * every gettimeofday() would make the cheapest system call in the set one
 * of the most expensive.  Wall-clock time is therefore this epoch plus the
 * tick counter, which also makes time strictly monotonic -- something the
 * RTC on its own does not guarantee.
 */
#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static uint8_t cmos_read(uint8_t reg)
{
    /* Bit 7 of the index port is the NMI disable line; leave it clear. */
    outb(CMOS_ADDR, reg & 0x7F);
    return inb(CMOS_DATA);
}

static int cmos_updating(void)
{
    return (cmos_read(0x0A) & 0x80) != 0;
}

static uint32_t bcd_to_bin(uint8_t v)
{
    return (v & 0x0F) + ((v >> 4) * 10);
}

/* Days from 1970-01-01 to the first of the given month, proleptic Gregorian.
 * Written as a closed form rather than a loop over years because it has to
 * be correct for dates well past 2038 and a loop is only correct until
 * someone stops testing it. */
static uint64_t days_from_civil(uint32_t y, uint32_t m, uint32_t d)
{
    y -= m <= 2;
    uint32_t era = y / 400;
    uint32_t yoe = y - era * 400; /* [0, 399] */
    uint32_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy; /* [0, 146096] */
    /* 719468 is the number of days from 0000-03-01 to 1970-01-01. */
    return (uint64_t)era * 146097 + doe - 719468;
}

static uint64_t g_boot_epoch;

static void rtc_read_boot_epoch(void)
{
    /*
     * Read the whole clock twice and only accept a pair of identical
     * readings taken outside an update cycle.  A single read can catch the
     * chip mid-carry and return 01:59:60 rolling into 02:00:00 -- the
     * classic way to be an hour wrong once in a very long while.
     */
    uint8_t s = 0, mi = 0, h = 0, d = 0, mo = 0, y = 0, cent = 0, regb = 0;

    for (int tries = 0; tries < 1000; tries++) {
        while (cmos_updating())
            ;

        uint8_t s2 = cmos_read(0x00), mi2 = cmos_read(0x02);
        uint8_t h2 = cmos_read(0x04), d2 = cmos_read(0x07);
        uint8_t mo2 = cmos_read(0x08), y2 = cmos_read(0x09);
        uint8_t c2 = cmos_read(0x32);

        if (tries && s == s2 && mi == mi2 && h == h2 && d == d2 && mo == mo2 && y == y2) {
            cent = c2;
            regb = cmos_read(0x0B);
            break;
        }
        s    = s2;
        mi   = mi2;
        h    = h2;
        d    = d2;
        mo   = mo2;
        y    = y2;
        cent = c2;
        regb = cmos_read(0x0B);
    }

    uint32_t hour24 = h;
    /* Bit 2 of register B: set means the values are already binary. */
    if (!(regb & 0x04)) {
        s    = (uint8_t)bcd_to_bin(s);
        mi   = (uint8_t)bcd_to_bin(mi);
        d    = (uint8_t)bcd_to_bin(d);
        mo   = (uint8_t)bcd_to_bin(mo);
        y    = (uint8_t)bcd_to_bin(y);
        cent = (uint8_t)bcd_to_bin(cent);
        /* In 12-hour BCD mode bit 7 is the PM flag and has to come off
         * before the digits are converted. */
        hour24 = bcd_to_bin((uint8_t)(h & 0x7F));
    }
    /* Bit 1 of register B clear means 12-hour mode: 12 AM is 0, 12 PM is 12. */
    if (!(regb & 0x02)) {
        if (hour24 == 12)
            hour24 = 0;
        if (h & 0x80)
            hour24 += 12;
    }

    /* Validate only AFTER BCD->binary decoding.  The raw CMOS bytes are BCD,
     * so e.g. October reads 0x10 (=16) and would wrongly trip "mo > 12" here,
     * pinning the clock at the 1970 epoch for all of Oct-Dec and days 20-31. */
    if (!mo || mo > 12 || !d || d > 31)
        return; /* no usable clock; stay at the epoch */

    /* The century register is optional and reads as garbage on plenty of
     * machines; only trust something plausible. */
    uint32_t year = (cent >= 19 && cent <= 21) ? cent * 100 + y : 2000 + y;

    g_boot_epoch =
        days_from_civil(year, mo, d) * 86400ULL + (uint64_t)hour24 * 3600 + (uint64_t)mi * 60 + s;

    /* The RTC is in whatever zone the firmware keeps it in, most often UTC.
     * We have no timezone database, so it is taken as UTC and left there. */
    dbg_puts("TIMER: RTC epoch ");
    dbg_puts_dec((uint32_t)g_boot_epoch);
    dbg_puts("\r\n");
}

uint64_t timer_boot_epoch(void)
{
    return g_boot_epoch;
}

/* clock_settime(2) re-anchors the wall clock here.  The anchor is stored in
 * seconds, so a value with a sub-second part lands with at most one tick
 * (10 ms at 100 Hz) of quantisation -- the same order as the RTC the anchor
 * came from in the first place. */
void timer_set_boot_epoch(uint64_t epoch_sec)
{
    g_boot_epoch = epoch_sec;
}

/* ---- high-resolution monotonic clock (TSC) -----------------------------
 * printk_clock() used to be timer_ticks()*10ms, so every log line carried a
 * fake ".000000" tail.  Calibrate the TSC once against PIT channel 2 (the
 * same source timer_delay_ms uses, so this works before timer_init and with
 * interrupts off), then expose a ns counter with the tick clock as base. */
static uint64_t g_tsc_hz;
static uint64_t g_tsc_base;
static uint64_t g_tsc_base_ns;

static inline uint64_t tsc_read(void)
{
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void timer_tsc_calibrate(void)
{
    if (g_tsc_hz)
        return;

    uint64_t a = tsc_read();
    timer_delay_ms(10);
    uint64_t b  = tsc_read();
    uint64_t hz = (b - a) * 100ULL; /* 10 ms sample -> cycles per second */

    /* Reject an unrouted channel-2 (timer_delay_ms gives up early) or a
     * nonsensical TSC: keep the 10 ms fallback rather than inventing time. */
    if (hz < 1000000ULL || hz > 100000000000ULL)
        return;

    g_tsc_hz      = hz;
    g_tsc_base    = b;
    g_tsc_base_ns = timer_ticks() * (1000000000ULL / SCHED_HZ);
}

uint64_t timer_tsc_ns(void)
{
    if (!g_tsc_hz)
        return timer_ticks() * (1000000000ULL / SCHED_HZ);

    uint64_t d   = tsc_read() - g_tsc_base;
    uint64_t sec = d / g_tsc_hz;
    uint64_t rem = d % g_tsc_hz;
    return g_tsc_base_ns + sec * 1000000000ULL + rem * 1000000000ULL / g_tsc_hz;
}

/* A delay measured in real time instead of in loop iterations.  Borrows PIT
 * channel 2 (PC speaker) as a one-shot stopwatch: load a count, raise the
 * gate, poll until the output pin goes high.  Interrupt-safe before IRQ 0
 * exists; bit 1 of port 0x61 stays clear so nothing beeps. */
void timer_delay_ms(unsigned ms)
{
    const uint16_t count = (uint16_t)(PIT_BASE / 1000u); /* one millisecond */

    while (ms--) {
        uint8_t p61 = (uint8_t)(inb(PORT_61) & ~0x02u); /* speaker muted */

        outb(PORT_61, (uint8_t)(p61 & ~0x01u)); /* gate low: counter held */
        outb(PIT_CMD, 0xB0);                    /* ch2, lo/hi, mode 0 */
        outb(PIT_CH2, (uint8_t)(count & 0xFF));
        outb(PIT_CH2, (uint8_t)(count >> 8));
        outb(PORT_61, (uint8_t)(p61 | 0x01u)); /* gate high: counting */

        /* Bounded: on a board that does not route channel 2 back to port
         * 0x61 this must cost a moment, not the boot. */
        uint32_t i = 0;
        while (!(inb(PORT_61) & 0x20)) {
            if (++i == 200000u)
                return;
        }
    }
}
