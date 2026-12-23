# Infiniland Roadmap & To-Do List

## Completed
- [x] Core Wayland compositor (`wlroots 0.20`, `xdg-shell`, `wlr-layer-shell-v1`, `virtual-keyboard-v1`)
- [x] 64-bit infinite 2D canvas with adaptive grid, pinch-to-zoom, 1-finger pan + inertia, and minimap HUD
- [x] Arch Linux `PKGBUILD` & portal packaging
- [x] Auto HiDPI scaling (`1.5x` GNOME-style DPI zoom on high-DPI panels), default landscape orientation for portrait panels, and HUD rotate button

## In Progress (Current Milestone)
- [x] Quick polish: async frame-queued output rotation (`Device or resource busy` fix), `primary-selection-v1`, `xdg-activation-v1`, `cursor-shape-v1`, `fractional-scale-v1`, `viewporter`, `xdg-decoration` SSD
- [x] Touch window chrome: 1-finger titlebar drag, close (`x`), fit-to-viewport, and corner resize grip
- [x] On-Screen Keyboard (OSK): `text-input-v3` <-> `input-method-v2` relay, bottom-edge swipe / HUD toggle, and smart canvas auto-pan
- [x] Built-in touch App Launcher overlay (`.desktop` scanner + touch grid)
- [x] Bottom Session & Power control panel (`Logout`, `Restart`, `Reboot`, `Shutdown` with two-tap arming guard)
- [x] Magnetic fullscreen window snap when panning/zooming a window to nearly fill the screen
- [x] 3-finger canvas zoom & pan with 2-finger multi-touch reserved for apps
- [x] Wayland touch/pointer Drag and Drop with drag icon rendering and edge auto-pan
- [x] Top status HUD (CPU, RAM, centered date/weekday/time clock, battery, hardware power-key suspend inhibit)
- [x] Focus & Unfocused modes (<60% unfocused HUD + window management, snap/double-tap focuses full window on screen)
- [x] Screen aspect-ratio default sizing for new windows + CSD titlebar removal (`xdg-decoration` + `GTK_CSD=0`)
- [x] Zoomed-out window management mode (4 large corner resize squares above titlebar, body drag, double-tap to focus)
- [x] Magnetic window-to-window edge snapping with alignment guides
- [x] Firefox/CSD geometry clipping, subsurface commit tracking, and `src_box` fix
- [x] Built-in touch On-Screen Keyboard (zero external deps, terminal nav bar + symbols + auto-pan)
- [x] GNOME-filtered App Launcher with SVG/PNG icons in a 5-column icon grid
- [x] **Stylus Support (`NVTCapacitivePen` via `wlr_tablet_v2`)**
  - Forward pressure/tilt/proximity/swapped buttons in world-to-surface coordinates + pointer fallback passthrough
  - Automatic palm rejection for touch while stylus is in proximity + hover reticle
- [x] **Spatial Islands & Bookmarks UI**
  - Top-left `+ Island` / tappable island chips + world-space island tags + minimap markers
- [x] **Infinite Whiteboard Annotations**
  - Pressure-sensitive vector ink strokes, 6-color palette, eraser, undo/clear, and minimap dots
- [x] **Persistent Canvas Layout**
  - Save/restore camera, islands, whiteboard strokes, and per-app window geometry (`$XDG_STATE_HOME/infiniland/layout.dat`)
- [x] **Android-Style Bottom Gesture Pill, Ripples, Damage Ring, & Aspect-Locked Resize**
  - Center pill swipe left/right cycles spatially ordered apps, swipe up zooms out to Unfocused mode
  - Touch/stylus ripple feedback + `wlr_damage_ring` region clipping + hysteresis aspect-ratio lock on resize

## Upcoming Features
- [ ] **Semantic Zoom (Level of Detail)**
  - Below ~35% zoom, render windows as crisp titled summary cards instead of unreadable miniature UI
- [ ] **Edge Swipes & Ergonomics**
  - Left/right thumb-zone edge swipes for quick launcher / minimap focus
  - Configurable gestures and `~/.config/infiniland/` settings + autostart
- [ ] **XWayland Support**
  - Plug `IL_VIEW_XWAYLAND` into the `il_view` abstraction for legacy X11 apps
  - Stronghold HD (Proton / DirectDraw 16-bit) freezes permanently after unfocusing to Firefox and refocusing (`0x77 != 0x74` `DDERR_WRONGMODE` on X11 `FocusOut`/refocus)
- [ ] **PipeWire Screen Capture**
  - Native fullscreen `org.freedesktop.impl.portal.ScreenCast` & `Screenshot` backend in `infiniland` streaming upright visible display frames over PipeWire + `zwlr_screencopy_v1` (verified working in `0.1.0-43`)
- [ ] **Japanese IME Support (`fcitx5` / `ibus`)**
  - Font rendering for Japanese (Noto Sans CJK JP) works via PangoCairo; add full kana→kanji composition/preedit UI bridge via `input-method-v2` / `text-input-v3`
- [x] **Lockscreen (`lockscreen.c`) & Idle Power Management**
  - Built-in touch-first lockscreen with **Directional Swipe Sequence** (`↑ ↓ ← →`), **2×2 Knock Code**, and **real Linux PAM password** (physical keyboard + built-in OSK), plus enrollment flow, 5-try lockout fallback, screen timeout (with dim preview), auto-suspend, lock grace period, `PrepareForSleep` auto-lock, Power panel `LOCK` button, and HUD Caffeine mode
- [ ] **BLE Phone Fingerprint Unlock**
  - Connect to the user's phone over Bluetooth LE as a companion authenticator and unlock Infiniland using the phone's fingerprint reader (paired with PAM fallback)
- [ ] **Canvas Background / Wallpapers**
  - Support solid/gradient themes and image wallpapers (`PNG`/`JPG`/`WebP`) with viewport-fixed, subtle parallax (`0.2x`–`0.4x`), and tiled world-space paper/blueprint modes, plus optional Unfocused/Overview dimming
- [ ] **Audio Mixer (PipeWire Native)**
  - Leverage already-linked `libpipewire-0.3` on a background thread (`pw_registry` + wake pipe) for per-app playback stream sliders, input/output device switching, mute toggles, and optional low-FPS level meters while visible
  - Expose via a compact `≡` mixer button on the Volume & Brightness widget opening a themed modal, plus an optional standalone `mixer` built-in widget
- [ ] **Additional Lightweight Animations**
  - Window open/close subtle scale (`0.94 -> 1.0`) + alpha fade
  - Smooth Focus <-> Unfocus HUD opacity transition across the `60%` threshold
  - Modal fade/slide transitions for `network_panel`, `bluetooth_panel`, and `power_panel` (matching `launcher`'s `open_anim`)
- [ ] **Widget Popover Anchoring Option**
  - Optionally anchor compact panels (`wifi`, `bluetooth`, `power_panel`) near their triggering widget when moved away from the default corner (currently centered modal overlays)
- [ ] **0.2.x Further Module Decomposition**
  - Complete splitting `render.c` (primitives/HUD/scene), `widgets.c` (`media_widget.c`), `launcher.c` (`launcher_index.c`), `lockscreen.c` (`lock_crypto.c`/`lock_pam.c`), `input.c` (`keyboard.c`/`pointer.c`), and `view.c` (`view_geometry.c`)
  - Migrate remaining 12 built-in HUD widgets to full `il_widget_desc` callbacks (`measure`, `render`, `on_tap`) and remove `g_active_hud_server`
