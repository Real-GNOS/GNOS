# GNOS: Linux-like `printk` / `klog` ring-buffer subsystem

## Context

GNOS has printed diagnostics "directly to the framebuffer / debug port" for months via
`dbg_*` (port `0xE9`), `plogk`, `console_puts`. There is a partial `src/kernel/printk/klog.c`
— a 256 KB **byte** ring — but it is heap-allocated (`kmalloc`, unusable before
`kheap_init`), completely unlocked, has no records/levels/timestamps/sequence numbers,
no registered consoles, no deferred output, and is not safe from IRQ/NMI/SMP/panic.

Goal: a **genuinely Linux-like** kernel log that completely replaces the old mechanism:
a static `.bss` `log_buf` of variable-length `struct printk_log` records, `KERN_*` levels +
`pr_*` macros, `struct console` + `register_console()`, `console_loglevel` filtering,
`syslog(2)`/`dmesg`/`/dev/kmsg` userspace ABI — all protected by spinlocks, safe from every
context, with **deferred, event-woken** console output. New code uses `printk`; the ~1559
existing `dbg_*`/`plogk`/`console_*` calls keep their signatures and flow through the new
ring via a compatibility layer (user decision), so `make test` stays green.

**Hard constraint (verified):** `tools/verify/boot_assert.py:12-13` matches
`^EXEC p=\d+ path=/sbin/openrc` with `re.MULTILINE` and greps raw substrings
(`PASS`, `init is pid 1`, `NEW pid=3`, forbidden panic markers). The QEMU debug port
must therefore stay **byte-transparent** — no `[ 0.000000]` prefix, no `<n>`/`<c>`
markers, and the legacy `\r`-before-`\n` must be preserved. This is why the debug
console stays synchronous (`CON_ANYTIME`) while the framebuffer/serial consoles are the
ones deferred through `[klogd]`. This is the one deliberate deviation from "defer every
console" and it is required for the boot harness; it is called out here for approval.

**User decisions:** (1) compat layer + native `printk` only in core files; (2) event-wake
immediate flush (Linux `irq_work`-style), no fixed periodic window as the primary
mechanism; (3) Linux default `console_loglevel=7` (show all), with `loglevel=` /
`ignore_loglevel` / `log_buf_len=` boot params, `syslog(2)` type 8 made real.

## Architecture

```
printk(KERN_INFO "..") / pr_info() ─┐
dbg_puts/dbg_puts_hex/plogk/      ─┼─> vprintk() ─> [KERN_CONT continuation merge]
console_puts (compat wrappers)    ─┘        │
                                            ├─> spin_lock_irqsave(&logbuf_lock)
                                            │   commit struct printk_log record
                                            │   into static .bss log_buf (256K)
                                            └─> wake_up_klogd(): atomic pending flag
                                                  + proc_try_wake_klogd() (trylock)
                                                       │
                          ┌───────────────────────────┴────────────────────┐
                          ▼ (CON_ANYTIME, synchronous, byte-transparent)     ▼
                 debugcon console: outb(0xE9) ─> build/dbg.log      [klogd] kthread
                 (serial mirror when console=ttyS0)                 console_lock held;
                                                                  drains con->seq..log_next_seq
                                                                  to tty0 (fbcon) / ttyS0
                                                                  with [ 0.000000] prefix
                                                                  + console_loglevel filter
panic() ─> printk_zap_locks() ─> console_flush_on_panic() (sync, ignore loglevel)
```

## Files

**New**
- `src/include/gnos/printk.h` — public API. Guard `GNUCOS_PRINTK_H` (basename unique →
  `check-hdrs` safe). Lives with the other first-party headers under `include/gnos/`,
  following upstream's header unification. SPDX + explanatory paragraph (CONTRIBUTING.md.en).
- `src/kernel/printk/printk.c` — core: ring, records, cont, levels, console registry,
  deferred state, per-CPU contexts, panic flush, syslog ops.

**Modified**
- `Makefile` — add `$(BUILD)/printk.o` to `KOBJS` (near `:158` `debugcon.o`/
  `printk_console.o`/`klog.o`). `KINCS` auto-discovers the directory; generic rule
  `:1299` applies. Keep the `printk_console.o` basename-collision rule `:1302-1305`.
- `src/kernel/smp.h` — **additive only**: `local_irq_save/restore` (`pushfq;pop` /
  `push;popfq`), `spin_lock_irqsave/spin_unlock_irqrestore` with **caller-local** flags
  (the existing `spin_lock_irq` stores flags inside the lock and is not nest-safe — do
  not change it or its users). Add `pause` in the spin loop only in new helpers.
- `src/init/main.c` — boot-order deltas (below); `printk_parse_param()` reuse.
- `src/kernel/printk/klog.c` / `klog.h` — keep all four public symbols, reimplement over
  the record ring; `klog_init()` becomes a no-op (ring is `.bss`).
- `src/kernel/printk/debugcon.c` / `console.c` — thin compat wrappers + console objects.
- `src/drivers/gpu/drm/lib/drm_vsnprintf.c` — `plogk` wraps `printk`.
- `src/kernel/proc.c` — new `proc_try_wake_klogd(proc_t*)` (trylock on the private
  `g_proc_lock` via `__atomic_exchange_n(&g_proc_lock.v,1,__ATOMIC_ACQUIRE)`, precedent
  `drm_modeset_lock.c:100`); enqueue runnable with the same primitive
  `sched_expire_timeouts()` already uses from the timer IRQ. Never `schedule()` from printk.
- `src/arch/x86/kernel/idt.c` — `printk_irq_enter/exit()` around the **hardware IRQ
  handler call** (`:635-647`, wrap `g_irq[irq](r)` at `:644`) and at the single IRQ exit
  `out:` (`:649`); `printk_nmi_enter/exit()` around the NMI handler (`:398-401`).
  Do NOT wrap the whole trap path (`:414-418`) — that would mislabel syscall context as IRQ.
- `src/kernel/time/timer.c` — `printk_tick()` after `sched_expire_timeouts()` (`:78`):
  watchdog retry of `proc_try_wake_klogd()` when pending.
- `src/kernel/panic.c` — `printk_zap_locks()` + `console_flush_on_panic()`; replace the
  three direct `fbcon_puts` (`:207-209`), keep `dbg_*` register dump (now compat),
  keep `g_panicked` guard (`:84-91`), `fbcon_panic()` (`:94`), `cli;hlt`.
- `src/kernel/syscall.c` — `sys_syslog(8)` (`:462-463`) actually sets `console_loglevel`.
- `src/drivers/char/kmsg.c` — real `/dev/kmsg` reads; write parses `<n>` into a level.
- `src/fs/proc/procfs.c` — optional `/proc/kmsg` (low priority; same cursor as syslog).

No mass source rewrite → the repo's "committed C tool under `tools/` for mechanical
transforms" convention (`tools/case2handler.c`) does not apply here.

## `printk.h` public API

```c
#define KERN_EMERG "<0>" ... KERN_DEBUG "<7>", KERN_CONT "<c>"
#define LOGLEVEL_* 0..7, CONSOLE_LOGLEVEL_DEFAULT 7, DEFAULT_MESSAGE_LOGLEVEL 4,
        MINIMUM_CONSOLE_LOGLEVEL 1
extern int console_loglevel, default_message_loglevel, minimum_console_loglevel,
           ignore_loglevel;
int  printk(const char *fmt, ...);  int vprintk(const char*, va_list);
void printk_deferred(const char *fmt, ...);
#define pr_fmt(fmt) fmt
pr_emerg/alert/crit/err/warn/notice/info/debug/cont(...)  /* -> printk(KERN_... pr_fmt(...)) */
int  printk_ratelimit(void);
struct console { char name[16];
    void (*write)(struct console*, const char *text, unsigned len);
    unsigned flags; uint64_t seq; struct console *next; };
#define CON_ENABLED 1  CON_BOOT 2  CON_PRINTBUFFER 4  CON_ANYTIME 8  CON_IGNORE_LOGLEVEL 16
void register_console(struct console*); void unregister_console(struct console*);
void printk_init(const char *cmdline); void printk_set_percpu_ready(void);
void printk_deferred_enable(void); int  printk_parse_param(const char *tok);
void printk_irq_enter/exit(void); void printk_nmi_enter/exit(void);
void console_flush_on_panic(void); void printk_zap_locks(void); void printk_tick(void);
int  printk_record(uint64_t seq, char *out, unsigned cap);  /* kmsg/syslog */
uint64_t printk_next_seq(void), printk_first_seq(void);
```

## Internal structures (all `static` `.bss` in `printk.c`, valid from first instruction)

```c
#define LOG_BUF_MAX (256*1024)
struct printk_log { uint64_t ts_nsec; uint16_t len, text_len;
                    uint8_t facility, level, flags /* LOG_CONT */, pad; uint64_t seq; };
static char __log_buf[LOG_BUF_MAX] __attribute__((aligned(8)));
static uint32_t g_log_buf_len, g_log_mask;      /* log_buf_len= caps usable size */
static uint64_t log_first_seq, log_next_seq;   /* Linux log_*_seq */
static uint32_t log_first_idx, log_next_idx;   /* byte offsets, wrap via & mask */
static uint64_t syslog_seq, g_dropped;         /* "** %llu printk messages dropped **" */
static spinlock_t logbuf_lock, console_lock;
struct printk_ctx { uint32_t context, recursion, safe_len, safe_pending;
                    char safe_buf[1024], fmt_buf[1024]; };
static struct printk_ctx g_pctx[MAX_CPUS];      /* indexed by printk_cpu(), NOT cpu_t */
static int g_percpu_ready;                      /* -> CPU 0 before gdt_init */
static struct { char buf[1024]; unsigned len; int level, facility, owner_cpu, open; } g_cont;
static struct console *g_consoles;
static uint32_t g_console_pending;              /* __atomic_store_n RELEASE, lock-free */
static int g_deferred, g_sched_started;
static proc_t *g_klogd;
```

Records = header + `text_len` bytes, 8-byte aligned. On wrap, evict whole records
(`log_first_seq++`, `g_dropped++`). `ts_nsec` from `rdtsc` (precedent
`syscall.c:1314`) / tick-scaled monotonic clock; `[ %5lu.%06lu] ` prefix added **only**
by the tty0/ttyS0 console drain, never by debugcon.

## Mechanisms

1. **Levels/filtering.** `vprintk` parses a leading `<n>`/`KERN_*` (default
   `default_message_loglevel`), `KERN_CONT` appends to `g_cont`. ALL records enter the
   ring; consoles skip `level > console_loglevel` unless `CON_IGNORE_LOGLEVEL`.
   `loglevel=N`, `ignore_loglevel`, `log_buf_len=`, `quiet` parsed by
   `printk_parse_param()` (shared with `parse_boot_cmdline` `main.c:209-232`).

2. **Spinlocks / ordering.** Strict `console_lock → logbuf_lock`. `vprintk` takes only
   `logbuf_lock` (irqsave) to reserve+commit and never holds it across
   `console->write()`. `console_unlock()` takes `console_lock`, briefly `logbuf_lock` to
   copy one record out, releases, then writes. No inversion. Reuse `spinlock_t`
   (`smp.h:68-120`); `logbuf_lock` guards ring indices, `g_cont`, and record commit.

3. **Multi-context.** `printk_cpu()` = `g_percpu_ready ? cpu_self()->id : 0` (GS is set
   by `gdt_init` at `main.c:351`; do **not** add fields to `cpu_t` — offsets are mirrored
   in `isr.asm`). Context enum NORMAL/IRQ/NMI from the idt hooks. If a `printk` arrives
   in NMI / recursion / while `logbuf_lock` is contended, divert the formatted text into
   the CPU's `safe_buf[1024]` lock-free (Linux `printk_safe`), set `safe_pending`, and
   flush it later from `printk_irq_exit()` / `printk_nmi_exit()` / `printk_tick()`.
   `g_cont.owner_cpu` prevents cross-CPU garbling (different CPU → flush the open cont).

4. **Consoles / registration.** `struct console` with per-console `seq` cursor (Linux
   `console_seq`), `CON_PRINTBUFFER` replay (`con->seq = log_first_seq` on register).
   Three consoles: `debugcon` (port 0xE9, `CON_BOOT|CON_ENABLED|CON_ANYTIME|
   CON_PRINTBUFFER|CON_IGNORE_LOGLEVEL`, `write` = per-char `outb(0xE9)` reproducing the
   `\r` transform and the `console=ttyS0` serial mirror), `tty0` (fbcon, adapter over
   `fbcon_putc`), `ttyS0` (serial8250, adapter over `serial8250_putc`).
   `console_choose()` sets `g_console` and toggles `CON_ENABLED` on tty0/ttyS0; debugcon
   stays always-on. `write(con,text,len)` gets non-NUL-terminated text → adapters are
   per-char, so signatures stay exact for `-Werror=incompatible-pointer-types`.

5. **Deferred flush (event-wake).** `vprintk` commits → `wake_up_klogd()`:
   `__atomic_store_n(&g_console_pending,1,RELEASE)` (safe from any context, any lock
   held) + `proc_try_wake_klogd(g_klogd)` (trylock; **never** `kthread_wakeup()` because
   `dbg_puts` runs inside `spin_lock(&g_proc_lock)` e.g. `proc.c:105-111` → self-deadlock).
   `[klogd]` kthread (cloned from `kernel_heartbeat` `main.c:260-271`) loops:
   `console_unlock()` → `sched_block_timeout(WAIT_SLEEP, 5)` (50 ms **safety net only**,
   not the primary mechanism). `printk_tick()` retries the trylock wake each tick.
   Early boot (`g_deferred==0`, before kthreadd/scheduler): synchronous
   `console_flush_anytime()` emits to `CON_ANYTIME` consoles — dbg.log never loses a line.
   `printk_deferred_enable()` flips the mode before `sched_start()`.

6. **Panic.** `panic_from_frame` sets `g_panicked` (`panic.c:91`) → `printk_zap_locks()`
   force-zeroes both locks and clears recursion (Linux `zap_locks`/`bust_spinlocks`) →
   dump → `console_flush_on_panic()` drains every enabled console synchronously, IF off,
   ignoring `console_loglevel`. Allocation-free, deadlock-free, framebuffer still red.

7. **Compat wrappers (all existing signatures/externs stay valid).**

   | Wrapper | New body |
   |---|---|
   | `dbg_putc/puts/dec/hex/hexn`, `console_putc/puts`, `klog_dbg_line`, `klog_append` | `printk_compat_emit(s,len)` → `KERN_CONT` append into `g_cont`; finalize record on `\n`; new record otherwise (`KERN_INFO`, facility=1) |
   | `plogk(fmt,...)` | `vsnprintf(buf,512,...)`, then `printk(KERN_INFO "%s", buf)` (fresh record) |
   | `klog_init()` | no-op |

   Effect: the classic `dbg_puts("...")+dbg_puts_hex(v)+dbg_puts("\r\n")` becomes **one**
   clean `KERN_INFO` record. Fragmented lines no longer produce fragmented records.
   `SYS_dbgputs`/`src/usr/dbgcat.c` keep working unchanged.

8. **Userspace ABI (preserved + completed).** `klog_syscall()` ops 0/2/3/6/9/10
   reimplemented over records, emitting **flat text** (no markers/timestamps) so `dmesg`
   and `src/tests/syn3.c` are unchanged; `syslog_seq` cursor + dropped accounting.
   `sys_syslog(8)` sets `console_loglevel` (clamped) — affects tty0/ttyS0 only, debugcon
   ignores it (`CON_IGNORE_LOGLEVEL`) so tests stay green. `/dev/kmsg` `kmsg_read`
   returns real Linux-format records `"%u,%llu,%llu,%u;%s\n"` (level,seq,ts_nsec,flags,text)
   with a cursor (per-open `private_data` if the chrdev/VFS layer supports it, else a
   global `kmsg_seq` fallback — verify before promising), `-E_AGAIN` when none;
   `kmsg_write` parses `<n>` into a real level. Optional `/proc/kmsg` like syslog op 2.
   SYS numbers unchanged (`SYS_klog=1002`, `SYS_syslog=103`, `SYS_dbgputs=1001`);
   `syscall_list.h`/`dispatch.c` untouched.

## Boot-order deltas (`src/init/main.c`)

- `kernel_entry()` `:273`: `printk_init(limine_cmdline)` **before** the first `dbg_puts`
  at `:275` — zeroes `.bss` ring state, parses `log_buf_len=` early, registers the
  debugcon boot console, mode = synchronous.
- after `gdt_init()` `:351`: `printk_set_percpu_ready()`.
- after `serial8250_early_init()` `:356`: `register_console(&ttyS0_con)`.
- `parse_boot_cmdline()` `:209-232`: add `else if (printk_parse_param(tok)) {}` for the
  four params (idempotent late re-apply; `log_buf_len` never shrinks below committed bytes).
- after `fbcon_init()` `:368`: `register_console(&tty0_con)` (replays the boot log to the
  screen via `CON_PRINTBUFFER`); `console_puts(...)` at `:369` is now a compat wrapper.
- after `proc_spawn_kthreadd()` `:719`: `kthread_create("klogd", klogd_main, NULL)`.
- `printk_deferred_enable()` + mark scheduler-started before `sched_start()` `:737`.

## Verification

1. `make -j$(nproc)` (all 323+ objects, `-Wall -Wextra -Werror=incompatible-pointer-types`).
2. `make check-format` (clang-format 18.1.7, 4-space, 100 cols), `check-hdrs`
   (`printk.h` unique), `check-syscalls`.
3. `make headless` → `python3 tools/verify/boot_assert.py build/dbg.log`: `PASS`, no
   `FAIL`, `init is pid 1`, `inittab`, `NEW pid=3`, `openrc>=3`, `agetty>=1`, `^EXEC`
   lines intact, no `Kernel panic`/`DOUBLE FAULT`/`RING0 FAULT`.
4. `make test` / `make check` full green.
5. From Alpine userspace: `dmesg` reads the ring; `cat /dev/kmsg` returns
   `<l>,<seq>,<ts>,<flags>;text` records; `echo '<4>hi' > /dev/kmsg` shows level 4;
   `syslog(8)`/`dmesg -n` changes tty0 filtering only.
6. Deliberate `panic("test")`: crash dump reaches **both** `build/dbg.log` and the red
   framebuffer; no lock deadlock (force-zap).
7. QEMU `-smp 4` boot to exercise lock ordering / per-CPU contexts; boot with
   `loglevel=4 ignore_loglevel log_buf_len=64K quiet` to exercise params.
8. Grep `build/dbg.log` for `** N printk messages dropped **` after a chatty boot, to
   confirm wrap/drop accounting.
9. **A real console actually renders timestamps.** With a QEMU `-serial` capture (or
   the framebuffer text console), kernel lines must show `[    0.000000] ` with
   non-zero microsecond digits, e.g. `[    1.234567] TIMER: PIT at 100 Hz`. This is
   the check that used to be missing: `format_ts()` had zero live consumers because
   the only registered console was `CON_ANYTIME` and therefore skipped by the drain.
   `dmesg` (klog op 2) must likewise show the `[ts] ` prefix; `/dev/kmsg` keeps its
   machine-readable `level,seq,ts_nsec,flags;text` ABI.
10. The `^EXEC p=\d+` anchors in `build/dbg.log` stay intact: adding a prefix to the
    byte-transparent 0xE9 debug port is forbidden (`boot_assert.py:12-13`).

## Risks / deliberate deviations

- **Debugcon stays synchronous + byte-transparent** (deviation from "defer every
  console"): required by `boot_assert.py`'s `^EXEC` anchor and substring greps. The real
  `ttyS0`/`tty0` consoles are registered without `CON_ANYTIME`, so `printk_tail()`'s
  drain formats their records with `format_ts()`; they are drained synchronously while
  `g_deferred == 0` and via `[klogd]` once `printk_deferred_enable()` is called.
- `vsnprintf` (`drm_vsnprintf.c:63`) ignores width/precision; `plogk` truncates at 512 B.
  Per-CPU `fmt_buf[1024]` covers normal lines; long SYSTRACE dumps may truncate (markers
  survive). No `%pS`/`%pK` Linux extensions — documented as out of scope.
- `spin_unlock` is a plain non-atomic store, `spin_lock` has no `pause`; OK on x86 TSO,
  new helpers use `__ATOMIC_*` + `pause`.
- `g_bkl` is taken on ring-3 traps; fbcon/serial/debugcon `write` paths never acquire it
  while `logbuf_lock`/`console_lock` are held (verify during implementation).
- `sched_block_timeout()`/`schedule()` are **only** called from `[klogd]` process context;
  `printk_tick()`/`printk_irq_exit()`/`wake_up_klogd()` never call `schedule()`.
- `/dev/kmsg` per-open cursor depends on chrdev/VFS `private_data` support — verify
  `cdev_add_vfs`/`vfs_ops_t` before promising; global cursor is the safe fallback.
- `log_buf_len=` shrinking at `:367` after early records exist: clamp to
  `max(requested, roundup_pow2(log_next_idx))`; static `.bss` (not reallocated) is a
  deliberate, documented deviation from Linux's `__initdata log_buf`.
- `fault_halt()` (`idt.c:175`) and `kernel_entry()` print before heap/console; the
  static `.bss` ring + per-CPU fallback to CPU 0 + synchronous debugcon keep them safe
  and framebuffer-free (no triple fault).
