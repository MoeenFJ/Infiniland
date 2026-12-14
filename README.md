# Infiniland

A lightweight, touch-first Wayland compositor built around an **infinite 2D desktop canvas**.

## Design Goals
- **Touch-first navigation:** Multi-touch pan & pinch-to-zoom with inertial physics, single-finger canvas drag on empty space, and multi-finger window manipulation.
- **Infinite 2D desktop:** 64-bit world-space coordinates (`wx, wy`) with adaptive grid rendering, spatial bookmarks ("Islands"), and a live minimap HUD.
- **Lightweight:** Built in C with `wlroots 0.20`, damage/dirty-driven frame scheduling for low idle power draw on ARM64 tablets (e.g., Snapdragon SM8250), and minimal dependencies.
- **Modular architecture:** Wayland-native core (`xdg-shell`, `layer-shell`, `text-input-v3` / virtual keyboard) structured so stylus (`tablet-v2`) and `XWayland` support plug in cleanly.

## Project Layout
```text
include/infiniland/   Public internal module headers (server, canvas, view, output, render, input, shell)
src/                  Modular C implementation split by subsystem
protocols/            Wayland protocol XML definitions (layer-shell, etc.)
cross/                Meson cross-compilation files (aarch64)
packaging/arch/       Arch Linux PKGBUILD and Wayland session desktop entry
scripts/              Sysroot preparation and aarch64 cross-build helpers
tests/                Unit tests for canvas math and touch gesture logic
```

## Building & Packaging (`aarch64` Arch Package)
```bash
# 1. Prepare local aarch64 sysroot (from tablet or Arch Linux ARM packages)
./scripts/prepare-sysroot.sh

# 2. Cross-compile for aarch64 and generate Arch package (.pkg.tar.zst)
./scripts/build-aarch64-pkg.sh
```
