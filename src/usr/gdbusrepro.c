/* SPDX-License-Identifier: GPL-2.0 */
/*
 * gdbusrepro.c — minimal GDBus client that step-logs the wakeup-fd lifecycle
 * of the xfconf peer call that hangs on GNOS.  (GPL-2.0)
 *
 * 'xfconf-query' wedges on this kernel: the Properties.GetAll reply IS
 * delivered end-to-end, but the GDBus worker's wakeup write (an 8-byte eventfd
 * write in g_wakeup_signal) hits -EBADF because the GMainContext GWakeup was
 * already freed, so the main thread parks forever in futex(FUTEX_WAIT, val=0).
 *
 * v2 decomposes the previously-opaque g_bus_get_sync() into fine-grained,
 * TIMESTAMPED public-API steps so the debugcon shows exactly which sub-step
 * wedges:
 *   M1 address lookup   M2 connect+AUTH (no Hello)
 *   M3 Hello            M4 GetNameOwner   M5 AddMatch
 *   M6 proxy init       M7 GetAllProperties  M8 GetProperty
 * Optional modes (argv[1]):
 *   --shared  test the cached/shared GDBus connection path (M9)
 *   --ctx     async Hello on an owned GMainContext w/ capped poll + heartbeat (M10)
 *   --async   use async g_bus_get with our own GMainLoop (M11)
 *
 * All output is write(2) to stdout (unbuffered -> debugcon); the SIGALRM
 * watchdog always names the deepest live step.
 */
#include <glib.h>
#include <gio/gio.h>

#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAXD 8
#define SLEN 128
static char      stk[MAXD][SLEN], wedgestr[SLEN + 96];
static long long t0, ts0[MAXD];
static unsigned  bud[MAXD];
static int       dep;

static void emit(const char *fmt, ...)
{
    char    b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n >= (int)sizeof b)
            n = sizeof b - 1;
        write(STDOUT_FILENO, b, (size_t)n); /* unbuffered, signal-safe */
    }
}

static long long tms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 - t0;
}

static void rewedge(void) /* deepest live step wins */
{
    snprintf(wedgestr, sizeof wedgestr, "GDBUSREPRO WEDGED after: %s\n",
             dep ? stk[dep - 1] : "main");
}

static void beginstep_s(const char *what, unsigned secs)
{
    long long t = tms();
    if (dep < MAXD) {
        snprintf(stk[dep], SLEN, "%s", what);
        ts0[dep] = t;
        bud[dep] = secs;
        dep++;
    }
    rewedge();
    emit("GDBUSREPRO >>> [%lldms] %s\n", t, what);
    alarm(secs); /* arm AFTER the wedge text names the deepest step */
}

static void endstep(int ok)
{
    long long   e = tms(), d = dep ? e - ts0[dep - 1] : 0;
    const char *what = dep ? stk[dep - 1] : "?";
    if (dep)
        dep--;
    rewedge();
    emit("GDBUSREPRO <<< [%lldms,+%lldms] %s %s\n", e, d, what, ok ? "ok" : "FAIL");
    alarm(dep ? bud[dep - 1] : 0); /* parent gets a fresh window */
}

static void clrerr(GError **e)
{
    if (*e) {
        g_error_free(*e);
        *e = NULL;
    }
}

static void onalarm(int s)
{
    (void)s;
    write(STDOUT_FILENO, wedgestr, strlen(wedgestr));
    _exit(90);
}

/* one bus-daemon method call with markers + a FINITE timeout */
static GVariant *mcall(GDBusConnection *c, const char *label, const char *method, GVariant *params,
                       const GVariantType *rt)
{
    GError *e = NULL;
    beginstep_s(label, 5);
    GVariant *v = g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", method, params, rt,
                                              G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &e);
    endstep(v != NULL);
    if (!v) {
        emit("GDBUSREPRO %s err: %s\n", label, e ? e->message : "?");
        if (e)
            g_error_free(e);
    }
    return v;
}

/* ---- optional diagnostics --------------------------------------------- */
static GPollFunc real_poll;
static int       n_polls, n_caps;

static gint trace_poll(GPollFD *f, guint nf, gint t)
{
    n_polls++;
    if (t < 0 || t > 50) { /* cap infinite/very long waits to 50 ms */
        t = 50;
        n_caps++;
        emit("GDBUSREPRO poll nfds=%u capped\n", nf);
    }
    /* GPollFD and struct pollfd share the same fd/events/revents layout. */
    return real_poll ? real_poll(f, nf, t) : poll((struct pollfd *)f, nf, t);
}

static gboolean hb(gpointer d)
{
    (void)d;
    emit("GDBUSREPRO heartbeat polls=%d caps=%d\n", n_polls, n_caps);
    return TRUE;
}

static void on_unique(GObject *o, GParamSpec *p, gpointer d)
{
    (void)p;
    (void)d;
    const gchar *u = g_dbus_connection_get_unique_name(G_DBUS_CONNECTION(o));
    emit("GDBUSREPRO M3 unique-name=%s\n", u ? u : "-");
}

static void on_closed(GDBusConnection *c, gboolean rem, GError *e, gpointer d)
{
    (void)c;
    (void)d;
    emit("GDBUSREPRO M-EVENT closed remote=%d %s\n", rem, e ? e->message : "-");
}

static void async_cb(GObject *s, GAsyncResult *r, gpointer d)
{
    (void)s;
    GError          *e = NULL;
    GDBusConnection *c = g_bus_get_finish(r, &e);
    emit("GDBUSREPRO M11 async cb conn=%s err=%s\n", c ? "ok" : "NULL", e ? e->message : "-");
    if (e)
        g_error_free(e);
    if (c)
        g_object_unref(c);
    g_main_loop_quit((GMainLoop *)d);
}

static gboolean async_bail(gpointer d)
{
    emit("GDBUSREPRO M11 async TIMEOUT\n");
    g_main_loop_quit((GMainLoop *)d);
    return FALSE;
}

/* --ctx mode: async Hello on a caller-owned GMainContext.  g_dbus_connection_call()
 * attaches the reply GTask to the thread-default context, so our capped poll
 * func and heartbeat actually observe the reply wait (unlike the sync path,
 * which replaces the thread-default with a private context). */
static void ctx_call_cb(GObject *s, GAsyncResult *r, gpointer d)
{
    GError   *e = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(s), r, &e);
    emit("GDBUSREPRO M10 async Hello=%s err=%s\n", v ? "ok" : "NULL", e ? e->message : "-");
    if (v)
        g_variant_unref(v);
    if (e)
        g_error_free(e);
    g_main_loop_quit((GMainLoop *)d);
}

static gboolean ctx_bail(gpointer d)
{
    emit("GDBUSREPRO M10 async TIMEOUT\n");
    g_main_loop_quit((GMainLoop *)d);
    return FALSE;
}

/* --own-name mode: reproduce xfce4-session's g_bus_own_name() path exactly,
 * which uses the ASYNC g_bus_get() and dispatches bus_acquired on the
 * thread-default GMainContext.  Mark each callback to see which one wedges. */
static GMainLoop *own_loop;
static void own_bus_acquired(GDBusConnection *c, const gchar *name, gpointer d)
{
    (void)c; (void)d;
    emit("GDBUSREPRO OWN bus_acquired name=%s\n", name ? name : "-");
}
static void own_name_acquired(GDBusConnection *c, const gchar *name, gpointer d)
{
    (void)c; (void)d;
    emit("GDBUSREPRO OWN name_acquired name=%s\n", name ? name : "-");
    if (own_loop) g_main_loop_quit(own_loop);
}
static void own_name_lost(GDBusConnection *c, const gchar *name, gpointer d)
{
    (void)c; (void)d;
    emit("GDBUSREPRO OWN name_lost name=%s\n", name ? name : "-");
    if (own_loop) g_main_loop_quit(own_loop);
}
static gboolean own_bail(gpointer d)
{
    emit("GDBUSREPRO OWN TIMEOUT (no name_acquired)\n");
    g_main_loop_quit((GMainLoop *)d);
    return FALSE;
}

int main(int argc, char **argv)
{
    GError         *err = NULL;
    struct timespec boot;
    const gchar    *u, *cu;
    GVariant       *r;

    signal(SIGALRM, onalarm);
    clock_gettime(CLOCK_MONOTONIC, &boot);
    t0 = (long long)boot.tv_sec * 1000 + boot.tv_nsec / 1000000;
    emit("GDBUSREPRO start pid=%d\n", (int)getpid());
    emit("GDBUSREPRO DBUS_SESSION_BUS_ADDRESS=%s\n",
         getenv("DBUS_SESSION_BUS_ADDRESS") ? getenv("DBUS_SESSION_BUS_ADDRESS") : "<none>");

    /* M1: resolve the session bus address (env read / autolaunch). */
    beginstep_s("M1 g_dbus_address_get_for_bus_sync", 5);
    gchar *addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &err);
    endstep(addr != NULL);
    emit("GDBUSREPRO M1 addr=%s\n", addr ? addr : "-");
    if (!addr) {
        emit("GDBUSREPRO err: %s\n", err ? err->message : "?");
        return 1;
    }

    /* --own-name mode: reproduce xfce4-session's g_bus_own_name path BEFORE
     * creating any independent connection (xfce4-session does not call M2). */
    if (argc > 1 && strcmp(argv[1], "--own-name") == 0) {
        GMainContext *ctx = g_main_context_new();
        g_main_context_push_thread_default(ctx);
        own_loop = g_main_loop_new(ctx, FALSE);
        beginstep_s("OWN g_bus_own_name(org.xfce.SessionManager)", 7);
        guint owner = g_bus_own_name(G_BUS_TYPE_SESSION,
            "org.xfce.SessionManager", G_BUS_NAME_OWNER_FLAGS_NONE,
            own_bus_acquired, own_name_acquired, own_name_lost, NULL, NULL);
        (void)owner;
        GSource *bail = g_timeout_source_new(5000);
        g_source_set_callback(bail, own_bail, own_loop, NULL);
        g_source_attach(bail, ctx);
        g_source_unref(bail);
        g_main_loop_run(own_loop);
        endstep(1);
        g_main_context_pop_thread_default(ctx);
        emit("GDBUSREPRO OWN done\n");
        return 0;
    }

    /* M2: connect + AUTH only.  OMIT MESSAGE_BUS_CONNECTION so GLib does not
     * hide Hello inside this call (that was the previously opaque step). */
    beginstep_s("M2 new_for_address_sync(AUTH_CLIENT|CROSS_NAMESPACE, no Hello)", 5);
    GDBusConnection *conn = g_dbus_connection_new_for_address_sync(
        addr,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_CROSS_NAMESPACE,
        NULL, NULL, &err);
    endstep(conn != NULL);
    if (!conn) {
        emit("GDBUSREPRO err: %s\n", err ? err->message : "?");
        return 1;
    }
    g_dbus_connection_set_exit_on_close(conn, TRUE);
    g_signal_connect(conn, "notify::unique-name", G_CALLBACK(on_unique), NULL);
    g_signal_connect(conn, "closed", G_CALLBACK(on_closed), NULL);

    /* --ctx mode: run Hello ASYNC on a caller-owned GMainContext with a
     * 50 ms-capped poll func + a 200 ms heartbeat.  Unlike the sync path
     * (which replaces thread-default with a private context), g_dbus_call's
     * GTask attaches the reply source to OUR context, so trace_poll/hb run.
     * This is the only public path where a caller context governs the wait. */
    if (argc > 1 && strcmp(argv[1], "--ctx") == 0) {
        GMainContext *ctx = g_main_context_new();
        real_poll         = g_main_context_get_poll_func(ctx);
        g_main_context_set_poll_func(ctx, trace_poll);
        GSource *hs = g_timeout_source_new(200);
        g_source_set_callback(hs, hb, NULL, NULL);
        g_source_attach(hs, ctx);
        g_source_unref(hs);
        GMainLoop *loop = g_main_loop_new(ctx, FALSE);
        GSource   *bs   = g_timeout_source_new(5000);
        g_source_set_callback(bs, ctx_bail, loop, NULL);
        g_source_attach(bs, ctx);
        g_source_unref(bs);
        g_main_context_push_thread_default(ctx);
        beginstep_s("M10 async Hello(owned ctx, poll cap 50ms)", 7);
        g_dbus_connection_call(conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                               "org.freedesktop.DBus", "Hello", NULL, G_VARIANT_TYPE("(s)"),
                               G_DBUS_CALL_FLAGS_NONE, 5000, NULL, ctx_call_cb, loop);
        g_main_loop_run(loop);
        endstep(1);
        g_main_context_pop_thread_default(ctx);
        emit("GDBUSREPRO polls=%d caps=%d\n", n_polls, n_caps);
        g_main_loop_unref(loop);
        g_main_context_unref(ctx);
        alarm(0);
        return n_polls ? 0 : 2; /* heartbeats seen => our ctx governed the wait */
    }

    /* M3: explicit Hello with a FINITE 5 s timeout.  An error here (instead
     * of a hang) proves the lost wakeup is in reply dispatch, not delivery. */
    r = mcall(conn, "M3 Hello(timeout=5000)", "Hello", NULL, G_VARIANT_TYPE("(s)"));
    if (!r)
        return 2;
    g_variant_get(r, "(&s)", &u);
    cu = g_dbus_connection_get_unique_name(conn);
    emit("GDBUSREPRO M3 Hello=%s unique=%s\n", u, cu ? cu : "-");
    g_variant_unref(r);

    /* M4/M5: the bus-daemon calls g_dbus_proxy_new_sync does internally. */
    r = mcall(conn, "M4 GetNameOwner(org.xfce.Xfconf)", "GetNameOwner",
              g_variant_new("(s)", "org.xfce.Xfconf"), G_VARIANT_TYPE("(s)"));
    if (r)
        g_variant_unref(r);
    else
        return 3;
    r = mcall(conn, "M5 AddMatch(NameOwnerChanged)", "AddMatch",
              g_variant_new("(s)",
                            "type='signal',sender='org.freedesktop.DBus',"
                            "interface='org.freedesktop.DBus',member='NameOwnerChanged'"),
              NULL);
    if (r)
        g_variant_unref(r);
    else
        return 4;

    /* M6: proxy init for the peer. */
    beginstep_s("M6 g_dbus_proxy_new_sync(org.xfce.Xfconf)", 5);
    GDBusProxy *proxy =
        g_dbus_proxy_new_sync(conn, G_DBUS_PROXY_FLAGS_NONE, NULL, "org.xfce.Xfconf",
                              "/org/xfce/Xfconf", "org.xfce.Xfconf", NULL, &err);
    endstep(proxy != NULL);
    if (!proxy) {
        emit("GDBUSREPRO err: %s\n", err ? err->message : "?");
        return 5;
    }

    /* M7/M8: the peer calls that carry the 1976-byte reply. */
    beginstep_s("M7 GetAllProperties(xfce4-session)", 5);
    r = g_dbus_proxy_call_sync(proxy, "GetAllProperties", g_variant_new("(s)", "xfce4-session"),
                               G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    endstep(r != NULL);
    if (r) {
        gchar *s = g_variant_print(r, TRUE);
        emit("GDBUSREPRO result=%s\n", s);
        g_free(s);
        g_variant_unref(r);
    } else {
        emit("GDBUSREPRO err: %s\n", err ? err->message : "?");
        clrerr(&err);
    }

    beginstep_s("M8 GetProperty(xfce4-session,/general/FailsafeSessionName)", 5);
    r = g_dbus_proxy_call_sync(
        proxy, "GetProperty",
        g_variant_new("(ss)", "xfce4-session", "/general/FailsafeSessionName"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    endstep(r != NULL);
    if (r) {
        gchar *s = g_variant_print(r, TRUE);
        emit("GDBUSREPRO result=%s\n", s);
        g_free(s);
        g_variant_unref(r);
    } else {
        emit("GDBUSREPRO err: %s\n", err ? err->message : "?");
        clrerr(&err);
    }

    /* Optional mode: cached/shared connection path. */
    if (argc > 1 && strcmp(argv[1], "--shared") == 0) {
        beginstep_s("M9 g_bus_get_sync(shared cache)", 5);
        GDBusConnection *c2 = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
        endstep(c2 != NULL);
        emit("GDBUSREPRO M9 cached conn=%s\n", c2 ? "ok" : "NULL");
        if (c2)
            g_object_unref(c2);
        clrerr(&err);
    }

    /* --ctx is handled early (right after M2, async Hello); this stale block
     * was unreachable because M3 wedges first. */

    /* Optional mode: async g_bus_get with our own GMainLoop. */
    if (argc > 1 && strcmp(argv[1], "--async") == 0) {
        GMainLoop *loop = g_main_loop_new(NULL, FALSE);
        GSource   *bs   = g_timeout_source_new(5000);
        g_source_set_callback(bs, async_bail, loop, NULL);
        g_source_attach(bs, NULL);
        g_source_unref(bs);
        beginstep_s("M11 g_bus_get(async loop)", 7);
        g_bus_get(G_BUS_TYPE_SESSION, NULL, async_cb, loop);
        g_main_loop_run(loop);
        endstep(1);
        g_main_loop_unref(loop);
    }

    emit("GDBUSREPRO returned to main: no lost wakeup ok\n");
    alarm(0);
    return 0;
}
