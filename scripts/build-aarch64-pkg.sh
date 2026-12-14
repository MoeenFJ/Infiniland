#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="${INFINILAND_SYSROOT:-$ROOT_DIR/.sysroot-aarch64}"
PKG_DIR="$ROOT_DIR/packaging/arch"
BUILD_TMP="$ROOT_DIR/build-aarch64-pkg"

if [[ ! -d "$SYSROOT/usr/include/wlroots-0.20" ]]; then
    echo "[infiniland] Sysroot not found at $SYSROOT. Running prepare-sysroot.sh..."
    "$ROOT_DIR/scripts/prepare-sysroot.sh"
fi

mkdir -p "$BUILD_TMP"

CROSS_FILE="$BUILD_TMP/aarch64-linux-gnu.meson"
sed -e "s|@SYSROOT@|$SYSROOT|g" \
    -e "s|@ROOT_DIR@|$ROOT_DIR|g" \
    "$ROOT_DIR/cross/aarch64-linux-gnu.meson.in" > "$CROSS_FILE"

MAKEPKG_CONF="$BUILD_TMP/makepkg-aarch64.conf"
cp /etc/makepkg.conf "$MAKEPKG_CONF"
cat >> "$MAKEPKG_CONF" <<'EOF'

# Infiniland aarch64 cross-compile overrides
CARCH="aarch64"
CHOST="aarch64-unknown-linux-gnu"
CFLAGS="-march=armv8-a -O2 -pipe -fno-plt -fexceptions"
CXXFLAGS="$CFLAGS"
LDFLAGS="-Wl,-O1 -Wl,--sort-common -Wl,--as-needed -Wl,-z,relro -Wl,-z,now"
OPTIONS=(!strip docs !libtool !staticlibs emptydirs zipman purge !debug !lto)
PKGEXT='.pkg.tar.zst'
EOF

echo "[infiniland] Building aarch64 Arch package..."
rm -rf "$PKG_DIR/src" "$PKG_DIR/pkg" "$PKG_DIR/"*.pkg.tar.*

(
    cd "$PKG_DIR"
    env -u CFLAGS -u CXXFLAGS -u LDFLAGS \
        INFINILAND_SRC_DIR="$ROOT_DIR" \
        INFINILAND_MESON_CROSS="$CROSS_FILE" \
        MAKEPKG_CONF="$MAKEPKG_CONF" \
        CARCH=aarch64 \
        makepkg --config "$MAKEPKG_CONF" -f --nodeps --ignorearch
)

echo "[infiniland] Package built:"
ls -lh "$PKG_DIR/"*.pkg.tar.zst
