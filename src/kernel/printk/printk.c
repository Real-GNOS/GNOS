/* SPDX-License-Identifier: GPL-2.0 */
/*
 * printk.c — Linux-like kernel log: a static record ring buffer, syslog
 * levels, registered consoles, spinlock protection, per-CPU/NMI contexts
 * and deferred (event-woken) console output. (GPLv2)
 *
 * Why a static .bss log_buf: the old klog ring was kmalloc()'d, so it did
 * not exist before kheap_init() and the earliest boot lines were lost.  This
 * ring is valid from the first instruction of kernel_entry(), in interrupt,
 * NMI and panic context, with no allocation anywhere on the emit path.
 *
 * The debug port (0xE9) is written synchronously at *emit* time and
 * byte-transparently (no timestamp, no <n> markers, the legacy \r transform)
 * because tools/verify/boot_assert.py anchors ^EXEC at the start of a line
 * and greps raw markers.  Records for the ring (dmesg/kmsg) are accumulated
 * into continuation lines and committed on '\n'.  The framebuffer/serial
 * consoles are drained from the ring by the [klogd] kthread on a wake event;
 * that is the deferred path.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <gnos/printk.h>
#include <gnos/smp.h>
#include <gnos/kstring.h>
#include <drm/drm_vsnprintf.h>
#include <gnos/timer.h>
#include <gnos/vfs.h>
#include <gnos/vmm.h> /* user_ptr_ok() */
#include <gnos/serial8250.h>
#include <gnos/fbcon.h>
#include <gnos/proc.h>  /* [klogd]: sched_block_timeout() / PROC_BLOCKED */

#define LOG_BUF_MAX  (256u * 1024u)
#define LOG_ALIGN    8u
#define LOG_LINE_MAX 1024u
#define SAFE_MAX     1024u

/* One record = this header followed by text_len bytes (the text includes its
 * terminating NUL).  `len` is the whole record, 8-byte aligned. */
struct printk_log {
    uint64_t ts_nsec;
    uint16_t len;
    uint16_t text_len;
    uint8_t  facility;
    uint8_t  level;
    uint8_t  flags;
    uint8_t  pad;
    uint64_t seq;
};
#define LOG_FLAG_CONT (1u << 0)

enum printk_context {
    PRINTK_CTX_NORMAL = 0,
    PRINTK_CTX_IRQ,
    PRINTK_CTX_NMI,
};

/* Per-CPU printk state.  Indexed by cpu_self()->id with a fallback to CPU 0
 * before GS is set up; deliberately NOT a field of cpu_t (its first slots are
 * mirrored in isr.asm). */
struct printk_ctx {
    uint32_t context;
    uint32_t recursion;
    uint32_t draining;
    uint32_t safe_len;
    uint32_t safe_pending;
    int      safe_level;
    char     safe_buf[SAFE_MAX];
};

/* The single open continuation record (Linux's log_cont), guarded by
 * logbuf_lock.  owner_cpu prevents two CPUs interleaving fragments. */
struct cont_state {
    char     buf[LOG_LINE_MAX];
    uint32_t len;
    int      level;
    int      facility;
    int      owner_cpu;
    int      open;
};

/* ---- global log state --------------------------------------------------- */
int console_loglevel         = CONSOLE_LOGLEVEL_DEFAULT;
int default_message_loglevel = DEFAULT_MESSAGE_LOGLEVEL;
int minimum_console_loglevel = MINIMUM_CONSOLE_LOGLEVEL;
int ignore_loglevel          = 0;

static char     g_log_buf[LOG_BUF_MAX] __attribute__((aligned(LOG_ALIGN)));
static uint32_t g_log_buf_len = LOG_BUF_MAX;
static uint32_t g_log_mask    = LOG_BUF_MAX - 1;
static uint32_t log_first_idx;
static uint32_t log_next_idx;
static uint32_t log_bytes;
static uint64_t log_first_seq;
static uint64_t log_next_seq;
static uint64_t syslog_seq;
static uint64_t clear_seq;
static uint64_t g_dropped;

/* 顺序读取游标：record_copy() 原本对每个 seq 都从 log_first_idx 重新遍历，
 * 而 syslog_read()/dev/kmsg 都是 seq 递增地读，整段日志因此是 O(N^2)。
 * 缓存下一个要读的记录偏移，命中时 O(1)；命中条件由记录头里的 seq 校验，
 * 环形覆盖或清环后自然失效并退回遍历。全程在 logbuf_lock 下访问。 */
static uint64_t g_read_seq = UINT64_MAX;
static uint32_t g_read_idx;

static spinlock_t logbuf_lock;
static spinlock_t console_lock;

static struct printk_ctx g_pctx[MAX_CPUS];
static int               g_percpu_ready;
static struct cont_state g_cont;

static struct console *g_consoles;
static uint32_t        g_console_pending;
static int             g_deferred;
static int             g_panicking;
static void           *g_klogd;
static uint64_t        g_ratelimit_tick;

static void     cont_flush(uint64_t now);
static uint64_t commit_record(const char *text, uint32_t text_len, int level, int facility,
                              uint8_t flags, uint64_t now);

/* ---- the always-on byte-transparent debug console ----------------------- */
static inline void port_outb(uint16_t port, uint8_t v)
{
    asm volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

/* Emit exactly the bytes the old dbg_putc() emitted, including the legacy
 * '\r' before '\n'.  No prefix, no filtering, no deferral.  Called at emit
 * time (NOT at record commit) so fragmented lines stay byte-exact in
 * build/dbg.log and make test's ^EXEC anchors keep matching. */
static void debugcon_write_raw(const char *text, unsigned len)
{
    unsigned i;
    for (i = 0; i < len; i++) {
        char c = text[i];
        if (c == '\n')
            port_outb(0xE9, (uint8_t)'\r');
        port_outb(0xE9, (uint8_t)c);
    }
}

static void debugcon_console_write(struct console *con, const char *text, unsigned len)
{
    (void)con;
    debugcon_write_raw(text, len);
}

/* CON_ANYTIME consoles are written at emit time and skipped by the drain;
 * this entry exists so the registry is complete (and is a real boot console). */
static struct console g_debugcon_console = {
    .name  = "debugcon",
    .write = debugcon_console_write,
    .flags = CON_ENABLED | CON_BOOT | CON_ANYTIME | CON_IGNORE_LOGLEVEL,
};

/* The real consoles.  Neither is CON_ANYTIME: the deferred drain formats
 * every record with format_ts() first, so these are the sinks that actually
 * show "[    0.000000] " -- unlike the byte-transparent 0xE9 debug port.
 * debugcon stays byte-exact because tools/verify/boot_assert.py anchors
 * ^EXEC at column zero of build/dbg.log. */
static void serial_console_write(struct console *con, const char *t, unsigned n)
{
    (void)con;
    for (unsigned i = 0; i < n; i++)
        serial8250_putc(t[i]);
}

static struct console g_serial_console = {
    .name  = "ttyS0",
    .write = serial_console_write,
    .flags = CON_ENABLED | CON_PRINTBUFFER,
};

static void fb_console_write(struct console *con, const char *t, unsigned n)
{
    /*
     * Linux's tty0 rule: a kernel message is drawn on the *active* console, so
     * it lands on whichever terminal the user is looking at.  Writing to
     * console 0 unconditionally (as this did) meant the log painted a fixed
     * cell buffer -- the one tty1 happened to own -- and destroyed that
     * terminal's screen while leaving every other terminal's alone.
     */
    int c = fbcon_active();

    (void)con;
    if (c < 0)
        c = FBCON_KCON;
    for (unsigned i = 0; i < n; i++) {
        if (t[i] == '\n') {
            /*
             * ONLCR, which is what a tty does to a kernel message in Linux:
             * down one row *and* back to column 0.  Leaving the column where
             * the last line ended (and swallowing the '\r' legacy callers
             * write) made the next record start mid-row and wrap -- the
             * "one line squeezes another into a line break" symptom.
             */
            fbcon_lf_on(c);
            fbcon_putc_on(c, '\r');
        } else {
            fbcon_putc_on(c, t[i]); /* '\r' -> column 0, inside the ANSI parser */
        }
    }
}

static struct console g_fb_console = {
    .name  = "tty0",
    .write = fb_console_write,
    .flags = CON_ENABLED | CON_PRINTBUFFER,
};

/* Called from main.c after fbcon_init() -- the framebuffer sink does not
 * exist at printk_init() time. */
void printk_register_fbcon_console(void)
{
    register_console(&g_fb_console);
}

/* ---- small helpers ------------------------------------------------------ */
static int printk_cpu(void)
{
    if (!g_percpu_ready)
        return 0;
    cpu_t *c = cpu_self();
    if (!c || (unsigned)c->id >= MAX_CPUS)
        return 0;
    return c->id;
}

static uint64_t printk_clock(void)
{
    /* TSC-backed monotonic nanoseconds once calibrated (printk_init calls
     * timer_tsc_calibrate()).  Until then -- and for early records committed
     * before the calibration point -- the 10 ms tick fallback applies, just
     * as it did before. */
    return timer_tsc_ns();
}

static void ring_copy_out(uint32_t off, void *dst, uint32_t n)
{
    uint32_t first = g_log_buf_len - off;
    if (first > n)
        first = n;
    memcpy(dst, g_log_buf + off, first);
    if (n > first)
        memcpy((char *)dst + first, g_log_buf, n - first);
}

static void ring_copy_in(uint32_t off, const void *src, uint32_t n)
{
    uint32_t first = g_log_buf_len - off;
    if (first > n)
        first = n;
    memcpy(g_log_buf + off, src, first);
    if (n > first)
        memcpy(g_log_buf, (const char *)src + first, n - first);
}

/* Linux-style "[    0.000000] " prefix.  The formatter ignores width, so the
 * padding is done by hand. */
static unsigned format_ts(char *dst, uint64_t ns)
{
    uint64_t sec  = ns / 1000000000ULL;
    uint64_t usec = (ns % 1000000000ULL) / 1000ULL;
    char     num[32];
    int      n, un, pad, j;
    unsigned i = 0;

    dst[i++] = '[';
    n = snprintf(num, sizeof(num), "%llu", (unsigned long long)sec);
    for (pad = 5 - n; pad > 0; pad--)
        dst[i++] = ' ';
    for (j = 0; j < n; j++)
        dst[i++] = num[j];
    dst[i++] = '.';
    un       = snprintf(num, sizeof(num), "%llu", (unsigned long long)usec);
    for (pad = 6 - un; pad > 0; pad--)
        dst[i++] = '0';
    for (j = 0; j < un; j++)
        dst[i++] = num[j];
    dst[i++] = ']';
    dst[i++] = ' ';
    return i;
}

/* ---- record commit (ring only: the debug port was written at emit time) - */
static uint64_t commit_record(const char *text, uint32_t text_len, int level, int facility,
                              uint8_t flags, uint64_t now)
{
    struct printk_log h;
    uint32_t rec = (uint32_t)((sizeof(h) + text_len + LOG_ALIGN - 1) & ~(uint32_t)(LOG_ALIGN - 1));

    if (rec > g_log_buf_len || text_len == 0)
        return log_next_seq;

    /* Evict whole oldest records until the new one fits. */
    while (log_bytes + rec > g_log_buf_len) {
        struct printk_log old;
        ring_copy_out(log_first_idx, &old, sizeof(old));
        if (old.len == 0 || old.len > log_bytes || old.len > g_log_buf_len) {
            log_first_idx = log_next_idx;
            log_bytes     = 0;
            log_first_seq = log_next_seq;
            break;
        }
        log_first_idx = (log_first_idx + old.len) & g_log_mask;
        log_bytes -= old.len;
        log_first_seq++;
        g_dropped++;
    }

    h.ts_nsec  = now;
    h.len      = (uint16_t)rec;
    h.text_len = (uint16_t)text_len;
    h.facility = (uint8_t)facility;
    h.level    = (uint8_t)(level < 0 ? default_message_loglevel : level);
    h.flags    = flags;
    h.pad      = 0;
    h.seq      = log_next_seq;

    ring_copy_in(log_next_idx, &h, sizeof(h));
    ring_copy_in((log_next_idx + sizeof(h)) & g_log_mask, text, text_len);
    log_next_idx = (log_next_idx + rec) & g_log_mask;
    log_bytes += rec;
    log_next_seq++;

    return h.seq;
}

/* ---- continuation records ---------------------------------------------- */
static void cont_start(int level, int facility, int cpu)
{
    g_cont.open      = 1;
    g_cont.len       = 0;
    g_cont.level     = level;
    g_cont.facility  = facility;
    g_cont.owner_cpu = cpu;
}

static void cont_flush(uint64_t now)
{
    if (!g_cont.open)
        return;
    /*
     * A record that is committed without a trailing '\n' makes the *next*
     * record start on the same line: the console sinks then write two
     * records into one row and the second one wraps.  Terminate here, once,
     * for every path (explicit '\n', line-limit flush, owner switch, panic
     * flush), so the ring never holds a half line.
     */
    if (g_cont.len < sizeof(g_cont.buf) - 1 &&
        (g_cont.len == 0 || g_cont.buf[g_cont.len - 1] != '\n'))
        g_cont.buf[g_cont.len++] = '\n';
    g_cont.buf[g_cont.len] = 0;
    commit_record(g_cont.buf, g_cont.len + 1, g_cont.level, g_cont.facility, LOG_FLAG_CONT, now);
    g_cont.open = 0;
    g_cont.len  = 0;
}

static void cont_put(const char *s, uint32_t len, int level, int facility, int cpu, uint64_t now)
{
    uint32_t i;
    for (i = 0; i < len; i++) {
        char c = s[i];
        if (!g_cont.open) {
            cont_start(level, facility, cpu);
        } else if (g_cont.owner_cpu != cpu) {
            cont_flush(now);
            cont_start(level, facility, cpu);
        }
        if (g_cont.len >= LOG_LINE_MAX - 1) {
            cont_flush(now);
            cont_start(level, facility, cpu);
        }
        g_cont.buf[g_cont.len++] = c;
        if (c == '\n')
            cont_flush(now);
    }
}

/* ---- per-CPU safe buffers (NMI / recursion, Linux printk_safe) --------- */
static void safe_append(int cpu, const char *text, unsigned len, int level)
{
    struct printk_ctx *c = &g_pctx[cpu];
    unsigned           i;
    if (!c->safe_len)
        c->safe_level = (level < 0) ? default_message_loglevel : level;
    debugcon_write_raw(text, len); /* byte-transparent even in NMI */
    for (i = 0; i < len; i++) {
        if (c->safe_len < SAFE_MAX - 1)
            c->safe_buf[c->safe_len++] = text[i];
    }
    c->safe_buf[c->safe_len] = 0;
    c->safe_pending          = 1;
}

static void safe_flush_all(void)
{
    int           cpu;
    unsigned long f;

    spin_lock_irqsave(&logbuf_lock, &f);
    for (cpu = 0; cpu < MAX_CPUS; cpu++) {
        struct printk_ctx *c = &g_pctx[cpu];
        char               buf[SAFE_MAX];
        uint32_t           n;
        uint64_t           now;
        if (!c->safe_pending || c->safe_len == 0)
            continue;
        n = c->safe_len;
        if (n >= SAFE_MAX)
            n = SAFE_MAX - 1;
        memcpy(buf, c->safe_buf, n);
        buf[n]          = 0;
        c->safe_len     = 0;
        c->safe_pending = 0;
        now             = printk_clock();
        if (g_cont.open)
            cont_flush(now);
        commit_record(buf, (uint32_t)strlen(buf) + 1, c->safe_level, 0, 0, now);
    }
    spin_unlock_irqrestore(&logbuf_lock, f);
}

/* ---- console draining --------------------------------------------------- */
static int console_drain(uint64_t upto, int force)
{
    struct console *con;
    int             work = 0;
    unsigned long   fl;

    for (con = g_consoles; con; con = con->next) {
        if (!(con->flags & CON_ENABLED) || (con->flags & CON_ANYTIME) || !con->write)
            continue;

        while (con->seq < upto) {
            struct printk_log h;
            char              text[LOG_LINE_MAX];
            uint32_t          tl;

            spin_lock_irqsave(&logbuf_lock, &fl);
            if (con->seq < log_first_seq) {
                uint64_t lost = log_first_seq - con->seq;
                con->seq      = log_first_seq;
                con->idx      = log_first_idx;
                spin_unlock_irqrestore(&logbuf_lock, fl);
                if (!(con->flags & CON_IGNORE_LOGLEVEL)) {
                    char msg[80];
                    int  n = snprintf(msg, sizeof(msg), "** %llu printk messages dropped **\n",
                                      (unsigned long long)lost);
                    if (n > 0)
                        con->write(con, msg, (unsigned)n);
                }
                work = 1;
                continue;
            }
            if (con->seq >= log_next_seq) {
                spin_unlock_irqrestore(&logbuf_lock, fl);
                break;
            }
            ring_copy_out(con->idx, &h, sizeof(h));
            if (h.len == 0 || h.len > g_log_buf_len || h.text_len == 0) {
                con->seq = log_next_seq;
                con->idx = log_next_idx;
                spin_unlock_irqrestore(&logbuf_lock, fl);
                break;
            }
            tl = h.text_len;
            if (tl > sizeof(text))
                tl = sizeof(text);
            ring_copy_out((con->idx + sizeof(h)) & g_log_mask, text, tl);
            spin_unlock_irqrestore(&logbuf_lock, fl);
            text[tl - 1] = 0;

            if (force || ignore_loglevel || (con->flags & CON_IGNORE_LOGLEVEL) ||
                h.level <= (uint8_t)console_loglevel) {
                /*
                 * Every sink that takes formatted records gets the same line:
                 * "[    0.123456] text\n".  `force` (panic) means "ignore
                 * loglevel", it does not mean "drop the timestamp" -- a panic
                 * log with no timestamps cannot be lined up against a serial
                 * capture, which is the only other copy that survives.
                 */
                char     line[LOG_LINE_MAX + 32];
                unsigned i    = format_ts(line, h.ts_nsec);
                unsigned tlen = tl - 1;
                if (i + tlen > sizeof(line))
                    tlen = (unsigned)sizeof(line) - i;
                memcpy(line + i, text, tlen);
                con->write(con, line, i + tlen);
            }
            con->idx = (con->idx + h.len) & g_log_mask;
            con->seq++;
            work = 1;
        }
    }
    return work;
}

/* Strict lock order: console_lock -> logbuf_lock.  Never the reverse. */
static void console_lock_flush(uint64_t upto, int force)
{
    struct printk_ctx *ctx = &g_pctx[printk_cpu()];
    unsigned long      f;

    if (ctx->draining)
        return;
    ctx->draining = 1;
    safe_flush_all();
    spin_lock_irqsave(&console_lock, &f);
    console_drain(upto, force);
    spin_unlock_irqrestore(&console_lock, f);
    ctx->draining = 0;
}

void console_unlock(void)
{
    __atomic_store_n(&g_console_pending, 0u, __ATOMIC_RELEASE);
    console_lock_flush(log_next_seq, 0);
}

/* The [klogd] deferred-console thread (proc.c spawns it after kthreadd):
 * drain pending records into the consoles, then sleep until the next
 * wake_up_klogd() / printk_tick() re-arm.  The timeout backstop is what
 * keeps the consoles current when a wake raced the park: the CAS in
 * proc_try_wake_klogd() can only fire on a task already marked
 * PROC_BLOCKED, so a printk that lands between the drain and the park
 * would otherwise sit until the next message arrives. */
static void klogd_main(void *arg)
{
    (void)arg;
    unsigned long loops = 0, wakes = 0, drained = 0;
    for (;;) {
        while (printk_pending()) {
            console_unlock();
            drained++;
        }
        loops++;
        /* DIAG: byte-transparent liveness/rate proof for the deferred loop;
         * remove once the fbcon stall is root-caused. */
        if ((loops & 0x3F) == 1) {
            char b[48];
            int  n = 0;
            const char *pre = "KLOGD loops=";
            for (const char *p = pre; *p; p++)
                b[n++] = *p;
            uint64_t v = loops;
            char     tmp[24];
            int     tn = 0;
            if (!v)
                tmp[tn++] = '0';
            while (v) {
                tmp[tn++] = (char)('0' + (v % 10));
                v /= 10;
            }
            while (tn)
                b[n++] = tmp[--tn];
            b[n++] = ' ';
            b[n++] = 'w';
            b[n++] = '=';
            v = wakes;
            tn = 0;
            if (!v)
                tmp[tn++] = '0';
            while (v) {
                tmp[tn++] = (char)('0' + (v % 10));
                v /= 10;
            }
            while (tn)
                b[n++] = tmp[--tn];
            b[n++] = ' ';
            b[n++] = 'd';
            b[n++] = '=';
            v = drained;
            tn = 0;
            if (!v)
                tmp[tn++] = '0';
            while (v) {
                tmp[tn++] = (char)('0' + (v % 10));
                v /= 10;
            }
            while (tn)
                b[n++] = tmp[--tn];
            b[n++] = '\n';
            debugcon_write_raw(b, (unsigned)n);
        }
        wakes++;
        sched_block_timeout(WAIT_KLOGD, 1);
    }
}

/* Spawn [klogd] and hand its proc_t to the drain machinery.  Must run
 * after proc_spawn_kthreadd(): kthread_create() only queues work for PID 2
 * to execute.  Returns 0 on success. */
int printk_spawn_klogd(void)
{
    proc_t *p = kthread_create("klogd", klogd_main, NULL);
    if (!p)
        return -1;
    printk_set_klogd(p);
    printk_deferred_enable(); /* switch the emit path off the synchronous drain */
    return 0;
}

void register_console(struct console *con)
{
    unsigned long f, f2;
    if (!con)
        return;
    spin_lock_irqsave(&console_lock, &f);
    spin_lock_irqsave(&logbuf_lock, &f2);
    if (con->flags & CON_PRINTBUFFER) {
        con->seq = log_first_seq;
        con->idx = log_first_idx;
    } else {
        con->seq = log_next_seq;
        con->idx = log_next_idx;
    }
    con->next  = g_consoles;
    g_consoles = con;
    spin_unlock_irqrestore(&logbuf_lock, f2);
    spin_unlock_irqrestore(&console_lock, f);
}

void unregister_console(struct console *con)
{
    struct console **pp;
    unsigned long    f;
    if (!con)
        return;
    spin_lock_irqsave(&console_lock, &f);
    for (pp = &g_consoles; *pp; pp = &(*pp)->next) {
        if (*pp == con) {
            *pp       = con->next;
            con->next = NULL;
            break;
        }
    }
    spin_unlock_irqrestore(&console_lock, f);
}

/* ---- deferred wake ------------------------------------------------------ */
static void wake_up_klogd(void)
{
    __atomic_store_n(&g_console_pending, 1u, __ATOMIC_RELEASE);
    if (g_klogd && g_deferred)
        proc_try_wake_klogd(g_klogd);
}

static void printk_tail(void)
{
    if (g_deferred && !g_panicking)
        wake_up_klogd();
    else
        console_lock_flush(log_next_seq, g_panicking ? 1 : 0);
}

/* ---- emit path ---------------------------------------------------------- */
static int printk_emit_ex(const char *text, unsigned len, int level, int facility, uint8_t flags,
                          int suppress_tail)
{
    int                cpu = printk_cpu();
    struct printk_ctx *ctx = &g_pctx[cpu];
    unsigned long      f;
    uint64_t           now;

    if (ctx->context == PRINTK_CTX_NMI || ctx->recursion) {
        safe_append(cpu, text, len, level);
        return (int)len;
    }

    spin_lock_irqsave(&logbuf_lock, &f);
    ctx->recursion = 1;
    debugcon_write_raw(text, len); /* byte-transparent, serialized */
    now = printk_clock();
    if (level < 0) {
        cont_put(text, len, default_message_loglevel, facility, cpu, now);
    } else {
        if (g_cont.open)
            cont_flush(now);
        commit_record(text, len + 1, level, facility, flags, now);
    }
    ctx->recursion = 0;
    spin_unlock_irqrestore(&logbuf_lock, f);

    if (suppress_tail)
        __atomic_store_n(&g_console_pending, 1u, __ATOMIC_RELEASE);
    else
        printk_tail();
    return (int)len;
}

static int vprintk_ex(const char *fmt, va_list args, int suppress_tail)
{
    char        buf[LOG_LINE_MAX];
    const char *text  = fmt;
    int         level = default_message_loglevel;
    int         n;
    unsigned    len;

    if (!fmt)
        return 0;
    if (fmt[0] == '<' && fmt[2] == '>') {
        if (fmt[1] >= '0' && fmt[1] <= '7') {
            level = fmt[1] - '0';
            text  = fmt + 3;
        } else if (fmt[1] == 'c') {
            level = -1;
            text  = fmt + 3;
        }
    }
    n   = vsnprintf(buf, sizeof(buf), text, args);
    len = (n > 0) ? (unsigned)n : 0u;
    if (len >= sizeof(buf))
        len = sizeof(buf) - 1;
    buf[len] = 0;
    return printk_emit_ex(buf, len, level, 0, 0, suppress_tail);
}

int vprintk(const char *fmt, va_list args)
{
    return vprintk_ex(fmt, args, 0);
}

int printk(const char *fmt, ...)
{
    va_list args;
    int     n;
    va_start(args, fmt);
    n = vprintk(fmt, args);
    va_end(args);
    return n;
}

void printk_deferred(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    (void)vprintk_ex(fmt, args, 1);
    va_end(args);
}

/* Compatibility sink: raw text, possibly a fragment of a line.  All the old
 * dbg_puts/dbg_puts_hex/console_puts calls land here.  The debug port sees
 * the exact bytes immediately; the ring gets ONE clean record per
 * newline-terminated line.
 *
 * The record carries default_message_loglevel, not LOGLEVEL_INFO, and that
 * distinction is the difference between "the screen shows the kernel talking"
 * and "the screen shows nothing": with console_loglevel at its KERN_WARNING
 * default, an INFO record (6) is filtered out of tty0/ttyS0 entirely, so every
 * legacy line -- and its "[    0.000000] " prefix with it -- vanished from
 * fbcon and serial while the byte-transparent 0xE9 port kept printing, which
 * looks like "klog never reached the screen".  Default message level (4)
 * passes the filter; a userspace /dev/kmsg relay that says "<6>" still does
 * not, so journald forwarding cannot flood the VT. */
void printk_compat_emit(const char *s, uint32_t len)
{
    int                cpu;
    struct printk_ctx *ctx;
    unsigned long      f;

    if (!s || !len)
        return;
    cpu = printk_cpu();
    ctx = &g_pctx[cpu];
    if (ctx->context == PRINTK_CTX_NMI || ctx->recursion) {
        safe_append(cpu, s, len, default_message_loglevel);
        return;
    }
    spin_lock_irqsave(&logbuf_lock, &f);
    ctx->recursion = 1;
    debugcon_write_raw(s, len); /* byte-transparent, serialized */
    cont_put(s, len, default_message_loglevel, 0, cpu, printk_clock());
    ctx->recursion = 0;
    spin_unlock_irqrestore(&logbuf_lock, f);
    printk_tail();
}

int printk_emit_user(const char *text, unsigned len, int level)
{
    char     buf[LOG_LINE_MAX];
    unsigned n = len;
    if (n >= sizeof(buf))
        n = sizeof(buf) - 1;
    memcpy(buf, text, n);
    buf[n] = 0;
    return printk_emit_ex(buf, n, level, 0, 0, 0);
}

/* ---- init / boot parameters -------------------------------------------- */
static unsigned parse_uint(const char **pp)
{
    unsigned    v = 0;
    const char *p = *pp;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + (unsigned)(*p - '0');
        p++;
    }
    *pp = p;
    return v;
}

int printk_parse_param(const char *tok)
{
    if (!tok)
        return 0;
    if (!strncmp(tok, "loglevel=", 9)) {
        const char *p = tok + 9;
        unsigned    v = parse_uint(&p);
        if (v > (unsigned)LOGLEVEL_DEBUG)
            v = LOGLEVEL_DEBUG;
        if (v < (unsigned)minimum_console_loglevel)
            v = (unsigned)minimum_console_loglevel;
        console_loglevel = (int)v;
        return 1;
    }
    if (!strcmp(tok, "ignore_loglevel")) {
        /* "Show everything" is now stronger than the default level, so it has
         * to name the loudest level instead of reusing the default one. */
        ignore_loglevel  = 1;
        console_loglevel = LOGLEVEL_DEBUG;
        return 1;
    }
    if (!strcmp(tok, "quiet")) {
        console_loglevel = LOGLEVEL_WARNING;
        return 1;
    }
    if (!strncmp(tok, "log_buf_len=", 12)) {
        const char   *p = tok + 12;
        unsigned long v = parse_uint(&p);
        uint32_t      n;
        if (*p == 'K' || *p == 'k')
            v *= 1024UL;
        else if (*p == 'M' || *p == 'm')
            v *= 1024UL * 1024UL;
        /* Static .bss: indices are modulo g_log_mask, so the length can only
         * be chosen before the first record is committed. */
        if (log_next_seq != 0 || v < 4096UL)
            return 1;
        if (v > LOG_BUF_MAX)
            v = LOG_BUF_MAX;
        n = 4096u;
        while (n < LOG_BUF_MAX && (uint32_t)(n * 2u) <= v)
            n *= 2u;
        g_log_buf_len = n;
        g_log_mask    = n - 1;
        return 1;
    }
    return 0;
}

static void printk_parse_cmdline(const char *s)
{
    char     tok[64];
    unsigned n;
    while (s && *s) {
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s)
            break;
        n = 0;
        while (*s && *s != ' ' && *s != '\t') {
            if (n < sizeof(tok) - 1)
                tok[n++] = *s;
            s++;
        }
        tok[n] = 0;
        printk_parse_param(tok);
    }
}

void printk_init(const char *cmdline)
{
    g_log_buf_len            = LOG_BUF_MAX;
    g_log_mask               = LOG_BUF_MAX - 1;
    console_loglevel         = CONSOLE_LOGLEVEL_DEFAULT;
    default_message_loglevel = DEFAULT_MESSAGE_LOGLEVEL;
    minimum_console_loglevel = MINIMUM_CONSOLE_LOGLEVEL;
    ignore_loglevel          = 0;
    spin_lock_init(&logbuf_lock);
    spin_lock_init(&console_lock);
    g_read_seq = UINT64_MAX; /* 清环后序号会复用，顺序读缓存必须失效 */
    printk_parse_cmdline(cmdline);
    g_deferred     = 0;
    g_panicking    = 0;
    g_percpu_ready = 0;
    /* Calibrate while PIT channel 2 is available and IRQ 0 is still masked;
     * without this every timestamp would end in ".000000". */
    timer_tsc_calibrate();
    register_console(&g_debugcon_console);
    register_console(&g_serial_console);
}

void printk_set_percpu_ready(void)
{
    g_percpu_ready = 1;
}
void printk_set_klogd(void *p)
{
    g_klogd = p;
}

void printk_deferred_enable(void)
{
    g_deferred = 1;
    console_lock_flush(log_next_seq, 0);
    wake_up_klogd();
}

/* ---- context hooks / panic / misc --------------------------------------- */
void printk_irq_enter(void)
{
    g_pctx[printk_cpu()].context = PRINTK_CTX_IRQ;
}
void printk_irq_exit(void)
{
    g_pctx[printk_cpu()].context = PRINTK_CTX_NORMAL;
}
void printk_nmi_enter(void)
{
    g_pctx[printk_cpu()].context = PRINTK_CTX_NMI;
}
void printk_nmi_exit(void)
{
    g_pctx[printk_cpu()].context = PRINTK_CTX_NORMAL;
}

void printk_tick(void)
{
    if (__atomic_load_n(&g_console_pending, __ATOMIC_ACQUIRE) && g_klogd && g_deferred)
        proc_try_wake_klogd(g_klogd);
}

void printk_zap_locks(void)
{
    int i;
    g_panicking = 1;
    __atomic_store_n(&logbuf_lock.v, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&console_lock.v, 0u, __ATOMIC_RELEASE);
    for (i = 0; i < MAX_CPUS; i++) {
        g_pctx[i].recursion = 0;
        g_pctx[i].draining  = 0;
    }
}

void console_flush_on_panic(void)
{
    unsigned long f;
    /* Commit any half-built continuation line before the final drain. */
    spin_lock_irqsave(&logbuf_lock, &f);
    if (g_cont.open)
        cont_flush(printk_clock());
    spin_unlock_irqrestore(&logbuf_lock, f);
    console_lock_flush(log_next_seq, 1);
}

int printk_ratelimit(void)
{
    uint64_t now = timer_ticks();
    if (now - g_ratelimit_tick < 10u)
        return 0;
    g_ratelimit_tick = now;
    return 1;
}

int printk_pending(void)
{
    return __atomic_load_n(&g_console_pending, __ATOMIC_ACQUIRE) != 0u;
}

/* ---- record readers (syslog(2), /dev/kmsg) ------------------------------ */
uint64_t printk_first_seq(void)
{
    return log_first_seq;
}
uint64_t printk_next_seq(void)
{
    return log_next_seq;
}

/* 调用者持 logbuf_lock：求出 seq 对应记录在环里的字节偏移。
 * 顺序读取（上一个记录的下一个）直接走 g_read_idx，命中即 O(1)。 */
static int record_index(uint64_t seq, uint32_t *idx)
{
    struct printk_log h;
    uint64_t          s;

    if (seq < log_first_seq || seq >= log_next_seq)
        return 0;
    if (log_next_seq - seq > 1000000ULL)
        return 0;

    if (seq == g_read_seq) {
        ring_copy_out(g_read_idx, &h, sizeof(h));
        if (h.seq == seq && h.len && h.len <= g_log_buf_len) {
            *idx = g_read_idx;
            return 1;
        }
    }

    s    = log_first_seq;
    *idx = log_first_idx;
    while (s < seq) {
        ring_copy_out(*idx, &h, sizeof(h));
        if (h.len == 0 || h.len > g_log_buf_len)
            return 0;
        *idx = (*idx + h.len) & g_log_mask;
        s++;
    }
    return 1;
}

static int record_copy(uint64_t seq, char *out, unsigned cap, int kmsg, int with_ts)
{
    struct printk_log h;
    char              text[LOG_LINE_MAX];
    uint32_t          idx, tl;

    if (cap == 0)
        return 0;
    if (seq < log_first_seq)
        seq = log_first_seq;
    if (!record_index(seq, &idx))
        return 0;
    ring_copy_out(idx, &h, sizeof(h));
    if (h.len == 0 || h.len > g_log_buf_len || h.text_len == 0)
        return 0;
    /* 下一次顺序读直接命中；记录被覆盖/清环时头部 seq 校验会让它自动失效。 */
    g_read_seq = seq + 1;
    g_read_idx = (idx + h.len) & g_log_mask;
    tl = h.text_len;
    if (tl > sizeof(text))
        tl = sizeof(text);
    ring_copy_out((idx + sizeof(h)) & g_log_mask, text, tl);
    text[tl - 1] = 0;

    if (!kmsg) {
        unsigned n = (unsigned)strlen(text);
        if (with_ts) {
            /* klog op 2 (syslog(2) op 3): Linux's read-all carries the same
             * "[    0.000000] " human prefix the deferred consoles get. */
            unsigned i = format_ts(out, h.ts_nsec);
            if (i + n > cap)
                n = cap > i ? cap - i : 0;
            memcpy(out + i, text, n);
            return (int)(i + n);
        }
        if (n > cap)
            n = cap;
        memcpy(out, text, n);
        return (int)n;
    }
    {
        /* Third field is microseconds since boot, not nanoseconds: journald
         * parses this as usec (kmsg_dump/kmsg printk do the same division),
         * and a ns value makes every entry land about 1000x in the future. */
        int n =
            snprintf(out, cap, "%u,%llu,%llu,%u;%s\n", (unsigned)h.level, (unsigned long long)h.seq,
                     (unsigned long long)(h.ts_nsec / 1000), (unsigned)h.flags, text);
        if (n <= 0)
            return 0;
        return (n > (int)cap) ? (int)cap : n;
    }
}

int printk_read_flat(uint64_t seq, char *out, unsigned cap)
{
    unsigned long f;
    int           n;
    spin_lock_irqsave(&logbuf_lock, &f);
    n = record_copy(seq, out, cap, 0, 0);
    spin_unlock_irqrestore(&logbuf_lock, f);
    return n;
}

int printk_read_ts(uint64_t seq, char *out, unsigned cap)
{
    unsigned long f;
    int n;
    spin_lock_irqsave(&logbuf_lock, &f);
    n = record_copy(seq, out, cap, 0, 1);
    spin_unlock_irqrestore(&logbuf_lock, f);
    return n;
}

int printk_read_kmsg(uint64_t seq, char *out, unsigned cap)
{
    unsigned long f;
    int           n;
    spin_lock_irqsave(&logbuf_lock, &f);
    n = record_copy(seq, out, cap, 1, 0);
    spin_unlock_irqrestore(&logbuf_lock, f);
    return n;
}

/* SYSLOG_ACTION_CLEAR only moves the read-all cursor: it does not wipe the
 * ring and must not disturb SYSLOG_ACTION_READ (which drains via syslog_seq)
 * or SYSLOG_ACTION_SIZE_UNREAD. */
void printk_clear(void)
{
    unsigned long f;
    spin_lock_irqsave(&logbuf_lock, &f);
    clear_seq = log_next_seq;
    spin_unlock_irqrestore(&logbuf_lock, f);
}

uint64_t printk_log_buffer_size(void)
{
    return g_log_buf_len;
}

uint64_t printk_log_unread_len(void)
{
    struct printk_log h;
    unsigned long     f;
    uint64_t          seq, s, n = 0;
    uint32_t          idx;

    spin_lock_irqsave(&logbuf_lock, &f);
    seq = syslog_seq < log_first_seq ? log_first_seq : syslog_seq;
    idx = log_first_idx;
    s   = log_first_seq;
    while (s < seq) {
        ring_copy_out(idx, &h, sizeof(h));
        if (h.len == 0 || h.len > g_log_buf_len)
            break;
        idx = (idx + h.len) & g_log_mask;
        s++;
    }
    while (s < log_next_seq) {
        ring_copy_out(idx, &h, sizeof(h));
        if (h.len == 0 || h.len > g_log_buf_len)
            break;
        n += h.text_len ? h.text_len - 1 : 0;
        idx = (idx + h.len) & g_log_mask;
        s++;
    }
    spin_unlock_irqrestore(&logbuf_lock, f);
    return n;
}

static int64_t syslog_read(uint64_t buf, uint64_t len, int drain, uint64_t start, int with_ts)
{
    char          tmp[LOG_LINE_MAX];
    uint64_t      seq = start;
    uint64_t      off = 0;
    unsigned long f;

    if (!len)
        return 0;
    if (!user_ptr_ok(buf, len))
        return -E_FAULT;
    while (off < len) {
        int      n = with_ts ? printk_read_ts(seq, tmp, sizeof(tmp))
                             : printk_read_flat(seq, tmp, sizeof(tmp));
        uint64_t take;
        if (n <= 0)
            break;
        take = (uint64_t)n;
        if (take > len - off)
            take = len - off;
        memcpy((void *)(uintptr_t)(buf + off), tmp, (size_t)take);
        off += take;
        seq++;
    }
    if (drain) {
        spin_lock_irqsave(&logbuf_lock, &f);
        syslog_seq = seq;
        spin_unlock_irqrestore(&logbuf_lock, f);
    }
    return (int64_t)off;
}

static int64_t syslog_clear_all(void)
{
    struct console *con;
    unsigned long   f, f2;
    spin_lock_irqsave(&console_lock, &f);
    spin_lock_irqsave(&logbuf_lock, &f2);
    log_first_idx = log_next_idx = 0;
    log_bytes                    = 0;
    log_first_seq = log_next_seq = 0;
    syslog_seq                   = 0;
    clear_seq                    = 0;
    g_dropped                    = 0;
    g_read_seq                   = UINT64_MAX;
    g_cont.open                  = 0;
    g_cont.len                   = 0;
    for (con = g_consoles; con; con = con->next) {
        con->seq = 0;
        con->idx = 0;
    }
    spin_unlock_irqrestore(&logbuf_lock, f2);
    spin_unlock_irqrestore(&console_lock, f);
    return 0;
}

static int64_t syslog_write(uint64_t buf, uint64_t len)
{
    char        tmp[LOG_LINE_MAX];
    const char *text  = tmp;
    int         level = LOGLEVEL_INFO;
    if (!len)
        return 0;
    if (len >= sizeof(tmp))
        len = sizeof(tmp) - 1;
    if (!user_ptr_ok(buf, len))
        return -E_FAULT;
    memcpy(tmp, (const void *)(uintptr_t)buf, len);
    tmp[len] = 0;
    if (tmp[0] == '<' && tmp[1] >= '0' && tmp[1] <= '7' && tmp[2] == '>') {
        level = tmp[1] - '0';
        text  = tmp + 3;
    }
    printk_emit_user(text, (unsigned)strlen(text), level);
    return 0;
}

int64_t printk_syslog(uint64_t op, uint64_t buf, uint64_t len)
{
    switch (op) {
    case 0:
        return syslog_read(buf, len, 1, syslog_seq, 0); /* op 0: raw line */
    case 2:
        return syslog_read(buf, len, 0, clear_seq, 1); /* op 2: [ts], from clear cursor */
    case 3: {
        unsigned long f;
        spin_lock_irqsave(&logbuf_lock, &f);
        syslog_seq = log_next_seq;
        spin_unlock_irqrestore(&logbuf_lock, f);
        return 0;
    }
    case 6:
        return syslog_clear_all();
    case 9:
    case 10:
        return syslog_write(buf, len);
    default:
        return -E_INVAL;
    }
}
