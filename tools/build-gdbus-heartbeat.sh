#!/bin/sh
# build-gdbus-heartbeat.sh — rebuild libgio with the GNOS GDBus heartbeat patch.
#
# WHY: on GNOS a synchronous GDBus call (g_dbus_connection_send_message_with_reply_sync
# and the g_dbus_proxy_new_sync private context) can park forever in g_main_loop_run():
# the GMainContext GWakeup signal can be lost, and the private context polls with an
# infinite timeout.  Fix: attach a 50 ms heartbeat timeout source to every private
# sync context, which both wakes the loop and forces GLib to compute a FINITE poll
# timeout.  Verified: gdbusrepro M1-M8 all pass, xfconf-query returns values.
#
# The source patch lives in tools/gdbus-heartbeat.patch (two files:
# gio/gdbusconnection.c + gio/gdbusproxy.c).  This script reproduces the musl
# cross-build that produced the deployed libgio-2.0.so.0.9000.2.
#
# PREREQUISITES (host):
#   - musl-gcc          (apt install musl-tools)
#   - meson, ninja, pkg-config, git, curl, strip
#   - build/apkcache/apk.static  (GNOS rootfs build cache)
#
# DEPLOYED TARGETS (build products — rebuilt rootfs overwrites them, rerun this):
#   build/alpine-rootfs/usr/lib/libgio-2.0.so.0.9000.2
#   build/initrd-root/usr/lib/libgio-2.0.so.0.9000.2
# Originals are kept alongside as *.orig.
#
# KNOWN REMAINDER (separate issue, NOT fixed by this): xfce4-session still stalls
# before bus_acquired() (gtk_init stage); the GDBus sync path itself is fixed.

set -eu

GLIB_VER=2.90.2
WORK=${WORK:-/tmp/glib-hb-work}
SYSROOT=$WORK/sysroot
SRC=$WORK/glib-$GLIB_VER
BUILD=$WORK/build
REPO_ROOT=$(cd "$(dirname "$0")/.." && pwd)
APK=$REPO_ROOT/build/apkcache/apk.static
ALPINE_MIRROR=${ALPINE_MIRROR:-https://mirrors.hust.edu.cn/alpine/latest-stable/main}
ALPINE_COMMUNITY=${ALPINE_COMMUNITY:-https://mirrors.hust.edu.cn/alpine/latest-stable/community}

# --- 1. sources ---------------------------------------------------------------
if [ ! -f "$SRC/meson.build" ]; then
    mkdir -p "$WORK"
    if [ ! -f "$WORK/glib-$GLIB_VER.tar.gz" ]; then
        curl -fsSL -o "$WORK/glib-$GLIB_VER.tar.gz" \
            "https://gitlab.gnome.org/GNOME/glib/-/archive/$GLIB_VER/glib-$GLIB_VER.tar.gz"
    fi
    tar xzf "$WORK/glib-$GLIB_VER.tar.gz" -C "$WORK"
fi

# gvdb is a meson wrap (empty dir in the tarball); clone it in place.
if [ ! -f "$SRC/subprojects/gvdb/meson.build" ]; then
    rm -rf "$SRC/subprojects/gvdb"
    git clone --depth 1 https://gitlab.gnome.org/GNOME/gvdb.git "$SRC/subprojects/gvdb"
fi

# --- 2. apply the heartbeat patch (idempotent) ------------------------------
if ! patch -p1 -d "$SRC" --dry-run -R < "$REPO_ROOT/tools/gdbus-heartbeat.patch" >/dev/null 2>&1; then
    patch -p1 -d "$SRC" < "$REPO_ROOT/tools/gdbus-heartbeat.patch"
fi

# --- 3. dev sysroot (Alpine packages, usermode apk) ---------------------------
if [ ! -f "$SYSROOT/usr/lib/pkgconfig/glib-2.0.pc" ]; then
    mkdir -p "$SYSROOT"
    "$APK" --root "$SYSROOT" --usermode --initdb \
        add glib-dev pcre2-dev libffi-dev zlib-dev \
        -X "$ALPINE_MIRROR" -X "$ALPINE_COMMUNITY"
fi

# --- 4. musl cross file ------------------------------------------------------
cat > "$WORK/musl.ini" <<'EOF'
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

# --- 5. meson setup -----------------------------------------------------------
rm -rf "$BUILD"
cd "$SRC"
PKG_CONFIG_LIBDIR=$SYSROOT/usr/lib/pkgconfig \
PKG_CONFIG_SYSROOT_DIR=$SYSROOT \
meson setup "$BUILD" \
    -Ddefault_library=shared -Dintrospection=disabled \
    -Dman=false -Dman-pages=false -Dtests=false -Dnls=disabled \
    -Dglib_debug=disabled -Dselinux=disabled -Dlibmount=disabled \
    -Ddtrace=false -Dsystemtap=false \
    --cross-file="$WORK/musl.ini"

# --- 6. musl libintl linker fix -----------------------------------------------
# musl's libintl.h aliases gettext->libintl_gettext via asm, but meson's
# dependency('intl') detection thinks libc provides it and never adds -lintl,
# so libglib fails to link.  Append -lintl (sysroot path) to every shared-lib
# LINK_ARGS line in the generated build.ninja.
python3 - "$BUILD/build.ninja" "$SYSROOT" <<'PY'
import sys
ninja_path, sysroot = sys.argv[1], sys.argv[2]
lines = open(ninja_path).read().split('\n')
cnt = 0
for i, ln in enumerate(lines):
    if ln.startswith('LINK_ARGS =') and '-shared' in ln and '-lintl' not in ln:
        lines[i] = ln + f' -L{sysroot}/usr/lib -lintl'
        cnt += 1
open(ninja_path, 'w').write('\n'.join(lines))
print(f'patched {cnt} shared-lib LINK_ARGS lines')
PY

# --- 7. build -------------------------------------------------------------------
cd "$BUILD"
ninja -j"$(nproc)" gio/libgio-2.0.so.0.9000.2

# --- 8. deploy (backup originals once) ----------------------------------------
strip --strip-unneeded gio/libgio-2.0.so.0.9000.2
for d in "$REPO_ROOT/build/alpine-rootfs/usr/lib" "$REPO_ROOT/build/initrd-root/usr/lib"; do
    [ -d "$d" ] || continue
    [ -f "$d/libgio-2.0.so.0.9000.2.orig" ] || cp "$d/libgio-2.0.so.0.9000.2" "$d/libgio-2.0.so.0.9000.2.orig"
    cp gio/libgio-2.0.so.0.9000.2 "$d/libgio-2.0.so.0.9000.2"
    echo "deployed: $d/libgio-2.0.so.0.9000.2"
done

echo "done. Rebuild the ISO/initrd to pick up the new libgio."