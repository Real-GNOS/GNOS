/* SPDX-License-Identifier: GPL-2.0 */
/*
 * printk.h — Linux-like kernel log: a record ring buffer, syslog levels,
 * registered consoles and deferred console output. (GPLv2)
 *
 * This is the one entry point every kernel message goes through.  It replaces
 * the old direct-to-framebuffer / direct-to-debug-port printing: a printk()
 * formats a line, stores it as a struct printk_log record in a static .bss
 * log_buf, and hands it to the console subsystem.  The debug port (0xE9) is
 * emitted synchronously and byte-transparently because `make test` greps that
 * stream; the framebuffer and serial consoles are drained by the [klogd]
 * kernel thread on an event wake.
 *
 * Deliberately not solved here: Linux's extended %p* format specifiers (the
 * formatter in drm_vsnprintf.c is intentionally minimal), per-console log
 * levels, and the lockless prb ring (GNOS uses one logbuf_lock, Linux-style
 * for the pre-5.10 era).
 */
#ifndef GNUCOS_PRINTK_H
#define GNUCOS_PRINTK_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* ---- syslog levels ------------------------------------------------------
 * A message may begin with one of these strings.  printk() strips the prefix
 * and stores the numeric level in the record.  KERN_CONT appends to the
 * previous, unterminated record (Linux's log_cont). */
#define KERN_EMERG   "<0>" /* system is unusable                   */
#define KERN_ALERT   "<1>" /* action must be taken immediately    */
#define KERN_CRIT    "<2>" /* critical conditions                 */
#define KERN_ERR     "<3>" /* error conditions                    */
#define KERN_WARNING "<4>" /* warning conditions                  */
#define KERN_NOTICE  "<5>" /* normal but significant condition    */
#define KERN_INFO    "<6>" /* informational                       */
#define KERN_DEBUG   "<7>" /* debug-level messages                */
#define KERN_CONT    "<c>" /* continuation of the previous line   */

#define LOGLEVEL_EMERG   0
#define LOGLEVEL_ALERT   1
#define LOGLEVEL_CRIT    2
#define LOGLEVEL_ERR     3
#define LOGLEVEL_WARNING 4
#define LOGLEVEL_NOTICE  5
#define LOGLEVEL_INFO    6
#define LOGLEVEL_DEBUG   7

#define CONSOLE_LOGLEVEL_DEFAULT 4 /* KERN_WARNING: a distro-style default */
#define DEFAULT_MESSAGE_LOGLEVEL 4 /* printk() with no KERN_* prefix */
#define MINIMUM_CONSOLE_LOGLEVEL 1

extern int console_loglevel;
extern int default_message_loglevel;
extern int minimum_console_loglevel;
extern int ignore_loglevel;

/* ---- the printk API ----------------------------------------------------- */
int  printk(const char *fmt, ...);
int  vprintk(const char *fmt, va_list args);
void printk_deferred(const char *fmt, ...);
int  printk_ratelimit(void);

/* Compatibility emit: append raw text (which may be a fragment of a line)
 * to the current continuation record.  Used by dbg_puts/console_puts. */
void printk_compat_emit(const char *s, uint32_t len);

/* Emit a NUL-terminated string at an explicit level (user-space writers). */
int printk_emit_user(const char *text, unsigned len, int level);

#ifndef pr_fmt
#define pr_fmt(fmt) fmt
#endif
#define pr_emerg(fmt, ...)  printk(KERN_EMERG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_alert(fmt, ...)  printk(KERN_ALERT pr_fmt(fmt), ##__VA_ARGS__)
#define pr_crit(fmt, ...)   printk(KERN_CRIT pr_fmt(fmt), ##__VA_ARGS__)
#define pr_err(fmt, ...)    printk(KERN_ERR pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn(fmt, ...)   printk(KERN_WARNING pr_fmt(fmt), ##__VA_ARGS__)
#define pr_notice(fmt, ...) printk(KERN_NOTICE pr_fmt(fmt), ##__VA_ARGS__)
#define pr_info(fmt, ...)   printk(KERN_INFO pr_fmt(fmt), ##__VA_ARGS__)
#define pr_debug(fmt, ...)  printk(KERN_DEBUG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_cont(fmt, ...)   printk(KERN_CONT pr_fmt(fmt), ##__VA_ARGS__)

/* ---- consoles -----------------------------------------------------------
 * A console is any sink that can emit a line of text.  `seq`/`idx` are its
 * cursor into the record ring (Linux's console_seq); CON_ANYTIME consoles are
 * written synchronously at commit time and are skipped by the drain. */
struct console {
    char name[16];
    void (*write)(struct console *con, const char *text, unsigned len);
    unsigned        flags;
    uint32_t        idx;
    uint64_t        seq;
    struct console *next;
};

#define CON_ENABLED         (1u << 0)
#define CON_BOOT            (1u << 1)
#define CON_PRINTBUFFER     (1u << 2) /* replay buffered records on register */
#define CON_ANYTIME         (1u << 3) /* emit synchronously, byte-transparent */
#define CON_IGNORE_LOGLEVEL (1u << 4)

void register_console(struct console *con);
void unregister_console(struct console *con);
/* The framebuffer console is registered separately, once fbcon_init() ran. */
void printk_register_fbcon_console(void);
/* Spawn the [klogd] deferred-console thread and switch the emit path over to
 * it.  Must run after proc_spawn_kthreadd().  Returns 0 on success. */
int  printk_spawn_klogd(void);
void console_unlock(void); /* [klogd]: drain pending records */
int  printk_pending(void);

/* ---- lifecycle / context ------------------------------------------------ */
void printk_init(const char *cmdline);    /* call before the first printk ever */
void printk_set_percpu_ready(void);       /* after gdt_init() sets GS */
void printk_set_klogd(void *p);           /* the [klogd] proc_t */
void printk_deferred_enable(void);        /* switch to event-wake draining */
int  printk_parse_param(const char *tok); /* loglevel=/quiet/... -> 1 if used */

void printk_irq_enter(void);
void printk_irq_exit(void);
void printk_nmi_enter(void);
void printk_nmi_exit(void);
void printk_tick(void); /* timer-IRQ watchdog hook */

void printk_zap_locks(void);       /* panic: force-release both locks */
void console_flush_on_panic(void); /* panic: synchronous final drain */

/* ---- record readers (syslog(2), /dev/kmsg) ------------------------------ */
uint64_t printk_first_seq(void);
uint64_t printk_next_seq(void);
void     printk_clear(void);           /* SYSLOG_ACTION_CLEAR: log cursor only */
uint64_t printk_log_unread_len(void);  /* SYSLOG_ACTION_SIZE_UNREAD */
uint64_t printk_log_buffer_size(void); /* SYSLOG_ACTION_SIZE_BUFFER */
int      printk_read_flat(uint64_t seq, char *out, unsigned cap);
int      printk_read_ts(uint64_t seq, char *out, unsigned cap); /* human [ts] prefix */
int      printk_read_kmsg(uint64_t seq, char *out, unsigned cap);
int64_t  printk_syslog(uint64_t op, uint64_t buf, uint64_t len);

/* proc.c: make the [klogd] thread runnable without ever calling schedule()
 * from printk (which may run while this CPU already holds g_proc_lock). */
int proc_try_wake_klogd(void *p);

#endif /* GNUCOS_PRINTK_H */
