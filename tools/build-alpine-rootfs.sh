#!/bin/sh
# build-alpine-rootfs.sh — make GNOS's userland be Alpine Linux.  (GPLv2)
#
# The image used to be assembled one .apk at a time by install-alpine.sh,
# which meant the guest had Alpine's *binaries* but none of what actually
# makes a system: the skeleton in /etc (os-release, passwd, shadow, profile,
# inittab), the package manager's own state in /lib/apk and the trust store
# /etc/ssl/certs.  Those were re-invented by hand in src/rootfs — and the
# copy of /etc/os-release there is exactly the "GNOS pretends to be its own
# distribution" habit this script replaces.
#
# So: take Alpine's own minirootfs, which IS a root filesystem (it is what
# every Alpine container, chroot and diskless boot starts from), and let apk
# itself install the extra packages into it.  Everything Alpine ships then
# comes from Alpine, including:
#   /etc/os-release                     NAME="Alpine Linux", ID=alpine
#   /etc/{passwd,group,shadow,profile,inittab,fstab,hostname}
#   /sbin/apk + /lib/apk/db             a working package manager
#   /lib/libssl.so.3 /lib/libcrypto.so.3 /lib/libz.so.1
#   /etc/apk/keys/*.rsa.pub             the signatures apk will trust
#   /etc/ssl/certs/ca-certificates.crt  the CA bundle its HTTPS needs
#   /etc/apk/repositories               already https://
#   /bin/busybox with every applet link already made.
#
# apk runs `--root` rather than in a chroot: it needs no privileges that way,
# and --no-scripts keeps none of the packages' maintainer code running on the
# host.  The one trigger worth reproducing -- the bitmap-font index Xorg wants
# (mkfontscale's job) -- is done at the end with the host's own tools.
#
# Usage:
#   tools/build-alpine-rootfs.sh
# Env overrides:
#   ALPINE_BRANCH   (latest-stable) ALPINE_ARCH    (x86_64)
#   ALPINE_MIRROR   (https://mirrors.hust.edu.cn/alpine)
#   ALPINE_PKGS     (extra packages on top of the minirootfs)
#   GNOS_BUILD      (build/)
set -eu

BRANCH=${ALPINE_BRANCH:-latest-stable}
ARCH=${ALPINE_ARCH:-x86_64}
MIRROR=${ALPINE_MIRROR:-https://mirrors.hust.edu.cn/alpine}
HERE=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${GNOS_BUILD:-$HERE/build}
ROOTFS=$BUILD/alpine-rootfs
CACHE=$BUILD/apkcache

# Everything the minirootfs does not carry.  It already has musl, busybox
# (with its applet links), alpine-baselayout, alpine-keys, apk-tools,
# ca-certificates-bundle and zlib/openssl, so only the parts GNOS actually
# uses on top of that are listed.  musl-dev is not for the guest: it is the
# sysroot src/usr's own programs are compiled and linked against
# (usr/include + usr/lib/{libc.a,crt*.o}).
PKGS=${ALPINE_PKGS:-"musl-dev openrc bash coreutils curl nano python3 \
                     fastfetch ncurses-terminfo \
                     file util-linux-login linux-pam \
                     xorg-server xf86-input-evdev xkbcomp xkeyboard-config \
                     xinit openbox st xeyes xsetroot mkfontscale \
                     font-liberation font-dejavu font-terminus \
                     labwc \
                     mesa mesa-dri-gallium \
                     agetty dbus eudev udev-init-scripts \
                     xfce4-session xfwm4 xfdesktop xfce4-panel \
                     xfce4-settings xfconf xfce4-notifyd \
                     xfce4-terminal"}

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fetch() {                       # url, dest
    if [ ! -s "$2" ]; then
        echo "  fetch $1"
        # The mirror can drop a TLS connection mid-transfer; retry on all
        # errors, not just the transient HTTP codes curl retries by default.
        curl -fsSL --retry 5 --retry-all-errors "$1" -o "$2.part" && mv "$2.part" "$2"
    fi
}

mkdir -p "$CACHE"
echo "=== Alpine $BRANCH ($ARCH) minirootfs -> $ROOTFS ==="

# ---- 1. the newest minirootfs of this branch ----------------------------
# The filename carries the point release (3.20.10), which only the directory
# listing knows, so ask for the listing and take the highest one.
REL_DIR="$MIRROR/$BRANCH/releases/$ARCH/"
# Point releases may carry an -rc/_rcN suffix (latest-stable often does), so
# accept any version-shaped token rather than digits and dots only.
MINI=$(curl -fsSL "$REL_DIR" |
       grep -o "alpine-minirootfs-[0-9][0-9A-Za-z._-]*-$ARCH\.tar\.gz" | sort -Vu | tail -1)
[ -n "$MINI" ] || { echo "build-alpine-rootfs: no minirootfs listed at $REL_DIR" >&2; exit 1; }
echo "  minirootfs: $MINI"
TARBALL="$CACHE/$MINI"
fetch "$REL_DIR$MINI" "$TARBALL"

# ---- 2. a static apk to install into it ---------------------------------
# The host has no apk of its own, and the one inside the minirootfs is a
# musl dynamic binary the host cannot simply run.  apk-tools-static is the
# answer: one file, no dependencies, and --root needs no privileges at all.
APK_STATIC=$CACHE/apk.static
if [ ! -x "$APK_STATIC" ]; then
    INDEX_TGZ=$CACHE/APKINDEX-$BRANCH-main.tar.gz
    fetch "$MIRROR/$BRANCH/main/$ARCH/APKINDEX.tar.gz" "$INDEX_TGZ"
    tar -xzOf "$INDEX_TGZ" APKINDEX > "$WORK/APKINDEX"
    V=$(awk '/^P:apk-tools-static$/{f=1;next} /^V:/{if(f){print substr($0,3);exit}}' \
        "$WORK/APKINDEX")
    [ -n "$V" ] || { echo "build-alpine-rootfs: no apk-tools-static in the index" >&2; exit 1; }
    fetch "$MIRROR/$BRANCH/main/$ARCH/apk-tools-static-$V.apk" \
          "$CACHE/apk-tools-static-$V.apk"
    tar -xzOf "$CACHE/apk-tools-static-$V.apk" sbin/apk.static > "$APK_STATIC"
    chmod +x "$APK_STATIC"
fi

# ---- 3. unpack the root filesystem --------------------------------------
rm -rf "$ROOTFS"
mkdir -p "$ROOTFS"
tar -xzf "$TARBALL" -C "$ROOTFS"

# ---- 4. install the extra packages with apk itself ----------------------
# --root does the extraction relative to that directory; --no-scripts keeps
# package maintainer code off the host.  The signing keys come from the
# minirootfs; the repository list is rewritten to the same mirror/branch this
# script downloaded from, so the guest and the build never disagree.  The
# overlay in src/rootfs/etc/apk/repositories is kept in sync for the booted
# image.  --allow-untrusted: latest-stable indexes can be signed by a key
# newer than the one shipped in the minirootfs keyring, and the build itself
# only installs into a throwaway tree.
printf '%s\n%s\n' "$MIRROR/$BRANCH/main" "$MIRROR/$BRANCH/community" \
    > "$ROOTFS/etc/apk/repositories"
# The mirror occasionally drops a TLS connection mid-download, which apk
# reports as "failed to extract ... I/O error".  Re-running add against the
# partially populated tree only installs what is still missing, so retry a
# few times before giving up.
added=0
for attempt in 1 2 3 4 5; do
    if "$APK_STATIC" --root "$ROOTFS" \
        --keys-dir "$ROOTFS/etc/apk/keys" \
        --repositories-file "$ROOTFS/etc/apk/repositories" \
        --arch "$ARCH" add --no-scripts --allow-untrusted $PKGS; then
        added=1
        break
    fi
    echo "build-alpine-rootfs: apk add failed (attempt $attempt), retrying" >&2
    sleep 2
done
[ "$added" = 1 ] || { echo "build-alpine-rootfs: apk add did not succeed" >&2; exit 1; }

# ---- 5. font index ------------------------------------------------------
# mkfontscale is normally run by a trigger that fires when files land in a
# font directory; --no-scripts means it never did.  Without fonts.dir and
# encodings.dir Xorg starts with an empty font path and xterm/twm come up
# blank.  -b is what makes the .pcf bitmap fonts visible, and the two -e
# directories are what fills encodings.dir.  mkfontscale echoes every XLFD it
# writes, hence stdout is dropped.
if [ -d "$ROOTFS/usr/share/fonts" ]; then
    find "$ROOTFS/usr/share/fonts" -mindepth 1 -maxdepth 1 -type d |
    while read -r fdir; do
        case "$fdir" in
            */encodings) continue ;;
        esac
        mkfontdir "$fdir" >/dev/null 2>&1 || true
        mkfontscale -b -e "$ROOTFS/usr/share/fonts/encodings" \
                    -e "$ROOTFS/usr/share/fonts/encodings/large" \
                    "$fdir" >/dev/null 2>&1 || true
        # The paths just written are host paths; point them at the image's own
        # font tree.  The encoding name comes first on the line, so this must
        # not be anchored.
        if [ -f "$fdir/encodings.dir" ]; then
            sed -i "s|$ROOTFS/usr/share/fonts/encodings|/usr/share/fonts/encodings|g" \
                "$fdir/encodings.dir"
        fi
    done
fi

# apk --root skips package triggers, so three data files the GTK stack needs
# are missing from a fresh tree:
#   shared-mime-info globs/globs2  (gdk-pixbuf picks a loader by mime type)
#   gdk-pixbuf loaders.cache       (maps a mime type to the loader .so)
#   GSettings gschemas.compiled    (compiled schema defaults)
# Without them every image decode fails ("Unrecognized image file format"),
# xfce4-session aborts at startup and all Xfce clients stall before mapping
# a window.  chroot needs root; bwrap runs the tree's own musl binaries
# unprivileged.  A writable --bind on the target directory is needed because
# the read-only root is mounted on top of it.
if command -v bwrap >/dev/null 2>&1; then
    HAVE_BWRAP=1
else
    HAVE_BWRAP=0
fi

# A third path for the same three jobs: passwordless sudo can chroot where an
# unprivileged build cannot.  CI containers and dev VMs commonly run the build
# as a normal user with sudo, and that was precisely the case that used to skip
# all three triggers -- which is fatal to the desktop, not cosmetic: without
# loaders.cache gdk-pixbuf cannot decode a single icon and xfce4-session aborts
# before any client maps a window.  Empty when neither bwrap nor sudo is usable,
# in which case the fallbacks are skipped exactly as before.
SUDO=""
if [ "$HAVE_BWRAP" = 0 ] && [ "$(id -u)" != 0 ] &&
    command -v sudo >/dev/null 2>&1 && sudo -n true >/dev/null 2>&1; then
    SUDO=sudo
fi

MIME_DIR="$ROOTFS/usr/share/mime"
if [ -d "$MIME_DIR/packages" ] && [ ! -f "$MIME_DIR/globs" ]; then
    if [ "$HAVE_BWRAP" = 1 ]; then
        bwrap --ro-bind "$ROOTFS" / --dev /dev \
              --bind "$MIME_DIR" /usr/share/mime \
              /usr/bin/update-mime-database /usr/share/mime >/dev/null 2>&1 || true
    elif [ "$(id -u)" = 0 ] || [ -n "$SUDO" ]; then
        $SUDO chroot "$ROOTFS" /usr/bin/update-mime-database /usr/share/mime >/dev/null 2>&1 || true
    fi
fi

LOADER_DIR="$ROOTFS/usr/lib/gdk-pixbuf-2.0/2.10.0"
if [ -x "$ROOTFS/usr/bin/gdk-pixbuf-query-loaders" ] && [ ! -f "$LOADER_DIR/loaders.cache" ]; then
    mkdir -p "$LOADER_DIR"
    if [ "$HAVE_BWRAP" = 1 ]; then
        bwrap --ro-bind "$ROOTFS" / --dev /dev --bind /tmp /tmp \
              /usr/bin/gdk-pixbuf-query-loaders > "$WORK/loaders.cache" 2>/dev/null &&
            cp "$WORK/loaders.cache" "$LOADER_DIR/loaders.cache" || true
    elif [ "$(id -u)" = 0 ] || [ -n "$SUDO" ]; then
        $SUDO chroot "$ROOTFS" /usr/bin/gdk-pixbuf-query-loaders --update-cache 2>/dev/null || true
    fi
    [ -f "$LOADER_DIR/loaders.cache" ] ||
        echo "=== warning: loaders.cache not generated; xfce will abort on icons" >&2
fi

SCHEMA_DIR="$ROOTFS/usr/share/glib-2.0/schemas"
if [ -d "$SCHEMA_DIR" ] && [ ! -f "$SCHEMA_DIR/gschemas.compiled" ]; then
    if [ "$HAVE_BWRAP" = 1 ]; then
        bwrap --ro-bind "$ROOTFS" / --dev /dev \
              --bind "$SCHEMA_DIR" /usr/share/glib-2.0/schemas \
              /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas >/dev/null 2>&1 || true
    elif [ "$(id -u)" = 0 ] || [ -n "$SUDO" ]; then
        $SUDO chroot "$ROOTFS" /usr/bin/glib-compile-schemas /usr/share/glib-2.0/schemas/ >/dev/null 2>&1 || true
    fi
fi

# Anything the sudo path produced is owned by root, and this tree is rebuilt and
# pruned by the invoking user -- `make alpine-base` starts with an rm of what it
# is about to replace, so root-owned leftovers make the *next* build fail with
# "Permission denied" on files nobody meant to keep.  Hand the three triggers'
# output back before anyone else touches the tree.
if [ -n "$SUDO" ]; then
    for d in "$MIME_DIR" "$LOADER_DIR" "$SCHEMA_DIR"; do
        [ -d "$d" ] && $SUDO chown -R "$(id -u):$(id -g)" "$d" 2>/dev/null || true
    done
fi

echo "=== Alpine rootfs ready at $ROOTFS ==="
du -sh "$ROOTFS"
