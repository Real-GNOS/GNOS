/* SPDX-License-Identifier: GPL-2.0 */
/*
 * debugcon.c — QEMU debug console output (port 0xE9). (GPLv2)
 *
 * When the kernel command line selects console=ttyS0, every character this
 * file emits to the QEMU debug port is also mirrored to the real 16550 UART
 * at COM1, so panics and other diagnostics land on the serial console too.
 */
#include <stdint.h>
#include <gnos/debugcon.h>
#include <gnos/klog.h>
#include <gnos/console.h>
#include <gnos/serial8250.h>

static void outb(uint16_t port, uint8_t v)
{
    asm volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

/* One character to the QEMU debug port, mirrored to the serial console when it
 * is the selected kernel console. */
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
    klog_dbg_line(s);
    for (; *s; s++)
        dbg_putc(*s);
}

void dbg_puts_dec(uint32_t v)
{
    char buf[12];
    int  i = 0;
    if (v == 0)
        buf[i++] = '0';
    while (v) {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i--)
        debug_port_putc((char)buf[i]);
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
    dbg_puts(buf);
}
