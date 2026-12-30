# Infiniland

> [!NOTE]
> **Proof of Concept / Prototype — 100% Written by AI**
>
> Infiniland is an experimental **proof-of-concept / prototype** Wayland compositor exploring a touch-first infinite desktop whiteboard workflow. **All source code, build scripts, packaging, and documentation in this repository were written 100% by AI**, iteratively developed and hardware-tested on an ARM64 (`aarch64`) Snapdragon SM8250 tablet running Arch Linux ARM.

A lightweight, touch-first Wayland compositor (`v0.2.0`) built in C11 on **`wlroots 0.20`** around an **infinite 2D zoomable desktop canvas**.

![Infiniland Showcase](showcase.gif)

---

## Core Concepts

- **Infinite 2D Canvas (`src/canvas/`):** Windows live in 64-bit world coordinates `(wx, wy)` on an unbounded whiteboard with adaptive grid rendering (`0.12x`–`4.0x` zoom), `1.0x` magnetic zoom detent, inertial fling physics, and `wlr_damage_ring` dirty-region tracking.
- **Focus, Unfocused & All-Windows Overview Modes:**
  - **Focus Mode** (`zoom >= 60%` or snapped/focused onto a window): Compositor chrome hides to maximize screen space, the bottom Android-style gesture pill is active, and 1–2 finger touch input goes directly to the focused app.
  - **Unfocused Mode** (`zoom < 60%` without focus snap): Window bodies become draggable, corner-fitted rounded resize grips appear, and HUD widgets, pinned dock, Spatial Islands bar, and the live minimap appear.
  - **All-Windows Overview (`src/shell/overview.c`):** Two-stage upward swipe on the Focus pill (or bottom edge when Unfocused) opens a spatially preserved Exposé-style view of every open window.
- **Modular Widget System & External C Plugins (`src/shell/widgets.c`, `IL_WIDGET_API_VERSION 2`):** All HUD components (`clock`, `cpu`, `ram`, `battery`, `caffeine`, `controls`, `wifi`, `bluetooth`, `islands`, `minimap`, `toolbar`, `dock`, `media`, `weather`, `aquarium`, `notifications`, `year_progress`) can be enabled, disabled, and repositioned on a fine grid (with half-step snapping) via empty-canvas long-press Edit Mode or Settings, plus external `.so` plugins dropped into `~/.config/infiniland/widgets/`.
- **Touch + Stylus Ergonomics:** Built directly for bare tablet touchscreens and active styluses (`wlr_tablet_v2`) with palm rejection, rather than adapting a desktop mouse-only WM.

---

## Features

### Navigation & Window Management
- **Touch Gestures:**
  - *Focus mode:* 1–2 fingers pass directly to apps; 3+ fingers anywhere pan and pinch-to-zoom the canvas.
  - *Unfocused mode:* 1 finger pans empty space or moves/resizes windows; 2+ fingers anywhere pinch-to-zoom and pan the canvas.
  - *Bottom Android gesture pill (Focus mode):* Swipe left/right to cycle spatially ordered windows; short swipe up unfocuses; tall swipe up opens All-Windows Overview.
  - *Unfocused bottom edge:* Short swipe up opens the App Launcher; tall swipe up opens All-Windows Overview.
  - *Left/right screen-edge swipes:* Swipe inward from either bezel edge to cycle windows (Focus) or **Spatial Islands** (Unfocused).
  - *Double-tap:* Double-tap a window in Unfocused mode to smoothly zoom & Focus onto it; double-tap an island banner to rename inline; double-tap empty canvas to return to `1.0x` / `(0, 0)`.
- **Smart Snapping & Dragging:**
  - Magnetic fullscreen auto-snap, window-to-window alignment guides, unified edge auto-pan for window drags and Wayland Drag-and-Drop, and hysteresis aspect-locked corner resize brackets.
  - Server-side decorations (`xdg-decoration-v1` + `GTK_CSD=0` / `QT_WAYLAND_DISABLE_WINDOWDECORATION=1` / `MOZ_GTK_TITLEBAR_DECORATION=none`) and automatic screen-aspect-ratio initial sizing.
- **Display Scaling, Rotation & Idle Inhibit:** Defaults portrait panels to landscape, applies auto HiDPI scaling (`1.5x` on high-DPI panels, configurable live), supports async frame-queued rotation, and implements **`idle-inhibit-unstable-v1`** so watching video (YouTube/Firefox/mpv/Haruna) keeps the screen awake and inhibits sleep.

### Stylus & Infinite Whiteboard (`src/input/tablet.c`, `src/canvas/notes.c`)
- Full `wlr_tablet_v2` support (`NVTCapacitivePen`) with world-to-surface mapping, swapped barrel buttons, pointer fallback, hover reticle, and automatic palm rejection.
- Stylus-only **Ink Mode** for drawing pressure-sensitive vector strokes directly on the infinite canvas; holding either barrel button switches to eraser (6-color palette, undo, clear, minimap ink dots).

### Shell, HUD, Widgets & System Integration
- **Application Launcher & Pinned Dock (`src/shell/launcher.c`):**
  - Searchable, sortable (Name / Usage / Newest), GNOME-filtered `.desktop` grid with SVG/PNG icon caching, touch inertia scrolling, safe argv execution (`g_shell_parse_argv` + detached double-fork), and centered bottom **Pinned Apps Dock**.
- **Themes, Patterns & Procedural Backgrounds (`src/render/background.c`, `src/core/config.c`):**
  - Unified theme tokens across compositor chrome and overlays (Midnight, Gruvbox Dark/Light, Paper, and more), selectable repeating canvas patterns and cached nearest-neighbor procedural infinite chunk backgrounds, SDF rounded-box shadows, and unified configurable corner rounding.
- **Live Settings App (`tools/infiniland-settings`):**
  - Standalone GTK4/libadwaita companion app editing `~/.config/infiniland/config.conf` atomically with live `inotify` reload (Appearance, Background, Canvas & Gestures, Keyboard, Launcher, Widgets, Security & Power, and **Experimental Tweaks** including force-fullscreen state for hiding internal app titlebars like Firefox).
- **MPRIS2 Media Control Widget (`src/shell/widgets.c`):**
  - Square rounded album-art card with Play/Pause/Prev/Next controls backed by a dedicated non-blocking worker thread (`500 ms` `sd-bus` timeout, `PropertiesChanged` filtering, in-process Cairo PNG decoding, off-thread `GdkPixbufLoader` fallback for JPEG/WebP).
- **Pixel Weather Widget (`src/shell/weather_widget.c`):**
  - Square resizable (`212×212` default, `120–560 px` in Edit Mode) procedural pixel-art weather card with 7 animated scenes (`coast`, `castle`, `rivendale`, `fuji`, `paris`, `san-francisco`, `da-nang`), 11 weather lighting states, interactive hour-bar scrubbing, tap-to-cycle scenes and `°C`/`°F`, and a non-blocking `curl` + pure-C JSON Open-Meteo worker thread. Configured via `~/.config/infiniland/weather.conf` (live `inotify` reload) or Settings.
- **Pixel Aquarium Widget (`src/shell/aquarium_widget.c`):**
  - Animated procedural pixel-art aquarium reacting live to time of day, MPRIS2 playback (floating musical notes), battery charging (aerator bubbles), CPU load (current sway), and idle time (nap mode). Tap the water to drop sinking fish food flakes or cycle Reef / Koi Pond / Deep Abyss scenes.
- **Notification Inbox Widget (`src/shell/notif_widget.c`):**
  - Lightweight single-threaded `org.freedesktop.Notifications` D-Bus listener via `sd-bus` keeping the latest 32 notifications with unread badge, top-3 card stack, tap-to-mark-read, swipe/close-to-dismiss, and `[CLEAR]` all (gracefully defers if another daemon owns the bus name).
- **Year / Month / Week / Day Progress Widget (`src/shell/progress_widget.c`):**
  - Interactive theme-aware progress card with a `53×7` dot matrix (Year), weekday-aligned mini calendar (Month), 7 day capsules with intra-day fill (Week), and 24-hour solar arc (Day). Tap the percentage to toggle elapsed/remaining, switch D/W/M/Y modes with milestones, persisted to `~/.config/infiniland/progress.conf`.
- **Lockscreen & Idle Power Management (`src/shell/lockscreen.c`, `src/core/system.c`):**
  - Built-in touch-first lockscreen with **Directional Swipe Sequence** (`↑↓←→`), **2×2 Knock Code** (salted stretched SHA-256 stored in `0600` `lock.secrets`), and async **Linux PAM** password authentication (physical keyboard + built-in OSK), plus screen timeout (with dim preview), lock grace period, auto-suspend, `PrepareForSleep` auto-lock, and Caffeine mode (`Off`/`On`/`30m`/`1h`/`2h`).
- **Status, Quick Controls & Hardware Keys (`src/core/system.c`):**
  - CPU %, RAM, centered date/weekday/time clock, battery % + live wattage (`+W`/`-W`), interactive Volume (`wpctl`) and Brightness (`logind` + sysfs) sliders, and physical power/volume/brightness keys with OSD.
- **Async Network, VPN & Bluetooth Panels (`src/shell/network_panel.c`, `src/shell/bluetooth_panel.c`):**
  - Non-blocking `nmcli` + `tailscale` Wi-Fi/VPN panel and `bluetoothctl` Bluetooth panel with modal scrim capture, non-blocking pipe cleanup, and inline OSK passphrase input (wiped after use).
- **Screen Recording & Portals (`src/core/screencast.c`):**
  - Built-in fullscreen `org.freedesktop.impl.portal.ScreenCast` & `Screenshot` backend streaming upright visible display frames over PipeWire + `zwlr_screencopy_v1`.
- **Built-In On-Screen Keyboard (`src/input/osk.c`, `src/input/text_input.c`):**
  - Docked or floating (draggable/resizable) touch keyboard with English + Persian layouts, large bold key labels and action symbols (`⌫`, `↵`, `⇧`, `⇪`, `⇥`), hold-to-repeat Backspace/Delete/arrows (`400 ms` delay / `45 ms` rate), centered spacebar pill with aligned `↑`/`↓` arrows, terminal nav/Fn rows, key preview popup, smart canvas auto-pan, and GNOME-style `zwp_text_input_v3` auto show/hide (`150 ms` hide debounce, manual-open protection, hardware-keyboard suppression, configurable via `osk_auto_show` in Settings).
- **Session & Power Panel (`src/shell/power_panel.c`):**
  - Two-tap timed arming guard (`LOCK`, `LOGOUT`, `RESTART`, `REBOOT`, `SHUTDOWN`).
- **Workspace Persistence (`src/core/persistence.c`):**
  - Saves and restores camera, lock state, Spatial Islands, pinned dock apps, and whiteboard ink strokes in `$XDG_STATE_HOME/infiniland/layout.dat`.

### Wayland & XWayland Support
- Core protocols: `xdg-shell`, `xdg-decoration-v1`, `wlr-layer-shell-v1`, `primary-selection-v1`, `xdg-activation-v1`, `cursor-shape-v1`, `fractional-scale-v1`, `viewporter`, `pointer-gestures-v1`, `text-input-v3`, `input-method-v2`, `virtual-keyboard-v1`, `wlr-tablet-v2`, `idle-inhibit-unstable-v1`.
- Lazy `XWayland` integration (`src/shell/xwayland.c`) using unified `il_view` handling, ICCCM focus offers, `_NET_WORKAREA`, `(0, 0)` root-aligned geometry, and world-space override-redirect menus/popups.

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
include/infiniland/    Subsystem headers (canvas, config, server, util, view, render, widgets, etc.)
src/
  main.c               CLI entrypoint (-s startup cmd, -d debug, -v version) and restart execvp
  core/                Server lifecycle, config/inotify, util, persistence, screencast, system/idle
  canvas/              Infinite camera math, bookmarks/Islands, vector whiteboard strokes
  shell/               XDG views, XWayland, layer-shell, overview, launcher/dock, widgets, lockscreen, panels
  output/              Output setup, auto-orientation/scaling, damage-ring frame loop
  render/              wlroots render-pass pipeline, backgrounds/procedural chunks, HUD, Pango font cache
  input/               Keyboard, pointer, DnD, multi-touch gestures, stylus tablet-v2, built-in OSK
tools/                 GTK4/libadwaita companion app (infiniland-settings)
protocols/             Wayland protocol XML definitions (wlr-layer-shell-unstable-v1)
packaging/arch/        Arch Linux PKGBUILD, portal config, and desktop files
tests/                 Unit tests (test_canvas, test_util)
```

---

## Dependencies & Building

### Runtime Dependencies (see `packaging/arch/PKGBUILD`)
`wlroots0.20`, `wayland`, `libinput`, `libxkbcommon`, `pixman`, `libdrm`, `mesa`, `seatd`, `systemd-libs`, `cairo`, `pango`, `glib2`, `gdk-pixbuf2`, `librsvg`, `libxcb`, `xorg-xwayland`, `xdg-desktop-portal`, `libpipewire`, `pipewire`, `wireplumber` (optional: `networkmanager`, `bluez`, `tailscale`, `foot`, `python-gobject`, `libadwaita`).

### Native Build, Package & Tests
```bash
meson setup build
meson compile -C build
meson test -C build --print-errorlogs

# Or build an Arch Linux package natively:
cd packaging/arch && makepkg -si
```

---

## Credits

- **Pixel Weather Widget (`src/shell/weather_widget.c`):** Ported and rewritten in C11 for Infiniland from [ravenZ3/pixel-weather](https://github.com/ravenZ3/pixel-weather) (MIT License, Copyright © 2026 Ramjan Khandelwal).
- **Weather data:** Provided by [Open-Meteo.com](https://open-meteo.com/) (CC BY 4.0).

## License

Released under the [MIT License](LICENSE).
