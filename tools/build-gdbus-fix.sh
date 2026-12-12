#!/bin/sh
# build-gdbus-fix.sh — rebuild libgio-2.0.so.0 with the GNOS lost-wakeup fix.
#
# WHY: on GNOS, GLib's synchronous GDBus calls hang forever.  A GDBus sync
# helper (g_dbus_connection_send_message_with_reply_sync) and the proxy sync
# init (gdbusproxy.c:initable_init) each create a PRIVATE GMainContext, push
# it, fire an async call, then g_main_loop_run() waiting for the callback.
# The worker signals completion by writing to the GMainContext wakeup fd.
# On GNOS that wakeup is a pipe whose 1-byte drain loop (g_wakeup_acknowledge)
# does not reliably terminate, so check()/dispatch() never run and the main
# loop never returns.  Fix: attach a 50 ms heartbeat GSource to each private
# context.  The heartbeat both wakes the loop periodically and forces GLib
# to compute a FINITE poll timeout, so a lost wakeup self-heals in ~50 ms.
# Verified with src/usr/gdbusrepro.c (all M1-M8 steps pass) and xfconf-query.
#
# This script is self-contained: it downloads glib 2.90.2 source, applies the
# two patches, cross-builds libgio with musl-gcc, and deploys the result into
# build/alpine-rootfs/usr/lib and build/initrd-root/usr/lib.  All state lives
# under /tmp; nothing here is committed except this script.
#
# Prerequisites (host): musl-gcc (apt install musl-tools), meson, ninja,
#   pkg-config, curl, tar, strip, and the cached build/apkcache/apk.static.
# Run from the repo root:  sh tools/build-gdbus-fix.sh

set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
GLIB_VER=2.90.2
WORK=/tmp/gnos-glib-fix
SYSROOT=$WORK/sysroot
SRC=$WORK/glib-src
BUILD=$WORK/build

MIRROR=${ALPINE_MIRROR:-https://mirrors.hust.edu.cn/alpine}
APK=$ROOT/build/apkcache/apk.static

echo "==> 1. fetch glib $GLIB_VER source"
mkdir -p "$WORK"
if [ ! -f "$WORK/glib.tar.gz" ]; then
    curl -sSL -o "$WORK/glib.tar.gz" \
        "https://gitlab.gnome.org/GNOME/glib/-/archive/$GLIB_VER/glib-$GLIB_VER.tar.gz"
fi
rm -rf "$SRC" && mkdir -p "$SRC"
tar xzf "$WORK/glib.tar.gz" -C "$SRC" --strip-components=1
# gvdb subproject (git wrap) is needed by meson
rmdir "$SRC/subprojects/gvdb" 2>/dev/null || true
if [ ! -f "$SRC/subprojects/gvdb/meson.build" ]; then
    git clone --depth 1 https://gitlab.gnome.org/GNOME/gvdb.git \
        "$SRC/subprojects/gvdb"
fi

echo "==> 2. install Alpine -dev deps into a temp sysroot (for musl headers/.pc)"
rm -rf "$SYSROOT"
mkdir -p "$SYSROOT/etc/apk"
cp -r "$ROOT/build/alpine-rootfs/etc/apk/keys" "$SYSROOT/etc/apk/"
cp "$ROOT/build/alpine-rootfs/etc/apk/repositories" "$SYSROOT/etc/apk/"
$APK --root "$SYSROOT" --cache-dir "$WORK/apk-cache" add --initdb --no-cache \
    --usermode glib-dev pcre2-dev libffi-dev zlib-dev
# glib's meson thinks ngettext is in libc (musl) and omits -lintl, but the
# libintl.h it uses remaps gettext->libintl_gettext via asm aliases.  Give
# pkg-config an intl.pc so linking libglib/libgio pulls in libintl.so.
cat > "$SYSROOT/usr/lib/pkgconfig/intl.pc" <<'EOF'
prefix=/usr
libdir=${prefix}/lib
includedir=${prefix}/include
Name: libintl
Description: GNU gettext
Version: 0.22
Libs: -L${libdir} -lintl
Cflags: -I${includedir}
EOF

echo "==> 3. apply the two heartbeat patches"
python3 - "$SRC" <<'PY'
import sys, os
src = sys.argv[1]

# --- patch 1: gio/gdbusconnection.c ---------------------------------------
p = os.path.join(src, 'gio/gdbusconnection.c')
s = open(p).read()
old_cb = '''send_message_with_reply_sync_cb (GDBusConnection *connection,
                                 GAsyncResult    *res,
                                 gpointer         user_data)
{
  SendMessageSyncData *data = user_data;
  data->res = g_object_ref (res);
  g_main_loop_quit (data->loop);
}
'''
new_cb = old_cb + '''
/* GNOS workaround: wake the private context periodically so the main loop
 * re-runs prepare/check/dispatch even if the GWakeup pipe signal is missed. */
static gboolean
send_message_sync_heartbeat (gpointer user_data)
{
  g_main_context_wakeup ((GMainContext *) user_data);
  return TRUE;
}
'''
assert old_cb in s, "gdbusconnection.c callback anchor not found"
s = s.replace(old_cb, new_cb, 1)
old_push = '''  g_main_context_push_thread_default (data.context);

  g_dbus_connection_send_message_with_reply (connection,'''
new_push = '''  g_main_context_push_thread_default (data.context);

  /* GNOS: finite poll timeout + periodic wakeup for the private context. */
  {
    GSource *hb = g_timeout_source_new (50);
    g_source_set_callback (hb, send_message_sync_heartbeat, data.context, NULL);
    g_source_attach (hb, data.context);
    g_source_unref (hb);
  }

  g_dbus_connection_send_message_with_reply (connection,'''
assert old_push in s, "gdbusconnection.c push anchor not found"
s = s.replace(old_push, new_push, 1)
open(p, 'w').write(s)

# --- patch 2: gio/gdbusproxy.c --------------------------------------------
p = os.path.join(src, 'gio/gdbusproxy.c')
s = open(p).read()
old_cb = '''async_initable_init_async_cb (GObject      *source_object,
                              GAsyncResult *res,
                              gpointer      user_data)
{
  InitableAsyncInitableData *data = user_data;
  data->res = g_object_ref (res);
  g_main_loop_quit (data->loop);
}
'''
new_cb = old_cb + '''
/* GNOS workaround: periodic wakeup for the private sync-init context. */
static gboolean
proxy_init_heartbeat (gpointer user_data)
{
  g_main_context_wakeup ((GMainContext *) user_data);
  return TRUE;
}
'''
assert old_cb in s, "gdbusproxy.c callback anchor not found"
s = s.replace(old_cb, new_cb, 1)
old_push = '''  g_main_context_push_thread_default (data->context);

  async_initable_init_second_async (G_ASYNC_INITABLE (initable),'''
new_push = '''  g_main_context_push_thread_default (data->context);

  /* GNOS: finite poll timeout + periodic wakeup for the private context. */
  {
    GSource *hb = g_timeout_source_new (50);
    g_source_set_callback (hb, proxy_init_heartbeat, data->context, NULL);
    g_source_attach (hb, data->context);
    g_source_unref (hb);
  }

  async_initable_init_second_async (G_ASYNC_INITABLE (initable),'''
assert old_push in s, "gdbusproxy.c push anchor not found"
s = s.replace(old_push, new_push, 1)
open(p, 'w').write(s)

# --- patch 3: gio/gdbusnameowning.c ---------------------------------------
# g_bus_own_name() dispatches bus_acquired_handler on the thread-default
# GMainContext via the ASYNC g_bus_get() callback.  xfce4-session calls it on
# the GTK main context, which has no heartbeat, so its Hello reply wakeup is
# lost and bus_acquired() never fires.  Add a heartbeat to client->main_context.
p = os.path.join(src, 'gio/gdbusnameowning.c')
s = open(p).read()
anchor_fn = '''static void
connection_get_cb (GObject      *source_object,
'''
hb_fn = '''/* GNOS workaround: periodic wakeup for the async own-name context. */
static gboolean
name_owning_heartbeat (gpointer user_data)
{
  g_main_context_wakeup ((GMainContext *) user_data);
  return TRUE;
}

''' + anchor_fn
assert anchor_fn in s, "gdbusnameowning.c connection_get_cb anchor not found"
s = s.replace(anchor_fn, hb_fn, 1)
old_ctx = '''  client->main_context = g_main_context_ref_thread_default ();
'''
new_ctx = '''  client->main_context = g_main_context_ref_thread_default ();

  /* GNOS: finite poll timeout + periodic wakeup on the context that
   * dispatches connection_get_cb/bus_get_cb -> bus_acquired_handler. */
  {
    GSource *hb = g_timeout_source_new (50);
    g_source_set_callback (hb, name_owning_heartbeat, client->main_context, NULL);
    g_source_attach (hb, client->main_context);
    g_source_unref (hb);
  }
'''
assert s.count(old_ctx) == 2, "expected 2 main_context anchors in gdbusnameowning.c"
s = s.replace(old_ctx, new_ctx)  # both g_bus_own_name_on_connection and g_bus_own_name
open(p, 'w').write(s)

# --- patch 4: gio/gdbusconnection.c g_bus_get() ----------------------------
# The ASYNC g_bus_get() (used by g_bus_own_name) does AUTH+Hello via
# g_async_initable_init_async, whose wakeup is lost on GNOS just like the
# sync paths were -- but that private worker context has no heartbeat, so
# g_task_return is never called and cb (bus_acquired) never dispatches.
# Replace the async init with the proven SYNC init + g_task_return_pointer;
# the GTask callback then fires on the caller's (heartbeated) context.
p = os.path.join(src, 'gio/gdbusconnection.c')
s = open(p).read()
old_get = '''  connection = get_uninitialized_connection (bus_type, cancellable, &error);
  if (connection == NULL)
    {
      g_assert (error != NULL);
      g_task_return_error (task, error);
      g_object_unref (task);
    }
  else
    {
      g_async_initable_init_async (G_ASYNC_INITABLE (connection),
                                   G_PRIORITY_DEFAULT,
                                   cancellable,
                                   bus_get_async_initable_cb,
                                   task);
    }
'''
new_get = '''  connection = get_uninitialized_connection (bus_type, cancellable, &error);
  if (connection == NULL)
    {
      g_assert (error != NULL);
      g_task_return_error (task, error);
      g_object_unref (task);
    }
  else if (!g_initable_init (G_INITABLE (connection), cancellable, &error))
    {
      /* GNOS: synchronous AUTH+Hello (the async path loses its wakeup). */
      g_task_return_error (task, error);
      g_object_unref (connection);
      g_object_unref (task);
    }
  else
    {
      g_task_return_pointer (task, connection, g_object_unref);
      g_object_unref (task);
    }
'''
assert old_get in s, "g_bus_get async init anchor not found"
s = s.replace(old_get, new_get, 1)
open(p, 'w').write(s)
print("heartbeat patches applied (4 files incl. g_bus_get sync)")
PY

echo "==> 4. meson cross-configure + build"
cat > "$WORK/musl.ini" <<EOF
[binaries]
c = 'musl-gcc'
cpp = 'g++'
ar = 'ar'
strip = 'strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'linux'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
[built-in options]
c_args = ['-O2']
c_link_args = []
EOF
rm -rf "$BUILD"
PKG_CONFIG_LIBDIR="$SYSROOT/usr/lib/pkgconfig" \
PKG_CONFIG_SYSROOT_DIR="$SYSROOT" \
meson setup "$BUILD" "$SRC" --cross-file "$WORK/musl.ini" \
    -Ddefault_library=shared -Dintrospection=disabled -Dman=false \
    -Dman-pages=false -Dtests=false -Dnls=disabled -Dglib_debug=disabled \
    -Dselinux=disabled -Dlibmount=disabled -Ddtrace=false -Dsystemtap=false
# meson omits -lintl even with intl.pc (its ngettext-in-libc heuristic).
# Add -lintl to every shared-library LINK_ARGS only (not the static ar rules).
python3 - "$BUILD" "$SYSROOT" <<'PY'
import sys, os
build, sysroot = sys.argv[1], sys.argv[2]
p = os.path.join(build, 'build.ninja')
lines = open(p).read().split('\n')
for i, l in enumerate(lines):
    if l.startswith(' LINK_ARGS = ') and '-shared' in l and '-lintl' not in l:
        lines[i] = l + ' -L%s/usr/lib -Wl,--no-as-needed -lintl' % sysroot
open(p, 'w').write('\n'.join(lines))
PY
ninja -C "$BUILD" -j"$(nproc)" gio/libgio-2.0.so.0.9000.2

echo "==> 5. deploy (strip to ~2 MB, keep SONAME)"
strip --strip-unneeded "$BUILD/gio/libgio-2.0.so.0.9000.2" -o "$WORK/libgio-fixed.so"
for d in "$ROOT/build/alpine-rootfs/usr/lib" "$ROOT/build/initrd-root/usr/lib"; do
    [ -d "$d" ] || continue
    [ -e "$d/libgio-2.0.so.0.9000.2.orig" ] || \
        cp "$d/libgio-2.0.so.0.9000.2" "$d/libgio-2.0.so.0.9000.2.orig"
    cp "$WORK/libgio-fixed.so" "$d/libgio-2.0.so.0.9000.2"
done
echo "==> done: $(stat -c%s "$WORK/libgio-fixed.so") bytes deployed"
echo "NOTE: rebuild the initrd/ISO (make ... guistart) after this script."
