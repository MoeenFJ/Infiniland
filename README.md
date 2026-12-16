# Infiniland

> [!NOTE]
> **Proof of Concept / Prototype — 100% Written by AI**
>
> Infiniland is an experimental **proof-of-concept / prototype** Wayland compositor exploring a touch-first infinite desktop whiteboard workflow. **All source code, build scripts, packaging, and documentation in this repository were written 100% by AI**, iteratively developed and hardware-tested on an ARM64 (`aarch64`) Snapdragon SM8250 tablet running Arch Linux ARM.

A lightweight, touch-first Wayland compositor built in C11 on **`wlroots 0.20`** around an **infinite 2D zoomable desktop canvas**.

![Infiniland Showcase](showcase.gif)

---

## Core Concepts

- **Infinite 2D Canvas (`src/canvas/`):** Windows live in 64-bit world coordinates `(wx, wy)` on an unbounded whiteboard with adaptive grid rendering (`0.12x`–`4.0x` zoom), `1.0x` magnetic zoom detent, inertial fling physics, and `wlr_damage_ring` dirty-region tracking.
- **Focus vs. Unfocused Modes:**
  - **Focus Mode** (`zoom >= 60%` or snapped/focused onto a window): Compositor chrome hides to maximize screen space, the bottom Android-style gesture pill is active, and 1–2 finger touch input goes directly to the focused app.
  - **Unfocused Mode** (`zoom < 60%` without focus snap): Window bodies become draggable, enlarged corner resize grips appear above titlebars, and HUD controls, status widgets, pinned dock, Spatial Islands bar, and the live minimap appear.
- **Touch + Stylus Ergonomics:** Built directly for bare tablet touchscreens and active styluses (`wlr_tablet_v2`) with palm rejection, rather than adapting a desktop mouse-only WM.

---

## Features

### Navigation & Window Management
- **Touch Gestures:**
  - *Focus mode:* 1–2 fingers are passed directly to apps (2-finger native app scrolling/pinch); 3+ fingers anywhere pan and pinch-to-zoom the canvas.
  - *Unfocused mode:* 1 finger pans empty space or moves/resizes windows; 2+ fingers anywhere pinch-to-zoom and pan the canvas.
  - *Bottom Android gesture pill (Focus mode only):* Swipe left/right to cycle spatially ordered windows; swipe up to zoom out into Unfocused mode.
  - *Left/right screen-edge swipes:* Swipe inward from either bezel edge (`<= 26px`) to cycle through saved **Spatial Islands** (`il_canvas_cycle_bookmark`).
  - *Double-tap:* Double-tap a window in Unfocused mode to smoothly zoom & Focus onto it; double-tap empty canvas to return to `1.0x` / `(0, 0)`.
- **Smart Snapping & Dragging:**
  - Magnetic fullscreen auto-snap when panning/zooming a window to nearly fill the viewport.
  - Magnetic window-to-window edge/corner alignment snapping with visual snap guides.
  - Unified edge auto-pan (`il_input_edge_pan_step`) when dragging windows or active Wayland Drag-and-Drop payloads within `56px` of viewport edges.
  - Corner resize grips with hysteresis aspect-ratio lock (`56px` break / `14px` re-lock).
  - Server-side decorations (`xdg-decoration-v1` + `GTK_CSD=0` / `QT_WAYLAND_DISABLE_WINDOWDECORATION=1` / `MOZ_GTK_TITLEBAR_DECORATION=none`) and automatic screen-aspect-ratio initial sizing.
- **Display Scaling & Rotation:** Defaults portrait panels (`height > width`) to landscape (`270°` / `90°`), applies `1.5x` HiDPI scaling on high-DPI displays (`fractional-scale-v1` + `wp_viewporter`), and provides an async frame-queued rotation toggle.

### Stylus & Infinite Whiteboard (`src/input/tablet.c`, `src/canvas/notes.c`)
- Full `wlr_tablet_v2` support (`NVTCapacitivePen`) with world-to-surface coordinate mapping, swapped barrel buttons (`BTN_STYLUS` / `BTN_STYLUS2`), pointer fallback for apps without tablet-v2, hover reticle, and automatic `300ms` touch palm rejection.
- Stylus-only **Ink Mode** for drawing pressure-sensitive vector strokes and erasing directly on the infinite canvas (6-color palette, eraser toggle, undo, clear, minimap ink dots), leaving fingers free for canvas pan/zoom and UI interaction.

### Shell, HUD & System Integration
- **Application Launcher & Pinned Dock (`src/shell/launcher.c`):**
  - Caches GNOME-filtered `.desktop` entries and rasterized SVG/PNG textures (`cairo` + `librsvg`) cleanly across opens, preloads visible icons upfront and streams off-screen icons per frame, and renders clipped rows with touch inertia scrolling.
  - Centered bottom **Pinned Apps Dock** displaying up to 8 pinned apps with active-window indicator underlines. Pin/unpin any app via the tile corner badge, long-press (`>= 450ms`), or right-click.
- **Status & Quick Controls (`src/core/system.c`, `src/render/render.c`):**
  - Top bar: CPU usage %, RAM usage, centered date/weekday/time clock, and Battery % with live charge/discharge wattage (`+W` / `-W` from `/sys/class/power_supply`).
  - Top-right quick sliders: interactive touch/pointer/stylus **Volume** (`wpctl`) and **Backlight Brightness** (`systemd-logind` `SetBrightness` D-Bus + sysfs fallback) sliders with speaker mute toggle.
  - **Physical Hardware Keys:** Intercepts hardware `KEY_POWER` (suspend via `logind` with `handle-power-key` inhibit) plus `KEY_VOLUMEUP`, `KEY_VOLUMEDOWN`, `KEY_MUTE`, `KEY_BRIGHTNESSUP`, `KEY_BRIGHTNESSDOWN` with key-repeat and timed top OSD pill (`render_osd_hud`).
- **Async Network, VPN & Bluetooth Panels (`src/shell/network_panel.c`, `src/shell/bluetooth_panel.c`):**
  - Non-blocking `nmcli` + `tailscale` worker wired into the Wayland event loop via pipes (`wl_event_loop_add_fd`), supporting Wi-Fi radio toggle, scan, saved/open one-tap connect/disconnect, inline passphrase prompt driven by the built-in OSK or hardware keyboard, plus NetworkManager VPN/WireGuard and `Tailscale` toggles.
  - Non-blocking Bluetooth panel (`busctl` over `org.bluez`) with adapter power toggle, nearby device discovery scan, one-tap pair/trust/connect/disconnect, and forget/remove actions.
- **PipeWire Screen Recording & Portals (`src/core/server.c`, `packaging/arch/infiniland-portals.conf`):**
  - Exposes `wlr_screencopy_v1`, `wlr_export_dmabuf_v1`, `ext_image_copy_capture_v1`, and `ext_output_image_capture_source_v1` along with software cursor compositing (`wlr_output_add_software_cursors_to_render_pass`) and `xdg-desktop-portal-wlr` integration for OBS Studio, `wf-recorder`, and `grim`.
- **Built-In On-Screen Keyboard (`src/input/osk.c`, `src/input/text_input.c`):**
  - Integrated touch keyboard with terminal navigation keys, symbols view, `text-input-v3` / `input-method-v2` visibility relay, smart canvas auto-pan to keep active windows above the keyboard, and bottom-edge swipe-up toggle.
- **Session & Power Panel (`src/shell/power_panel.c`):**
  - Two-tap timed arming guard (`LOGOUT`, `RESTART`, `REBOOT`, `SHUTDOWN`).
- **Workspace Persistence (`src/core/persistence.c`):**
  - Saves and restores camera coordinates/zoom, lock state, Spatial Islands, pinned dock apps, and whiteboard ink strokes in `$XDG_STATE_HOME/infiniland/layout.dat`.

### Wayland & XWayland Support
- Core Wayland protocols: `xdg-shell`, `xdg-decoration-v1`, `wlr-layer-shell-v1`, `primary-selection-v1`, `xdg-activation-v1`, `cursor-shape-v1`, `fractional-scale-v1`, `viewporter`, `pointer-gestures-v1`, `text-input-v3`, `input-method-v2`, `virtual-keyboard-v1`, `wlr-tablet-v2`.
- Lazy `XWayland` integration (`src/shell/xwayland.c`) using unified `il_view` handling, ICCCM focus offers, `_NET_WORKAREA`, `(0, 0)` root-aligned geometry, and world-space override-redirect menu/popup mapping.

---

## Keyboard Shortcuts (`Super` = `Logo`)

| Shortcut | Action |
| :--- | :--- |
| `Super + Return` | Launch `foot` |
| `Super + Space` / `Super + D` | Toggle App Launcher |
| `Super + K` | Toggle On-Screen Keyboard |
| `Super + P` | Toggle Power & Session Panel |
| `Super + Q` | Close focused window |
| `Super + 0` | Fly camera back to origin `(0, 0, 1.0x)` |
| `Super + L` | Lock/unlock canvas pan & zoom |
| `Super + R` | Rotate primary output clockwise |
| `Super + +` / `Super + -` | Zoom canvas in / out |
| `Super + Esc` | Terminate compositor |
| `Left-drag empty canvas` / `Middle-drag` | Pan canvas (mouse) |
| `Scroll` (empty canvas or `Ctrl`/`Super` + scroll) | Zoom canvas at cursor |

---

## Project Layout

```text
include/infiniland/    Internal subsystem headers (canvas, server, view, render, input, launcher, etc.)
src/
  main.c               CLI entrypoint (-s startup cmd, -d debug, -v version) and restart execvp
  core/                Server lifecycle, persistence, system stats/power/audio/backlight
  canvas/              Infinite camera math, bookmarks/Islands, vector whiteboard strokes
  shell/               XDG views, XWayland, layer-shell, app launcher/dock, network/BT/power panels
  output/              Output setup, auto-orientation/1.5x scaling, damage-ring frame loop
  render/              wlroots render-pass compositor pipeline, HUD widgets, bitmap font
  input/               Keyboard, pointer, DnD, multi-touch gestures, stylus tablet-v2, built-in OSK
protocols/             Wayland protocol XML definitions (wlr-layer-shell-unstable-v1)
packaging/arch/        Arch Linux PKGBUILD, portal config, and Wayland session desktop file
tests/                 Unit tests for canvas math, Islands, focus/unfocused logic, and ink strokes
```

---

## Dependencies & Building

### Runtime Dependencies (see `packaging/arch/PKGBUILD`)
`wlroots0.20`, `wayland`, `libinput`, `libxkbcommon`, `pixman`, `libdrm`, `mesa`, `seatd`, `systemd-libs`, `cairo`, `librsvg`, `xorg-xwayland`, `xdg-desktop-portal`, `xdg-desktop-portal-wlr`, `pipewire`, `wireplumber` (plus optional CLI integrations: `networkmanager` (`nmcli`), `bluez`, `tailscale`, `foot`).

### Native Build, Package & Tests
```bash
meson setup build
meson compile -C build
meson test -C build --print-errorlogs

# Or build an Arch Linux package natively:
cd packaging/arch && makepkg -si
```

---

## License

Released under the [MIT License](LICENSE).
