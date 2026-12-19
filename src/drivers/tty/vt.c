/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vt.c — virtual-terminal switching, the VT_* ioctls and tty_init. (GPLv2)
 *
 * There is one framebuffer and one keyboard, so "which terminal is live"
 * is a single global: g_active.  Switching it is almost free because every
 * terminal's fbcon console keeps its own cell buffer -- the incoming one is
 * repainted from cells, nothing is replayed.  The discipline state does not
 * move: a half-typed line on tty1 is still sitting there when you come back,
 * exactly like a real Linux console.
 *
 * The VT_* ioctls are here rather than in tty_io.c because they are about
 * the terminal *set*, not about one terminal's contract: activate, wait for
 * activation, report the bitmap of allocated terminals.  Terminal numbers are
 * 1-based on the user-space side (they are the N in /dev/ttyN) and 0-based
 * inside the tty code; every conversion happens in this file.
 */
#include <stdint.h>

#include <gnos/tty.h>
#include <gnos/tty_internal.h>
#include <gnos/fbcon.h>
#include <gnos/vfs.h>
#include <gnos/chrdev.h>
#include <gnos/proc.h>
#include <gnos/vmm.h>
#include <gnos/subsys.h>
#include <gnos/debugcon.h>
#include <gnos/kstring.h>
#include <gnos/vcs.h>

/* Find the process that owns a VT_PROCESS terminal.  A dead owner (the X
 * server logging out or crashing) must not wedge future switches forever, so
 * callers treat "no live owner" as "fall back to VT_AUTO". */
static proc_t *vt_owner_proc(vt_t *v)
{
    proc_t *p;

    if (v->vt_mode != VT_PROCESS || v->vt_owner <= 0)
        return NULL;
    p = proc_by_pid(v->vt_owner);
    if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE)
        return NULL;
    return p;
}

/* The actual switch -- no negotiation.  Called either directly for VT_AUTO
 * terminals or from the VT_RELDISP(1) acknowledgement. */
static void vt_do_switch(int n)
{
    vt_t   *incoming;
    proc_t *owner;

    if (n < 0 || n >= NR_VT || n == g_active)
        return;

    /* The Ctrl-Alt that triggered the switch is, by definition, still held:
     * its release scancodes belong to the *new* terminal's key stream and may
     * never arrive (the user let go while another VT was up, or the release
     * was dropped).  Clearing the modifier state here means a switch can never
     * leave Ctrl/Alt latched on -- which would otherwise turn the next F-key
     * into another silent switch, or the next letter into a control char. */
    tty_kbd_reset_modifiers();

    g_active = n;
    fbcon_activate(g_vt[n].con);
    sched_wake_poll_channels();

    /* Announce the acquisition to the incoming terminal's owner.  Xorg uses
     * SIGUSR2 here and later clears the pending flag with VT_RELDISP(2). */
    incoming = &g_vt[n];
    if (incoming->vt_mode == VT_PROCESS) {
        owner = vt_owner_proc(incoming);
        if (owner && incoming->vt_acqsig > 0) {
            incoming->vt_acq_pending = 1;
            /* waitv delays the acquisition signal until the owner has
             * finished its own switch-back work and called VT_RELDISP(2). */
            if (!incoming->vt_waitv)
                proc_signal(owner, incoming->vt_acqsig);
        }
    }
}

int tty_vt_active(void)
{
    return g_active;
}

/* console=ttyN: let the kernel command line pick /dev/console's VT.  Linux
 * itself makes tty0 (the active VT) the default; GNOS keeps tty1 so the boot
 * messages the kernel already wrote there stay the console's own screen. */
void tty_console_select(const char *opt)
{
    if (!opt || strncmp(opt, "tty", 3) != 0 || opt[3] < '1' || opt[3] > '0' + NR_VT || opt[4] != 0)
        return; /* tty0, ttyS0, serial, ... : keep the default */
    g_console_vt = opt[3] - '1';
}

/* ---- switching terminals ----------------------------------------------- */
/*
 * Moving the focus is almost free: the incoming terminal's console already
 * holds every character ever written to it, so fbcon repaints from cells and
 * nothing has to be replayed.  What does *not* move is any of the discipline
 * state -- a half-typed line on tty1 is still sitting there when you come
 * back, which is exactly the behaviour a real Linux console has.
 *
 * The sleeping-reader wakeup is the subtle part.  A process blocked in
 * tty_read() on the terminal being switched *away from* is still correctly
 * blocked, but VT_WAITACTIVE sleepers are waiting on precisely this event, so
 * everyone parked on WAIT_TTY gets a look.  They re-check their own condition
 * and go back to sleep if it has not been met.
 *
 * A terminal in VT_PROCESS mode does not switch here: the owner gets relsig
 * and the switch is completed by its VT_RELDISP(1) acknowledgement (see
 * vt_do_switch()).  This is the handshake Xorg requires.
 */
void tty_vt_switch(int n)
{
    vt_t   *current;
    proc_t *owner;

    if (n < 0 || n >= NR_VT || n == g_active)
        return;

    current = &g_vt[g_active];
    if (current->vt_mode == VT_PROCESS) {
        /* Already waiting for this terminal's owner to let go: ignore new
         * requests instead of starting a second handshake. */
        if (current->vt_newvt >= 0)
            return;
        owner = vt_owner_proc(current);
        if (owner && current->vt_relsig > 0) {
            current->vt_newvt = n;
            proc_signal(owner, current->vt_relsig);
            return;
        }
        /* The owner is gone: nobody will ever acknowledge, so drop the mode
         * and switch immediately. */
        current->vt_mode  = VT_AUTO;
        current->vt_owner = 0;
    }

    vt_do_switch(n);
}

void tty_vt_release_session(int sid)
{
    if (!sid)
        return;
    for (int i = 0; i < NR_VT; i++)
        if (g_vt[i].sid == sid) {
            g_vt[i].sid     = 0;
            g_vt[i].fg_pgid = 0;
        }
}

/* ---- the VT_* ioctls --------------------------------------------------- */
int32_t vt_ioctl(vt_t *v, uint64_t cmd, uint64_t arg)
{
    switch (cmd) {
    case VT_GETSTATE: {
        if (!user_ptr_ok(arg, sizeof(vt_stat_t)))
            return -E_FAULT;
        vt_stat_t *st = (vt_stat_t *)(uintptr_t)arg;
        st->v_active  = (uint16_t)(g_active + 1);
        st->v_signal  = 0;
        /* Bit N means terminal N exists.  All of them always do here -- they
         * are statically allocated -- and bit 0 is set the way Linux sets it,
         * for a terminal 0 that has never existed. */
        st->v_state = (uint16_t)((1u << (NR_VT + 1)) - 1);
        return 0;
    }

    case VT_OPENQRY: {
        if (!user_ptr_ok(arg, sizeof(int)))
            return -E_FAULT;
        int free_vt = -1;
        for (int i = 0; i < NR_VT; i++)
            if (!g_vt[i].sid) {
                free_vt = i + 1;
                break;
            }
        *(int *)(uintptr_t)arg = free_vt;
        return 0;
    }

    case VT_RELDISP: {
        /* VT_PROCESS acknowledgement from the owner of this terminal:
         * 0 = refuse a pending release, 1 = allow it (perform the switch),
         * 2 = acknowledge a pending acquisition. */
        if (v->vt_mode != VT_PROCESS)
            return -E_INVAL;
        if (arg == 0) {
            v->vt_newvt = -1;
            return 0;
        }
        if (arg == 1) {
            int target = v->vt_newvt;
            if (v != &g_vt[g_active] || target < 0)
                return -E_INVAL;
            v->vt_newvt = -1;
            vt_do_switch(target);
            return 0;
        }
        if (arg == 2) {
            if (v->vt_acq_pending && v->vt_waitv && v->vt_acqsig > 0) {
                proc_t *owner = vt_owner_proc(v);
                if (owner)
                    proc_signal(owner, v->vt_acqsig);
            }
            v->vt_acq_pending = 0;
            return 0;
        }
        return -E_INVAL;
    }

    case VT_ACTIVATE:
        if (arg < 1 || arg > NR_VT)
            return -E_INVAL;
        tty_vt_switch((int)arg - 1);
        return 0;

    case VT_WAITACTIVE:
        if (arg < 1 || arg > NR_VT)
            return -E_INVAL;
        /* Already there is the common case and must not block. */
        while (g_active != (int)arg - 1) {
            proc_t *p = proc_current();
            if (!p)
                return -E_INVAL;
            if (proc_pending_signals(p))
                return -E_INTR;
            sched_block(WAIT_TTY);
        }
        return 0;

    case VT_GETMODE: {
        vt_mode_t m;
        if (!user_ptr_ok(arg, sizeof(m)))
            return -E_FAULT;
        m.mode   = v->vt_mode;
        m.waitv  = v->vt_waitv;
        m.relsig = v->vt_relsig;
        m.acqsig = v->vt_acqsig;
        m.frsig  = v->vt_frsig;
        memcpy((vt_mode_t *)(uintptr_t)arg, &m, sizeof(m));
        return 0;
    }

    case VT_SETMODE: {
        vt_mode_t m;
        proc_t   *p;
        if (!user_ptr_ok(arg, sizeof(m)))
            return -E_FAULT;
        memcpy(&m, (const vt_mode_t *)(uintptr_t)arg, sizeof(m));

        if (m.mode == VT_AUTO) {
            /* Releasing control: any pending handshake on this terminal is
             * no longer meaningful, so let it finish immediately. */
            int target   = v->vt_newvt;
            v->vt_mode   = VT_AUTO;
            v->vt_owner  = 0;
            v->vt_waitv  = 0;
            v->vt_relsig = v->vt_acqsig = v->vt_frsig = 0;
            v->vt_acq_pending                         = 0;
            if (v == &g_vt[g_active] && target >= 0) {
                v->vt_newvt = -1;
                vt_do_switch(target);
            } else {
                v->vt_newvt = -1;
            }
            return 0;
        }

        if (m.mode != VT_PROCESS)
            return -E_INVAL;
        /* A process-mode terminal needs a release signal; acquisition and
         * frame-buffer signals are optional.  Distributions use SIGUSR1/SIGUSR2. */
        if (m.relsig <= 0 || m.relsig >= NSIG)
            return -E_INVAL;
        if ((m.acqsig < 0 || m.acqsig >= NSIG) || (m.frsig < 0 || m.frsig >= NSIG))
            return -E_INVAL;
        p = proc_current();
        if (!p)
            return -E_PERM;

        v->vt_mode        = VT_PROCESS;
        v->vt_waitv       = (uint8_t)(m.waitv ? 1 : 0);
        v->vt_relsig      = m.relsig;
        v->vt_acqsig      = m.acqsig;
        v->vt_frsig       = m.frsig;
        v->vt_owner       = p->pid;
        v->vt_newvt       = -1;
        v->vt_acq_pending = 0;
        return 0;
    }

    case VT_DISALLOCATE:
        /* Terminals are static.  Clearing the session is the only part of
         * "deallocate" that means anything here, and it is what lets a fresh
         * getty claim the line. */
        if (arg > NR_VT)
            return -E_INVAL;
        if (arg == 0)
            v->sid = 0;
        else
            g_vt[arg - 1].sid = 0;
        return 0;

    default:
        return -E_NOTTY;
    }
}

/* ---- setup ------------------------------------------------------------- */
void tty_init(void)
{
    memset(g_vt, 0, sizeof(g_vt));
    g_active = 0;

    for (int i = 0; i < NR_VT; i++) {
        /*
         * Every terminal, tty1 included, gets a console of its own.  tty1 used
         * to borrow console 0 -- the kernel's -- so that the boot log stayed
         * on screen; that aliasing is exactly what made a running klog fatal
         * to the terminal: printk() and the shell share one cell buffer, one
         * cursor and one scroll region, so every kernel line moved the shell's
         * cursor and, once the screen filled, scrolled its output away.
         * The boot log still shows, because tty1 adopts console 0's screen
         * right below (fbcon_clone_from_kernel) and keeps its own copy.
         */
        g_vt[i].con      = fbcon_alloc();
        g_vt[i].vt_mode  = VT_AUTO;
        g_vt[i].vt_newvt = -1;
        g_vt[i].kd_mode  = KD_TEXT;
        g_vt[i].kbd_mode = K_XLATE;
        tty_termios_defaults(&g_vt[i].tio);
    }

    /* Continue the boot log on tty1, then hand the screen to it: from here on
     * the kernel's console is a separate buffer that only fbcon_panic() (or
     * an explicit fbcon_activate(FBCON_KCON)) puts back on screen. */
    if (g_vt[0].con >= 0) {
        fbcon_clone_from_kernel(g_vt[0].con);
        fbcon_activate(g_vt[0].con);
    }

    /* Modifier state is global (one keyboard), so it starts clean; the 8042
     * bring-up itself lives in tty_kbd.c with the scancode decoder. */
    tty_keyboard_init();

    /*
     * /dev/tty1 .. /dev/tty6 name one terminal each; /dev/tty is "mine",
     * resolved per caller; /dev/console is where the kernel talks, which is
     * always terminal 1.  An init system opens one or the other with no way
     * to ask which exists, so all of them have to.
     */
    static const char *vt_names[NR_VT] = {
        "tty1", "tty2", "tty3", "tty4", "tty5", "tty6",
    };
    for (int i = 0; i < NR_VT; i++) {
        /* Every /dev char node goes through the chrdev registry; the node
         * itself is created by chrdev_populate() after init.  Linux gives
         * /dev/ttyN major 4 and minor N, so stat() and mknod see real
         * device numbers instead of (0,0). */
        cdev_add_vfs("", vt_names[i], TTY_MAJOR, (uint32_t)i + 1, 1, 0620, 0, 5,
                     (const vfs_ops_t *)tty_ops(), &g_vt[i]);
        subsys_set_state(subsys_register(vt_names[i], vt_names[i], SUBSYS_CLASS_TTY, 4, i + 1),
                         SUBSYS_STATE_LIVE);
    }
    cdev_add_vfs("", "tty", TTY_CONSOLE_MAJOR, 0, 1, 0666, 0, 5, (const vfs_ops_t *)tty_ops(),
                 NULL);
    /* /dev/tty0 is Linux's alias for the foreground VT; marker resolution in
     * vt_of_node() keeps it correct after every Ctrl-Alt-Fn switch. */
    cdev_add_vfs("", "tty0", TTY_MAJOR, 0, 1, 0666, 0, 5, (const vfs_ops_t *)tty_ops(),
                 VT_PRIV_ACTIVE);
    cdev_add_vfs("", "console", TTY_CONSOLE_MAJOR, 1, 1, 0600, 0, 0, (const vfs_ops_t *)tty_ops(),
                 VT_PRIV_CONSOLE);
    vcs_init(); /* /dev/vcs, /dev/vcsa: the active screen as a file */
    subsys_set_state(subsys_register("tty", "tty", SUBSYS_CLASS_TTY, 5, 0), SUBSYS_STATE_LIVE);
    subsys_set_state(subsys_register("console", "console", SUBSYS_CLASS_TTY, 5, 1),
                     SUBSYS_STATE_LIVE);

    dbg_puts("GNOS: tty ready (");
    dbg_puts_dec(NR_VT);
    dbg_puts(" virtual terminals, Ctrl-Alt-F1..F");
    dbg_puts_dec(NR_VT);
    dbg_puts(" switches)\r\n");
}
