/* SPDX-License-Identifier: GPL-2.0 */
/*
 * timer.h — the 8253/8254 programmable interval timer on IRQ 0. (GPLv2)
 *
 * The timer is what turns cooperative multitasking into pre-emptive
 * multitasking: without it a user program that never makes a system call
 * would own the CPU forever, and Ctrl-C could never be delivered to it.
 */
#ifndef GNUCOS_TIMER_H
#define GNUCOS_TIMER_H

#include <stdint.h>

/*
 * The scheduler tick rate.  This is not a free parameter: it is the value
 * libc reports as sysconf(_SC_CLK_TCK) and the unit that times(2), AT_CLKTCK
 * and c_cc[VTIME] are all denominated in, so the kernel and user space have
 * to agree on it.  100 Hz makes a tick exactly 10 ms.
 */
#define SCHED_HZ 100

/* Program the PIT to `hz` ticks per second and hook it to the scheduler. */
void timer_init(unsigned hz);

/* Ticks since boot. */
uint64_t timer_ticks(void);

/*
 * Per-core CPU time accounting for /proc/stat.  The timer interrupt charges
 * one tick per core into a user/system/idle bucket; these read the totals
 * back out.  `cpu_tick_buckets` fills the three counters of one core (NULL
 * entries are skipped), `cpu_tick_total` is the sum of all three.
 */
void cpu_tick_buckets(int core, uint64_t *user, uint64_t *system, uint64_t *idle);
uint64_t cpu_tick_total(int core);

/*
 * Seconds between the Unix epoch and the moment the kernel booted, read
 * once from the CMOS real-time clock.  Adding this to the tick counter is
 * what turns a monotonic counter into a wall clock -- without it every file
 * the system writes is stamped 1970 and `make` sees its own output as older
 * than its input.  Returns 0 if the RTC could not be read, which keeps the
 * old boot-relative behaviour rather than inventing a date.
 */
uint64_t timer_boot_epoch(void);

/*
 * Re-anchor the wall clock: the next clock_gettime(CLOCK_REALTIME) reports
 * `epoch_sec + uptime`.  clock_settime(2) uses this; settimeofday() has no
 * separate settler because it is the same anchor with microseconds packed in.
 */
void timer_set_boot_epoch(uint64_t epoch_sec);

/* Busy-wait for a real number of milliseconds.  Works before timer_init(),
 * with interrupts still masked, because it polls PIT channel 2 rather than
 * counting IRQ 0.  Drivers use it where a device specifies a settling time. */
void timer_delay_ms(unsigned ms);

/*
 * High-resolution monotonic nanoseconds from the TSC.  timer_ticks() alone
 * has 10 ms granularity, which makes every kernel log timestamp end in
 * ".000000".  timer_tsc_calibrate() samples the TSC against PIT channel 2
 * once (works before timer_init); until it is called, timer_tsc_ns() falls
 * back to the coarse tick counter.
 */
void timer_tsc_calibrate(void);
uint64_t timer_tsc_ns(void);

#endif
