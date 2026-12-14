#!/usr/bin/env bash
set -euo pipefail

# Populates a local aarch64 sysroot from the target Arch Linux ARM device
# (default: moeen@weiss.local) with only the headers, pkg-config metadata,
# protocol XMLs, and shared libraries needed to cross-compile Infiniland.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="${INFINILAND_SYSROOT:-$ROOT_DIR/.sysroot-aarch64}"
TARGET_HOST="${INFINILAND_TARGET_HOST:-moeen@weiss.local}"

PKGS=(
    glibc
    linux-api-headers
    gcc-libs
    libstdc++
    libgcc
    wlroots0.20
    wayland
    wayland-protocols
    libxkbcommon
    libinput
    pixman
    libdrm
    mesa
    libglvnd
    seatd
    systemd-libs
    libdisplay-info
    libliftoff
    lcms2
    vulkan-icd-loader
    libxcb
    xcb-util-errors
    xcb-util-renderutil
    xcb-util-wm
    libxau
    libxdmcp
    xorgproto
    vulkan-headers
    libffi
    mtdev
    libevdev
    libwacom
    libgudev
    glib2
    pcre2
    expat
    zlib
    zstd
    xz
    lua
    cairo
    librsvg
    gdk-pixbuf2
    libpng
    pango
    harfbuzz
    freetype2
    fontconfig
    fribidi
    graphite
    brotli
    bzip2
    dav1d
    glycin
    icu
    libdatrie
    libseccomp
    libsysprof-capture
    libthai
    libx11
    libxext
    libxft
    libxml2
    libxrender
    util-linux-libs
    shared-mime-info
)

echo "[infiniland] Preparing aarch64 sysroot at: $SYSROOT"
mkdir -p "$SYSROOT"

echo "[infiniland] Syncing package files from $TARGET_HOST..."
ssh "$TARGET_HOST" "pacman -Qlq ${PKGS[*]} 2>/dev/null \
    | grep -E '^/usr/(include|lib|share/wayland-protocols|share/pkgconfig)(/|$)' \
    | sort -u \
    | tar -C / --no-recursion -cf - -T -" \
    | tar -C "$SYSROOT" -xf -

# Arch Linux merges /lib -> usr/lib; ensure loader and sysroot relative symlinks exist
ln -sfn usr/lib "$SYSROOT/lib"

echo "[infiniland] Sysroot ready ($(du -sh "$SYSROOT" | cut -f1))."
