#!/bin/sh
# build-cloudfurry-rootfs.sh — make GNOS's userland be Debian's systemd+glibc.
# (GPLv2)
#
# USERLAND=CloudFurry's producer, the .deb counterpart of
# build-alpine-rootfs.sh.  Where the Alpine recipe stages musl-linked
# prebuilt binaries, this one stages Debian's own glibc-linked systemd
# stack: /lib/systemd/systemd as PID 1, journald, udevd, networkd and the
# glibc runtime they all link against.
#
# Why prebuilt .debs instead of cross-compiling systemd from source:
#   - the host IS x86_64 Debian with glibc 2.38 and x86_64-linux-gnu-gcc,
#     so a Debian amd64 binary runs here unmodified -- the same trick
#     install-alpine.sh uses for musl binaries, one libc over;
#   - systemd's build needs meson + ~40 build-deps and a configured
#     sysroot; staging prebuilt packages skips all of it and ships exactly
#     what Debian ships;
#   - the guest kernel's ABI (GNOS speaks Linux/x86-64) is what these
#     binaries were compiled against, so no rebuild changes anything.
#
# What it does NOT do (same honest list as the Alpine script):
#   - run maintainer scripts (postinst etc.): there is no guest shell to
#     run them in yet.  The triggers that matter for a booting system --
#     ldconfig's cache, the unit symlinks -- are reproduced by hand below;
#   - satisfy "pre-depends" on init-system-helpers beyond what the explicit
#     list names: the resolver follows Depends only.
#
# Usage:
#   tools/build-cloudfurry-rootfs.sh
# Env overrides:
#   DEBIAN_SUITE   (stable)      DEBIAN_ARCH   (amd64)
#   DEBIAN_MIRROR  (https://deb.debian.org/debian)
#   CF_PKGS        (extra packages on top of the systemd set)
#   GNOS_BUILD     (build/)
set -eu

SUITE=${DEBIAN_SUITE:-stable}
ARCH=${DEBIAN_ARCH:-amd64}
MIRROR=${DEBIAN_MIRROR:-https://deb.debian.org/debian}
HERE=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${GNOS_BUILD:-$HERE/build}
ROOTFS=$BUILD/cloudfurry-rootfs
CACHE=$BUILD/debcache
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# The systemd stack GNOS boots into.  Everything here is a runtime piece of
# a Debian systemd system; the resolver pulls their Depends automatically,
# so the list stays short on purpose.  util-linux supplies mount/umount/
# findmnt that systemd units shell out to; kmod supplies modprobe that
# udevd invokes; iproute2 supplies ip that networkd's scripts use.
PKGS=${CF_PKGS:-"systemd systemd-sysv libsystemd0 libpam0g libpam-modules \
                 libc6 libacl1 libapparmor1 libmount1 libseccomp2 libselinux1 \
                 libssl3t64 libcap2 libgcrypt20 libgpg-error0 liblz4-1 libzstd1 \
                 libidn2-0 libunistring5 libpcre2-8-0 libffi8 libblkid1 libuuid1 \
                 libcrypt1 libcom-err2 libkeyutils1 libkrb5support0 \
                 libk5crypto3 libgssapi-krb5-2 libldap-2.5-0 libnghttp2-14 \
                 libpsl5 librtmp1 libssh2-1 libbrotli1 libsasl2-2 libsasl2-modules-db \
                 libsystemd-shared \
                 util-linux kmod iproute2 dbus bash coreutils \
                 sed grep gawk mawk diffutils findutils tar gzip xz-utils \
                 ca-certificates openssl tzdata hostname login \
                 base-files debian-goodies"}

fetch() {                       # url, dest
    if [ ! -s "$2" ]; then
        echo "  fetch $1"
        # The mirror can drop a TLS connection mid-transfer; retry on all
        # errors, not just the transient HTTP codes curl retries by default.
        curl -fsSL --retry 5 --retry-all-errors "$1" -o "$2.part" && mv "$2.part" "$2"
    fi
}

mkdir -p "$CACHE"
echo "=== Debian $SUITE ($ARCH) systemd+glibc -> $ROOTFS ==="

# ---- 1. the package index ----------------------------------------------
# One index for main; the resolver below reads it as a flat record list.
INDEX=$CACHE/Packages-$SUITE-$ARCH
fetch "$MIRROR/dists/$SUITE/main/binary-$ARCH/Packages.gz" "$INDEX.gz"
[ -s "$INDEX" ] || zcat "$INDEX.gz" > "$INDEX"
[ -s "$INDEX" ] || { echo "build-cloudfurry-rootfs: empty package index" >&2; exit 1; }

# ---- 2. resolve the dependency tree -------------------------------------
# A tiny awk resolver over the index: parse each stanza into Package /
# Version / Depends / Filename, then BFS from the requested packages.
# Versioned depends ("libc6 (>= 2.41)") are matched on the package name
# only -- the index carries one version per package in a suite, so any
# version that satisfies the relation is the one present.  Virtual
# packages ("pre-depends on init-system-helpers") are not followed; the
# explicit list above names what is needed.
RESOLVED=$WORK/resolved
: > "$RESOLVED"
resolve() {                     # pkgname -> name<TAB>version<TAB>depends<TAB>filename
    awk -v want="$1" '
        /^Package: /        { p=$2 }
        /^Version: /        { v=$2 }
        /^Depends: /        { d=substr($0,10); sub(/ $/,"",d) }
        /^Filename: /      { f=$2;
            if (p==want) { print p"\t"v"\t"d"\t"f; exit }
        }
        /^$/ { p=""; v=""; d=""; f="" }
    ' "$INDEX"
}

queue=$WORK/queue
: > "$queue"
seen=$WORK/seen
: > "$seen"

for p in $PKGS; do echo "$p" >> "$queue"; done

while [ -s "$queue" ]; do
    p=$(head -1 "$queue"); tail -n +2 "$queue" > "$queue.next"; mv "$queue.next" "$queue"
    grep -qx "$p" "$seen" && continue
    echo "$p" >> "$seen"
    line=$(resolve "$p")
    if [ -z "$line" ]; then
        echo "  warn: '$p' not in the index, skipped" >&2
        continue
    fi
    name=$(printf '%s' "$line" | cut -f1)
    deps=$(printf '%s' "$line" | cut -f3)
    file=$(printf '%s' "$line" | cut -f4)
    printf '%s\t%s\n' "$name" "$file" >> "$RESOLVED"
    # Depends field: comma-separated, each "name (rel version)" or "name | alt".
    # Take the first alternative of each comma-group; the resolver only
    # needs *a* package that satisfies the group.
    printf '%s' "$deps" | tr ',' '\n' | while read -r d; do
        [ -n "$d" ] || continue
        # Each comma-group is "name", "name (>= ver)" or "name | alt":
        # the first whitespace-delimited token is the package name.
        dn=$(printf '%s' "$d" | awk '{print $1}')
        case "$dn" in
            ''|libc) continue ;;
        esac
        echo "$dn" >> "$queue"
    done
done

echo "  resolved $(wc -l < "$RESOLVED") packages"

# ---- 3. download and unpack ----------------------------------------------
rm -rf "$ROOTFS"
mkdir -p "$ROOTFS"
while IFS="$(printf '\t')" read -r name file; do
    [ -n "$file" ] || continue
    deb=$CACHE/$(basename "$file")
    fetch "$MIRROR/$file" "$deb"
    # dpkg-deb is the canonical unpacker; tar handles the data.tar.xz
    # member directly when it is absent (it always is on a Debian host,
    # but fall back anyway).
    if command -v dpkg-deb >/dev/null 2>&1; then
        dpkg-deb -x "$deb" "$ROOTFS"
    else
        tar -xf "$deb" -O data.tar.* 2>/dev/null | tar -xf - -C "$ROOTFS" ||
            { echo "build-cloudfurry-rootfs: cannot unpack $deb" >&2; exit 1; }
    fi
done < "$RESOLVED"

# ---- 4. the bits maintainer scripts would have done ----------------------
# ldconfig's cache: glibc's dynamic loader reads /etc/ld.so.cache to find
# libc.so.6 and friends by soname.  Without it every dynamically linked
# binary dies with "error while loading shared libraries".  The staged tree
# has no ldconfig binary of its own (it lives in libc-bin, which the resolver
# did not pull), so run the host's ldconfig against the staging tree via
# --root; the host is the same glibc family, so its cache format matches.
if ldconfig -r "$ROOTFS" 2>/dev/null; then
    :
else
    echo "=== warning: ld.so.cache not generated; dynamic binaries will not start" >&2
fi

# merged-/usr: Debian's amd64 trees carry /lib64 -> usr/lib64 and expect
# /lib, /bin, /sbin to be symlinks to their /usr counterparts.  The unpacked
# tree already has lib64; add the rest so the loader's default search paths
# (/lib, /usr/lib) and systemd's unit paths (/lib/systemd) all resolve.
for m in lib bin sbin; do
    if [ -d "$ROOTFS/usr/$m" ] && [ ! -e "$ROOTFS/$m" ]; then
        ln -sf "usr/$m" "$ROOTFS/$m"
    fi
done
# systemd's units live under /lib/systemd on Debian; with /lib -> usr/lib the
# path /lib/systemd/systemd resolves, but keep an explicit symlink too so the
# kernel's PID 1 (/sbin/init -> /lib/systemd/systemd) never misses.
mkdir -p "$ROOTFS/lib/systemd"
[ -e "$ROOTFS/lib/systemd/systemd" ] || ln -sf ../../usr/lib/systemd/systemd "$ROOTFS/lib/systemd/systemd"

# systemd-sysv's job: /sbin/init -> /lib/systemd/systemd.  The kernel's
# PID 1 is whatever /init (or /sbin/init) points at; Debian's convention
# is the symlink, so reproduce it.
mkdir -p "$ROOTFS/sbin" "$ROOTFS/bin"
ln -sf /lib/systemd/systemd "$ROOTFS/sbin/init"
ln -sf /lib/systemd/systemd "$ROOTFS/bin/init"

# The runtime dirs systemd expects at boot (tmpfs mounts over them, but
# they must exist as mount points).
for d in run proc sys dev tmp var/log var/lib var/tmp etc/systemd system.d; do
    mkdir -p "$ROOTFS/$d"
done

# A minimal /etc that systemd can boot with: hostname, os-release, and the
# machine-id systemd writes itself but reads on first boot.
mkdir -p "$ROOTFS/etc"
[ -f "$ROOTFS/etc/hostname" ] || echo cloudfurry > "$ROOTFS/etc/hostname"
if [ ! -f "$ROOTFS/etc/os-release" ]; then
    cat > "$ROOTFS/etc/os-release" <<'EOF'
NAME="CloudFurry"
VERSION="1.0 (GNOS systemd)"
ID=cloudfurry
VERSION_ID=1.0
PRETTY_NAME="CloudFurry (GNOS systemd)"
ANSI_COLOR="0;31"
HOME_URL="https://atomgit.com"
EOF
fi
# passwd/shadow: root only, matching the Alpine tree's shape.
if [ ! -f "$ROOTFS/etc/passwd" ]; then
    cat > "$ROOTFS/etc/passwd" <<'EOF'
root:x:0:0:root:/root:/bin/bash
EOF
    cat > "$ROOTFS/etc/group" <<'EOF'
root:x:0:
EOF
    : > "$ROOTFS/etc/shadow"
    chmod 600 "$ROOTFS/etc/shadow" 2>/dev/null || true
fi

echo "=== CloudFurry rootfs ready at $ROOTFS ==="