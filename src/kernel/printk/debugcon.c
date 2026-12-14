/* SPDX-License-Identifier: GPL-2.0 */
/*
 * debugcon.c — QEMU debug console (port 0xE9) and the legacy dbg_* API.
 * (GPLv2)
 *
 * dbg_puts()/dbg_puts_dec()/dbg_puts_hex() are compatibility wrappers over
 * printk_compat_emit(): they now feed the record ring (dmesg, /dev/kmsg) as
 * well as the debug port, so a headless boot is fully reconstructable from
 * inside the guest.  The debug port still receives byte-transparent text at
 * emit time (see printk.c), which is what `make test` greps.
 *
 * dbg_putc() is deliberately kept as a RAW port write: vt_out_char() uses it
 * to tee terminal output to the debug port, and terminal characters are not
 * kernel log records (routing them through printk would echo them back onto
 * the framebuffer console).
 */
#include <stdint.h>
#include <gnos/debugcon.h>
#include <gnos/printk.h>
#include <gnos/console.h>
#include <gnos/kstring.h>
#include <gnos/serial8250.h>

static void outb(uint16_t port, uint8_t v)
{
    asm volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

/* One character to the QEMU debug port, mirrored to the serial console when
 * it is the selected kernel console.  Used by the raw dbg_putc() tee only. */
static void debug_port_putc(char c)
{
    outb(0xE9, (uint8_t)c);
    if (g_console == CONSOLE_TTYS0)
        serial8250_putc(c);
}

void dbg_putc(char c)
{
    if (c == '\n')
        debug_port_putc('\r');
    debug_port_putc(c);
}

void dbg_puts(const char *s)
{
    if (s)
        printk_compat_emit(s, (uint32_t)strlen(s));
}

void dbg_puts_dec(uint32_t v)
{
    char        buf[12];
    const char *p;
    int         i = 0;
    if (v == 0)
        buf[i++] = '0';
    while (v) {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    /* Digits were built backwards; reverse into the same buffer. */
    for (int j = 0; j < i / 2; j++) {
        char t         = buf[j];
        buf[j]         = buf[i - 1 - j];
        buf[i - 1 - j] = t;
    }
    buf[i] = 0;
    p      = buf;
    printk_compat_emit(p, (uint32_t)i);
}

void dbg_puts_hex(uint64_t v)
{
    dbg_puts("0x");
    dbg_puts_hexn(v, 16);
}

/* Same, but only as wide as the value deserves and with no "0x": a MAC byte
 * printed as 0x000000000000005A tells you nothing you did not know. */
void dbg_puts_hexn(uint64_t v, int digits)
{
    char        buf[17];
    const char *hx = "0123456789ABCDEF";
    if (digits < 1)
        digits = 1;
    if (digits > 16)
        digits = 16;
    for (int i = 0; i < digits; i++)
        buf[i] = hx[(v >> ((digits - 1 - i) * 4)) & 0xF];
    buf[digits] = 0;
    printk_compat_emit(buf, (uint32_t)digits);
}
