/* SPDX-License-Identifier: GPL-2.0 */
/*
 * panic.c — kernel panic implementation. (GPLv2)
 *
 * Prints the message, the full register file, the faulting process and an
 * rbp-chain stack backtrace, paints the framebuffer red and halts.  The
 * backtrace is only as honest as the frame pointers, so the kernel is
 * built -fno-omit-frame-pointer (Makefile BASEFLAGS): at -O2 gcc would
 * otherwise drop rbp chains and the walk below would find nothing.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/panic.h>
#include <gnos/proc.h>
#include <gnos/smp.h>
#include <gnos/debugcon.h>
#include <gnos/fbcon.h>

/* Names for the CPU exception vectors we route through panic(). */
static const char *exc_name(uint64_t v)
{
    switch (v) {
    case 0:
        return "#DE divide error";
    case 2:
        return "#NMI";
    case 3:
        return "#BP breakpoint";
    case 4:
        return "#OF overflow";
    case 5:
        return "#BR bound range";
    case 6:
        return "#UD invalid opcode";
    case 7:
        return "#NM device not available";
    case 8:
        return "#DF double fault";
    case 10:
        return "#TS invalid TSS";
    case 11:
        return "#NP segment not present";
    case 12:
        return "#SS stack fault";
    case 13:
        return "#GP general protection";
    case 14:
        return "#PF page fault";
    case 16:
        return "#MF x87 error";
    case 17:
        return "#AC alignment check";
    case 18:
        return "#MC machine check";
    case 19:
        return "#XF simd error";
    default:
        return "unknown exception";
    }
}

static void put_hex(uint64_t v)
{
    char        buf[19];
    const char *hex = "0123456789ABCDEF";
    buf[0]          = '0';
    buf[1]          = 'x';
    for (int i = 0; i < 16; i++)
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xF];
    buf[18] = 0;
    dbg_puts(buf);
}

/* Set by the first CPU that panics; every other core checks it on its way
 * through the scheduler and parks itself, Linux-style, instead of running
 * on alongside a dead kernel. */
volatile int g_panicked;

void panic_from_frame(const char *msg, const regs_t *r)
{
    /* A second core faulting *while* the panic is being printed must not
     * garble the first core's dump: park it quietly instead. */
    if (g_panicked) {
        for (;;)
            asm volatile("cli; hlt");
    }

    /* Freeze the other cores before anything else is printed: a second
     * CPU walking into the scheduler mid-panic would only garble the dump. */
    g_panicked = 1;

    /* Red screen so the crash is obvious on the framebuffer. */
    fbcon_panic();

    /* Linux-style header: the message, then who was running. */
    dbg_puts("\r\nKernel panic - not syncing: ");
    dbg_puts(msg);
    dbg_puts("\r\n");

    /* Which task was running when the kernel died.  proc_current() can be
     * nothing during early boot; say so rather than guess. */
    proc_t *p = proc_current();
    dbg_puts("CPU: ");
    dbg_puts_dec((uint32_t)cpu_self()->id);
    dbg_puts(" PID: ");
    if (p) {
        dbg_puts_dec((uint32_t)p->pid);
        dbg_puts(" Comm: ");
        dbg_puts(p->name);
        dbg_puts("\r\n");
    } else {
        dbg_puts_dec((uint32_t)-1);
        dbg_puts(" Comm: swapper\r\n");
    }

    if (r) {
        dbg_puts("vector: ");
        if (r->vector < 32)
            dbg_puts(exc_name(r->vector));
        else
            dbg_puts("syscall/irq");
        dbg_puts(" (");
        dbg_puts_dec((uint32_t)r->vector);
        dbg_puts(")\r\n");

        if (r->vector == 14) {
            uint64_t cr2;
            asm volatile("mov %%cr2, %0" : "=r"(cr2));
            dbg_puts("cr2=");
            put_hex(cr2);
            dbg_puts("\r\n");
        }
        dbg_puts("rip=");
        put_hex(r->rip);
        dbg_puts(" err=");
        put_hex(r->errcode);
        dbg_puts("\r\n");
        dbg_puts("rsp=");
        put_hex(r->rsp);
        dbg_puts(" rfl=");
        put_hex(r->rflags);
        dbg_puts("\r\n");
        dbg_puts("cs =");
        put_hex(r->cs);
        dbg_puts(" ss =");
        put_hex(r->ss);
        dbg_puts("\r\n");
        dbg_puts("rax=");
        put_hex(r->rax);
        dbg_puts(" rbx=");
        put_hex(r->rbx);
        dbg_puts("\r\n");
        dbg_puts("rcx=");
        put_hex(r->rcx);
        dbg_puts(" rdx=");
        put_hex(r->rdx);
        dbg_puts("\r\n");
        dbg_puts("rsi=");
        put_hex(r->rsi);
        dbg_puts(" rdi=");
        put_hex(r->rdi);
        dbg_puts("\r\n");
        dbg_puts("rbp=");
        put_hex(r->rbp);
        dbg_puts(" r8 =");
        put_hex(r->r8);
        dbg_puts("\r\n");
        dbg_puts("r9 =");
        put_hex(r->r9);
        dbg_puts(" r10=");
        put_hex(r->r10);
        dbg_puts("\r\n");
        dbg_puts("r11=");
        put_hex(r->r11);
        dbg_puts(" r12=");
        put_hex(r->r12);
        dbg_puts("\r\n");
        dbg_puts("r13=");
        put_hex(r->r13);
        dbg_puts(" r14=");
        put_hex(r->r14);
        dbg_puts("\r\n");
        dbg_puts("r15=");
        put_hex(r->r15);
        dbg_puts("\r\n");
    }

    /* rbp-chain backtrace.  Frames live on the kernel stack and grow down,
     * so each caller frame sits strictly above its callee; anything that
     * breaks that (or a zero return address) ends the walk. */
    dbg_puts("backtrace:\r\n");
    const uint64_t *fp = r ? (const uint64_t *)r->rbp : NULL;
    for (int depth = 0; depth < 16 && fp; depth++) {
        const uint64_t *next = (const uint64_t *)fp[0];
        uint64_t        rip  = fp[1];
        if ((uintptr_t)next <= (uintptr_t)fp || ((uintptr_t)next & 7) || !rip)
            break;
        dbg_puts("  #");
        dbg_puts_dec((uint32_t)depth);
        dbg_puts(" rip=");
        put_hex(rip);
        dbg_puts("\r\n");
        fp = next;
    }

    fbcon_puts("\nKernel panic - not syncing\n");
    fbcon_puts(msg);
    fbcon_puts("\nsystem halted -- see debug console (port 0xE9)\n");

    /* Linux-style close: the marker other tooling looks for, then the
     * parking loop.  The other cores are already parked by g_panicked. */
    dbg_puts("---[ end Kernel panic - not syncing: ");
    dbg_puts(msg);
    dbg_puts(" ]---\r\n");

    for (;;)
        asm volatile("cli; hlt");
}

void panic(const char *msg)
{
    panic_from_frame(msg, NULL);
}
