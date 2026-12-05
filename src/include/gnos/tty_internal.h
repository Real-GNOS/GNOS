/* SPDX-License-Identifier: GPL-2.0 */
/*
 * tty_internal.h — state shared by the tty implementation files. (GPLv2)
 *
 * tty.c used to hold the whole virtual-console stack.  It is now split the
 * way Uinxed splits its tty tree:
 *
 *   tty_core.c   the per-terminal state, line discipline, read side, termios
 *   tty_io.c     the VFS character-device glue: read/write/ioctl entry points
 *   console.c    output to the framebuffer console, echo and winsize
 *   tty_kbd.c    PS/2 scancode decode and IRQ 1
 *   vt.c         VT switching, the VT_* ioctls and device registration
 *
 * Nothing here is part of the public tty interface; include/drivers/tty/tty.h
 * is.  The vt_t definition stays in one place so no file has to guess the
 * layout of the terminal table.
 */
#ifndef GNUCOS_TTY_INTERNAL_H
#define GNUCOS_TTY_INTERNAL_H

#include <stdint.h>

#include <gnos/tty.h>

#define LINE_MAX  256
#define RING_SIZE 1024

/*
 * End-of-file is kept *out of band*.  Storing it as the byte 0x04 would make
 * a raw-mode read of a literal Ctrl-D indistinguishable from end of input, so
 * the ring holds 16-bit cells and the marker uses a value no byte can have.
 */
#define RING_EOF 0x100u

/* The PIT runs at SCHED_HZ (100) Hz and c_cc[VTIME] counts tenths of a
 * second, so one VTIME unit is ten ticks. */
#define TICKS_PER_DECISEC 10

/* One virtual terminal.  Everything that used to be a file-scope singleton
 * now lives in here, one copy per terminal. */
typedef struct vt {
    int con; /* the fbcon console it draws on */

    char     line[LINE_MAX]; /* the line being edited (canonical) */
    uint32_t line_len;

    uint16_t          ring[RING_SIZE]; /* finished input waiting to be read */
    volatile uint32_t head, tail;

    termios_t tio;     /* this terminal's line discipline */
    int       fg_pgid; /* foreground group, 0 = nobody */
    int       sid;     /* session that claimed it, 0 = free */

    /* VT_PROCESS handshake (Linux-compatible).  vt_owner is the pid that set
     * the mode; a switch away is held until that process acknowledges with
     * VT_RELDISP(1).  vt_newvt is the target of the pending switch. */
    uint8_t vt_mode;      /* VT_AUTO or VT_PROCESS */
    uint8_t vt_waitv;
    int16_t vt_relsig, vt_acqsig, vt_frsig;
    int     vt_owner;     /* 0 = nobody */
    int     vt_newvt;     /* -1 = no pending switch */
    uint8_t vt_acq_pending;

    /* Console (KD) state.  kd_mode: KD_TEXT or KD_GRAPHICS; kbd_mode is
     * K_RAW/K_XLATE/K_MEDIUMRAW/K_UNICODE/K_OFF for this terminal. */
    uint8_t kd_mode;
    uint8_t kbd_mode;
} vt_t;

extern vt_t g_vt[NR_VT];
extern int  g_active;     /* the terminal on screen */
extern int  g_console_vt; /* VT chosen by console=ttyN, 0-based */

/*
 * /dev/tty0 and /dev/console don't name a fixed terminal: tty0 is always the
 * active VT, console is the one console=ttyN picked (tty1 by default).  They
 * carry these markers in node->priv so vt_of_node() resolves them on every
 * call, after a VT switch has moved g_active.
 */
#define VT_PRIV_ACTIVE  ((void *)1)
#define VT_PRIV_CONSOLE ((void *)2)

/* vfs_node_t is deliberately opaque to the tty implementation. */
struct vfs_node;

/* Resolve "the terminal this call is about": node->priv for /dev/ttyN,
 * proc_t::ctty for /dev/tty, the active terminal for the kernel itself. */
vt_t *vt_current(void);
vt_t *vt_of_node(const struct vfs_node *n);
int   vt_index(const vt_t *v);

/* ---- tty_core.c --------------------------------------------------------- */
int32_t vt_read(vt_t *v, char *buf, uint32_t len);
/* Push a raw byte straight into the input ring, bypassing line discipline
 * (used for K_RAW keyboard scancodes). */
void    vt_input_raw(vt_t *v, uint8_t c);
void    vt_get_termios(vt_t *v, termios_t *t);
void    vt_set_termios(vt_t *v, const termios_t *t, int flush);
int     vt_check_ttou(vt_t *v);
void    tty_termios_defaults(termios_t *t);

/* ---- console.c ---------------------------------------------------------- */
void    vt_out_char(vt_t *v, char c);
int32_t vt_write(vt_t *v, const char *buf, uint32_t len);
void    vt_echo_char(vt_t *v, uint8_t c);
void    vt_echo_erase(vt_t *v);

/* ---- vt.c --------------------------------------------------------------- */
int32_t vt_ioctl(vt_t *v, uint64_t cmd, uint64_t arg);

/* ---- tty_kbd.c ---------------------------------------------------------- */
void tty_keyboard_init(void);
void tty_kbd_reset_modifiers(void);

#endif
