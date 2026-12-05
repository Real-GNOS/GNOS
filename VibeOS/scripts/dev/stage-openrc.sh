#!/usr/bin/env bash
# Stage OpenRC binaries for VibeOS (no OpenRC source patches).
# Downloads Alpine musl packages, extracts them, and prepares a root layout
# that can be copied into the VibeOS boot image for direct execution.
set -euo pipefail

ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine/v3.20/main/x86_64}"
OUT_DIR="${1:-build/artifacts/openrc_root}"
TMP_DIR="$(mktemp -d)"
cleanup() { rm -rf "$TMP_DIR"; }
trap cleanup EXIT

PKGS=(
  openrc-0.54-r1.apk
  libcap2-2.78-r0.apk
  musl-1.2.5-r4.apk
)

mkdir -p "$OUT_DIR" "$TMP_DIR/apks" "$TMP_DIR/extract"

echo "[openrc] downloading packages (no patch)..."
for pkg in "${PKGS[@]}"; do
  echo "  - $pkg"
  curl -fsSL "$ALPINE_MIRROR/$pkg" -o "$TMP_DIR/apks/$pkg"
done

echo "[openrc] extracting..."
for pkg in "${PKGS[@]}"; do
  tar -xzf "$TMP_DIR/apks/$pkg" -C "$TMP_DIR/extract" 2>/dev/null || tar -xf "$TMP_DIR/apks/$pkg" -C "$TMP_DIR/extract"
done

echo "[openrc] staging into $OUT_DIR"
mkdir -p "$OUT_DIR"/{sbin,bin,lib,lib/rc/bin,usr/lib,etc/openrc,etc/init.d,etc/conf.d,run}
cp -a "$TMP_DIR/extract/sbin/." "$OUT_DIR/sbin/" 2>/dev/null || true
cp -a "$TMP_DIR/extract/bin/." "$OUT_DIR/bin/" 2>/dev/null || true
cp -a "$TMP_DIR/extract/lib/." "$OUT_DIR/lib/" 2>/dev/null || true
cp -a "$TMP_DIR/extract/usr/lib/." "$OUT_DIR/usr/lib/" 2>/dev/null || true
cp -a "$TMP_DIR/extract/etc/." "$OUT_DIR/etc/" 2>/dev/null || true

# Convenience flat copies for direct run from VibeOS boot volume (FAT/EFI root).
mkdir -p "$OUT_DIR/EFI_BOOT"
for f in "$OUT_DIR"/sbin/* "$OUT_DIR"/bin/*; do
  [ -f "$f" ] || continue
  base=$(basename "$f")
  cp -f "$f" "$OUT_DIR/EFI_BOOT/${base^^}.ELF" 2>/dev/null || cp -f "$f" "$OUT_DIR/EFI_BOOT/${base}.ELF"
done

cat > "$OUT_DIR/README.txt" <<'TXT'
OpenRC staged for VibeOS (no source patches).
Source: Alpine Linux musl packages (openrc/libcap2/musl).

Direct run (from VibeOS shell, when files are on boot volume):
  /EFI/BOOT/OPENRC-INIT.ELF
  /EFI/BOOT/RC-STATUS.ELF

Full root layout is in this directory (sbin/bin/lib/etc...).
For dynamic binaries, VibeOS must resolve /lib/ld-musl-x86_64.so.1 and libs.
TXT

echo "[openrc] done."
echo "[openrc] key binaries:"
ls -1 "$OUT_DIR/sbin" "$OUT_DIR/bin" 2>/dev/null || true
