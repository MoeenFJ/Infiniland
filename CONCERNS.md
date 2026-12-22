# Infiniland — Architecture, UX & Conflict Concerns

A running audit of mismatches, gesture collisions, UX rough edges, and underlying technical risks across existing features and the new roadmap items. We will revisit and tackle these deliberately later.

---

## 1. Gesture & Input Collisions

- **Focused-mode left/right edge swipe vs. Spatial Islands & app edge gestures:**
  - Routing inward left/right bezel swipes (`<= 26px`) in Focus mode to cycle spatially ordered apps matches the bottom gesture pill, **but** removes the one-swipe way to jump directly between Spatial Islands while focused (users must unfocus first or use Overview).
  - Apps with left-edge drawers/back gestures (Firefox, PDF viewers, GTK/Android-style apps) can fight the `26px` bezel swipe zone.
- **Unfocused bottom-edge swipe up (App Launcher) vs. Pinned Dock taps & OSK:**
  - The bottom `24px` strip overlaps the bottom padding of the centered Pinned Apps Dock (`dock_y = vp_h - 60`). Slight upward jitter while tapping a pinned icon can accidentally trigger `IL_TOUCH_BOTTOM_EDGE` and open the launcher instead of the app.
  - Also, OSK can no longer be summoned via bottom-edge swipe while Unfocused (only via HUD button or inline rename / search tap).
- **Two-stage Gesture Pill swipe up vs. accidental Overview triggers:**
  - On short flicks near the threshold between Stage 1 (Unfocus) and Stage 2 (All-Windows Overview), users may overshoot into Overview unintentionally without a very clear visual detent/haptic-style threshold line.
  - While the OSK is open, the gesture pill is hidden — good — but dragging the **floating** OSK down near the bottom edge can collide with the pill / bottom-edge swipe zone.
- **Double-tap island rename vs. double-tap canvas reset & tap-to-jump:**
  - In Unfocused mode, double-tapping empty canvas resets to `(0, 0, 1.0x)` while double-tapping an island tag renames it. If island label hitboxes are too small or too close to the titlebar/window body, users may trigger canvas reset or drag a window underneath.
  - Top-bar island chips trigger *jump* on single tap and *close* on `×` — adding double-tap rename on top chips means the first tap jumps the camera away before the second tap lands unless jump is deferred slightly (~250ms) or rename uses long-press/dedicated icon on the chip.
- **Stylus vs. Touch while renaming / searching / using floating OSK:**
  - Palm rejection (`300ms` after stylus proximity) can swallow quick finger taps on the OSK or search bar right after writing on the whiteboard with the pen.
  - Stylus tip-down inside Overview or floating OSK drag bar needs explicit routing consistent with touch/pointer.
- **3-finger Focus pinch vs. 2-finger Unfocused pinch:**
  - Users sometimes forget whether they are slightly above or below the `60%` threshold (now configurable in Settings), especially when `snap_focused` keeps Focus mode active below `60%`. A subtle persistent visual indicator or smoother transition helps.

---

## 2. UX & Visual Polish Gaps

- **Inconsistent UI toolkits (compositor C panels vs. standalone GTK4 Settings app):**
  - Network, Bluetooth, Power, Launcher, and OSK are drawn directly inside the compositor, while `infiniland-settings` is a standalone GTK4/Adwaita window. This gives great growth potential for Settings, **but** creates two slightly different visual styles until colors/fonts sync cleanly through `config.conf` (and later migrating Network/BT/Audio into Settings tabs or unifying theme CSS).
- **Overview / Exposé compaction edge cases:**
  - With **1 window**, Overview just centers it slightly shrunk (should feel deliberate, maybe with an action label).
  - With **many windows (8–15+)** spread very far apart or of wildly different aspect ratios (e.g., tall phone-shaped window vs. wide terminal), radial/spring compaction keeps relative order well, **but** extreme size ratios can make small windows hard to read unless a minimum/maximum scale normalization is applied.
  - Minimized XWayland placeholder cards should render cleanly inside Overview with a clear "Minimized" badge.
- **Launcher sorting & usage tracking:**
  - `"Usage"` sort depends on launching via the launcher/dock; apps launched from `Super+Return` or terminal won't increment launch count unless tracked from `il_view` map events as well.
  - `"Newest"` uses `.desktop` file `mtime`, which changes on package updates (not just first install) — worth labeling or explaining clearly.
- **Centered Pinned Dock on narrow / portrait screens:**
  - On `1200px`-wide portrait mode (`left_lim = 354`, `right_lim = vp_w - 196 = 1004`), true screen center (`600`) leaves less room between the left HUD (`354`) and right minimap (`1004`) if all 8 pinned apps are present — slot size/gap needs dynamic shrinking or fewer visible buttons so icons never overlap the HUD or minimap.
- **Inline text input (island rename / launcher search) & Persian RTL:**
  - PangoCairo **renders** Persian RTL cursive cleanly, **but** cursor movement (Left/Right arrows), Backspace, and mixed Persian+English (`BiDi`) selection inside our custom lightweight text inputs are naive byte/codepoint operations rather than full `PangoLayout` cursor navigation.

---

## 3. Technical & Underlying Concerns

- **PangoCairo texture cache memory & frame cost:**
  - Rendering dynamic strings every second (clock, CPU/RAM/wattage, moving world-space zoom labels) creates many unique cache keys if not bounded cleanly. Needs a fixed-capacity LRU eviction policy and periodic cleanup so GPU texture memory never grows unboundedly.
  - Notice `render_views` scales `font_px` smoothly with `canvas->zoom` — quantizing font size buckets (e.g., rounding to `0.5px`–`1px` steps) prevents cache thrashing during pinch-zoom gestures!
- **Direct UTF-8 typing via OSK into apps that ignore `text-input-v3`:**
  - Native GTK4/Qt/Firefox/foot usually support `text-input-v3` (`commit_string`), **but** XWayland apps (Steam, older X11 tools) and some SDL/Electron configs do **not**. For those, emitting Unicode keysyms (`XKB_KEY_Uxxxx`) via a dynamically compiled XKB keymap or virtual keyboard fallback is needed so Persian OSK input works universally.
- **Config file + live reload race / validation:**
  - `infiniland-settings` writes `~/.config/infiniland/config.conf` atomically (write temp + rename); `inotify` on the file itself can lose its watch across `rename()`. Watch the **parent directory** (`~/.config/infiniland/`) and match filename instead, and clamp all numeric values (thresholds, scales, opacities, colors) so a bad edit can never lock the user out of touch gestures or divide by zero.
- **OSK `text-input` auto-pan vs. floating OSK:**
  - `apply_osk_auto_pan` in `src/input/text_input.c` currently assumes the OSK is always docked full-width at `vp_h - height`. With a draggable/floating OSK, auto-pan must test real 2D box intersection between the OSK rectangle and the focused window's cursor/bottom edge, and avoid saving stale `saved_cam_y` when dragged manually.
- **Known XWayland / Wine edge case (`Stronghold HD`):**
  - Unfocusing fullscreen DirectDraw 16-bit Proton games to another XWayland window (or even Wayland in `0.1.0-41` testing) still hits Wine's `0x77 != 0x74` `DDERR_WRONGMODE` bug on refocus. Needs dedicated investigation (likely spoofing/maintaining X11 mode or preventing `FocusOut` / `WM_STATE=IconicState` roundtrip).
- **PipeWire Screencast resolution/CPU:**
  - Current native screencast does GPU rotate+scale → CPU `wlr_texture_read_pixels` → `MemFd` `memcpy` (~30 fps at `1920x1200`). Works solidly today, **but** long recordings at 60 fps or on battery could benefit later from linear DMA-BUF zero-copy once Freedreno modifiers are validated.
- **Restart & cleanup reliability:**
  - Infiniland runs `system()`/`fork()` for `xdg-desktop-portal` restart on startup and `nmcli`/`busctl` workers in background threads/pipes. Auditing `exec` fd leak flags (`O_CLOEXEC`) and ensuring `il_screencast_fini` / `il_launcher_fini` / font cache cleanup run cleanly on `Restart` avoids orphaned sockets or stale D-Bus names.
- **Single-file growth:**
  - `src/render/render.c` (~1,600 lines), `src/input/input.c` (~1,245 lines), and `src/shell/launcher.c` (~1,028 lines) are getting dense. Adding Overview, OSK v2, and Launcher v2 is a good excuse to keep new logic in focused modules (`src/core/config.c`, `src/shell/overview.c`, etc.) rather than bloating `render.c` further.
