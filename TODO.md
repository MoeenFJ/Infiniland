# Infiniland Roadmap & To-Do List

## Completed
- [x] Core Wayland compositor (`wlroots 0.20`, `xdg-shell`, `wlr-layer-shell-v1`, `virtual-keyboard-v1`)
- [x] 64-bit infinite 2D canvas with adaptive grid, pinch-to-zoom, 1-finger pan + inertia, and minimap HUD
- [x] `aarch64` cross-compilation pipeline and Arch Linux `PKGBUILD`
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

## Upcoming Features
- [ ] **Spatial Islands & Bookmarks UI**
  - Surface `il_canvas` bookmarks as tappable chips in a collapsible drawer / radial switcher
  - Overview zoom-out mode showing named islands
- [ ] **Semantic Zoom (Level of Detail)**
  - Below ~35% zoom, render windows as crisp titled summary cards instead of unreadable miniature UI
- [ ] **Infinite Whiteboard Annotations**
  - Lightweight vector ink strokes, arrows, and sticky notes directly on the infinite canvas
- [ ] **Edge Swipes & Ergonomics**
  - Left/right thumb-zone edge swipes for quick launcher / minimap focus
  - Configurable gestures and `~/.config/infiniland/` settings + autostart
- [ ] **Persistent Canvas Layout**
  - Save and restore window world coordinates, islands, and camera position across sessions
- [ ] **XWayland Support**
  - Plug `IL_VIEW_XWAYLAND` into the `il_view` abstraction for legacy X11 apps
