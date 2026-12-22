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
  - `src/render/render.c` (2,445 lines), `src/shell/widgets.c` (1,518 lines), `src/shell/launcher.c` (1,483 lines), `src/input/input.c` (1,402 lines), `src/shell/lockscreen.c` (1,329 lines), `src/shell/view.c` (1,178 lines), and `src/input/touch.c` (1,170 lines) are dense and mix concerns (see Section 4E for clean `0.2.0` split points).

---

## 4. Full-System Audit for `0.2.0` Refactorization

Comprehensive read-only audit conducted across all `~23.2k` lines of C plus `tools/infiniland-settings`, `meson.build`, and `packaging/arch/PKGBUILD`.

### 4A. Confirmed Bugs & Freeze Risks (Safe to Fix in `0.2.0`)

**Input & Modal Routing:**
- `src/input/input.c:920-923` — `on_cursor_axis()` removes and NULLs `input->widget_lp_timer` during mouse wheel zoom, permanently killing touch long-press Widget Edit Mode afterward.
- `src/input/input.c:896-934` — `on_cursor_axis()` only checks `network_panel`, `bluetooth_panel`, and `launcher`; it ignores `lockscreen.locked`, `overview.active`, `power_panel.open`, `osk.open`, and `widgets.edit_mode` (wheel-scrolling while locked zooms the canvas and forwards events to focused apps).
- `src/input/input.c:697-735` — In `on_cursor_button()` release, `if (server->widgets.edit_mode)` returns before checking `input->cursor_mode != IL_CURSOR_PASSTHROUGH`, potentially stranding an active move/resize/pan/slider grab.
- `src/input/touch.c:258-296, 597-635, 811-849, 860-898` — Copy-pasted "double-tap island banner" block (with separate function-local `static` tap timestamps) runs inside `handle_client_touch_motion()`, `il_touch_on_down()`, `IL_TOUCH_VIEW_MOVE`, and `IL_TOUCH_VIEW_RESIZE`; dragging over an island banner can drop the active interaction and trigger inline rename.
- `src/input/touch.c:404-408` — 2-finger pinch exclusion only checks `OSK`, `LAUNCHER`, `POWER_PANEL`; omits `NET_PANEL`, `BT_PANEL`, `HUD_SLIDER`, `MINIMAP`, `GESTURE_PILL`, `SIDE_EDGE`, `BOTTOM_EDGE`.
- `src/input/touch.c:1139-1161` — `il_touch_on_cancel()` does not disarm `widget_lp_armed` or cancel `widget_lp_timer`.
- `src/shell/osk.c:463-486` — `emit_utf8_text()` (`OSK_KEY_UTF8`, e.g., Persian keys) never checks `server->lockscreen.locked` (unlike `OSK_KEY_CHAR` at `:581`); `:484` also falls back to `KEY_SPACE` for unknown single-byte ASCII chars.
- `src/shell/view.c:934-959`, `src/shell/xwayland.c:613-638` — Client-initiated `request_resize` handlers set `input->resize_edges` without resetting `resize_corner`, `grab_aspect`, `pin_right`, or `pin_bottom` (reuses stale state in `input.c:526-568`).
- `src/shell/view.c:437-443` — `il_view_snap_magnetic()` omits checks for `overview.active`, `lockscreen.locked`, `widgets.edit_mode`, and `osk.open`.
- `src/shell/view.c:892`, `src/shell/xwayland.c:718` — `on_xdg_toplevel_destroy()` doesn't call `il_view_clear_focus_refs(view)` (only unmap does); same gap in XWayland if `!view->mapped`.

**Main-Thread Blocking / Freeze Risks:**
- `src/core/system.c:277,283` — Synchronous `popen("wpctl get-volume ...")` on the main thread during init (`:586`), every 4 s (`:477`), and on volume key presses (`:849`); `spawn_audio_cmd()` (`:738`) also calls blocking `waitpid(pid, NULL, 0)`.
- `src/core/system.c:327,549,600,682,762` — Five synchronous `sd_bus_call_method()` calls on the main thread with **no timeout cap** (25 s default): idle/sleep `Inhibit`, power-key `Inhibit`, `GetSessionByPID`, `Suspend`, `SetBrightness`.
- `src/shell/lockscreen.c:1205` — `getpwuid(getuid())` called inside `il_lockscreen_render()` on **every frame** (NSS/LDAP stall risk + data race with `getpwuid()` in `pam_worker_thread` at `:414`).
- `src/shell/network_panel.c:273,284-287`, `src/shell/bluetooth_panel.c:207,218-221` — `cleanup_worker()` calls blocking `waitpid(pid, NULL, 0)` on main thread (bad when cancelling BT scan running `sleep 4`); `on_worker_pipe()` breaks without draining/closing when `read_buf` is full, causing an infinite `WL_EVENT_READABLE` spin.
- `src/shell/launcher.c:118-254, 293-312, 344-364, 395-411` — Full synchronous `.desktop` scan, SVG/PNG decoding (`rsvg`/`cairo`), and up to 290 `access()` syscalls per missing icon on the main thread.
- `src/core/server.c:270` — Synchronous `waitpid(p, NULL, 0)` during startup.
- `src/core/screencast.c:154,178,194,204,649,691,702,870,888` — Sync `sd_bus_request_name()`/`sd_bus_flush()`, `wlr_texture_read_pixels()` (~30 fps), and `cairo_surface_write_to_png()` on main thread; also `finish_pending_screenshot_error()` (`:202-207`) calls `sd_bus_flush(sc->bus)` without checking `sc->bus != NULL`.

**Lifecycle, FD Leaks, Config, Security & Truncation:**
- `src/core/system.c:341,563` — `dup(fd)` instead of `fcntl(fd, F_DUPFD_CLOEXEC, 0)` leaks logind `idle:sleep` and `handle-power-key` inhibitor fds into child processes.
- `src/shell/lockscreen.c:195,254,302` — Missing `O_CLOEXEC` / `"e"` mode on `/dev/urandom`, secret read, and temp write.
- `src/shell/lockscreen.c:400-440, 496-500, 589-612` — Detached `pam_worker_thread` calls `dlclose("libpam.so.0")` (glibc/NSS hazard) and holds raw `job->pipe_w` fd after `il_lockscreen_fini()` may have closed it.
- `src/shell/widgets.c:1229-1232` — `dlclose()` on external plugin `.so` handles during `il_widgets_fini()` can crash if a plugin leaves background state/threads.
- **No `SIGCHLD` reaper / double-fork** in `src/input/input.c:46`, `src/core/server.c:281`, `src/core/system.c:698`, `src/shell/power_panel.c:122`, `src/shell/launcher.c:900` (leaves zombie processes).
- `src/input/input.c:1354-1402` — `il_input_fini()` does not destroy remaining nodes in `keyboards`/`tablets`; `text_input.c` has no `il_text_input_fini()`.
- `src/core/config.c:24-29, 451-454` — `clampd(NaN, lo, hi)` returns `NaN` (bypasses clamping for all float config fields); `osk_x`/`osk_y` use raw `atof()` with no bounds or `isfinite()` check.
- `src/core/config.c:402` vs `tools/infiniland-settings:672` — Settings offers `output_scale` `0.25..0.75`, while `config.c` silently snaps anything `> 0.05` up to `1.0`.
- `src/core/system.c:384, 582` — `il_system_init()` copies `caffeine_mode` without starting the inhibitor/timer; `il_system_cycle_caffeine()` uses `% 4`, making mode `4` (120m) unreachable.
- `src/shell/lockscreen.c:622-663, 848-852` — `il_lockscreen_lock()` doesn't exit `widgets.edit_mode`, clear active drags/grabs, or stop `hw_key_repeat_timer`; pressing any key during touch-code enrollment silently aborts enrollment.
- `src/shell/network_panel.c:465` — `il_network_panel_scroll()` only checks X against `vpn_box`, ignoring Y; in stacked portrait layout, scrolling anywhere only scrolls VPNs.
- `src/shell/widgets.c:1043` — `il_widgets_save_config()` formats `%.0f,%.0f`, silently truncating `.5` half-step positions on save/reload (and `:1054` omits `unlink(tmp)` on `rename()` failure).
- `src/shell/widgets.c:1479` — Edit-mode grid rendering clamps `fmax(8.0, widget_grid_px)` while snapping (`:1272, :1405`) and Settings (`:982`) allow down to `4.0`.
- **Security & Secret Hygiene:**
  - `src/shell/launcher.c:904-907` — `.desktop` `Exec=` passed straight to `execl("/bin/sh", "-c", ...)` (and `foot -e %s`).
  - `src/shell/network_panel.c:353, 495-500` — Wi-Fi passphrase passed on `nmcli` CLI (visible in `/proc/<pid>/cmdline`); `pass[64]` stack copy never wiped and buffer only cleared with `password[0] = '\0'`.
  - `src/shell/bluetooth_panel.c:299-310` — `IL_ARG1` D-Bus object path not validated against `/org/bluez/hci[0-9]+/dev_[0-9A-Fa-f_]+$`.
  - `src/core/screencast.c:167-173` — Predictable `/tmp/infiniland-screenshot-<pid>-<seq>.png` fallback when `XDG_RUNTIME_DIR` is unset.
  - `src/shell/lockscreen.c:200-205` — Predictable `CLOCK_MONOTONIC` salt fallback if `/dev/urandom` fails.
- **Buffer Truncation:** `src/shell/network_panel.c:862` (`sub[36]` receives up to 74 bytes), `src/shell/lockscreen.c:293-294` (`dir[560]` ← `path[600]`), `src/shell/widgets.c:1087-1088` (`full[640]` ← `pdir[560]` + `240`), `src/shell/launcher.c:676` (`pinned_ids[64]` ← `id[96]`).
- **Non-reentrant global:** `src/shell/launcher.c:490-535` (`g_sort_launcher` for `qsort`); `src/shell/widgets.c` uses `pipe()`+`fcntl(F_SETFL, O_NONBLOCK)` (clobbers flags) across 4 files instead of `pipe2(..., O_NONBLOCK | O_CLOEXEC)`.

---

### 4B. Significant Behavioral Changes (Need User Decision Before `0.2.0`)

These fixes change how users interact with Infiniland — confirm preferred behavior before implementing:

1. **Modal input priority (HUD/dock/widgets behind open panels):**
   - Currently `input.c:753-828`, `touch.c:454-541`, and `tablet.c:625-699` hit-test HUD buttons, ink bar, islands, sliders, dock, normal widgets, caffeine, wifi, and bt **before** open modal panels (`network_panel`, `bluetooth_panel`, `launcher`, `power_panel`).
   - *Proposal:* When a modal panel is open, capture **all** clicks/taps/scrolls on the modal or dismiss it on outside tap (standard OS behavior), instead of firing hidden controls behind the scrim.
2. **Whiteboard drawing with mouse & touch (currently stylus-only):**
   - `tablet.c:707-720` implements `whiteboard.ink_mode` only for stylus; mouse and touch cannot draw even when ink mode is active.
   - *Decision:* Keep drawing strictly stylus-only (per earlier tablet request so fingers always pan), or also allow mouse/touch when Ink Mode is toggled on?
3. **Mouse & stylus swipe-code unlock on lockscreen:**
   - `input.c:692-693` and `tablet.c:605-606` call `down()` + `up()` back-to-back with no motion handler, so Directional Swipe unlock only works with finger touch.
   - *Proposal:* Forward drag motion for mouse and stylus while locked so swipe unlock works on all input devices.
4. **Panel anchoring when `wifi` / `bluetooth` / `toolbar` / `dock` widgets are moved:**
   - Currently `network_panel`, `bluetooth_panel`, `power_panel`, and `launcher` always open centered as modal overlays (ignoring where the triggering widget sits).
   - *Decision:* Keep them centered modal overlays (simplest/touch-friendly), or anchor compact popovers (`wifi`/`bluetooth`/`power_panel`) near their widget?
5. **`.desktop` `Exec=` execution (avoid `/bin/sh -c`):**
   - Replacing `execl("/bin/sh", "-c", ...)` with proper Desktop Entry tokenization + `execvp()` improves security, **but** would break any custom `.desktop` file that relies on shell pipes/env vars (`FOO=1 cmd | bar`).
   - *Proposal:* Tokenize standard `.desktop` `Exec=` lines directly via `g_shell_parse_argv()` + `execvp()` and handle `KEY=VAL` prefixes explicitly.
6. **External Widget API v1 → v2 break vs backward compatibility:**
   - Adding `draw_texture`, `line_height`, `measure_text_bold`, `push_clip`/`pop_clip` to `struct il_widget_api` and wiring `on_drag` can either bump `IL_WIDGET_API_VERSION` to `2` (clean break; no known external plugins yet) or append fields while keeping `v1` compat.
7. **Synchronous I/O on user actions & timers:**
   - Moving `/proc`/`/sys` polling, `wpctl`, `nmcli`/`bluetoothctl` teardown, and `.desktop`/icon loading completely off-thread (async workers + cached state) eliminates micro-stutters, with a tiny behavioral change that icon grids fade in asynchronously on first open instead of blocking the first frame.
8. **Mouse wheel zoom vs touch long-press / middle-button pan priority:**
   - Confirm middle-button pan should NOT override open modals/OSK/overview.
9. **`output_scale` minimum range (`0.0` auto vs `1.0..2.5` vs `0.5..2.5`):**
   - Match Settings slider (`tools/infiniland-settings:672`) and `config.c:402` to the same range (recommend `0.0` = auto, or `1.0..2.5` — scaling `< 1.0` on a tablet shrinks UI below touchable size).
10. **Settings `osk_x`/`osk_y` reset button:**
    - Decide whether to expose a "Reset OSK Position" button in Settings → Appearance/Input when floating OSK gets moved off-screen.

---

### 4C. UI Design Language & Theme Homogeneity

- **39 hardcoded float color literals bypassing `th->*`:**
  - `src/render/render.c` (**27**): toolbar active border/icons (`:1520, 1524, 1526, 1549, 1580, 1591`), `usage_meter_color()` (`:1644-1649`), minimap island/window/zoom colors (`:1436, 1456-1457, 1479-1480, 1490-1491`), slider track (`:717` — dark-only!), ink swatch outline (`:2199` — pure white, invisible on light themes!), stylus reticle center (`:2431`), gesture pill halo (`:2273-2274`), dark-only fallbacks (`:714, 735, 1625-1626, 1670, 1680`).
  - `src/shell/launcher.c` (**8**): fallback app palette (`:58-63`, intentional), fallback initial white (`:1111`), scrollbar track dark-only (`:1479`).
  - `src/shell/widgets.c` (**4**): media scrim/text literals (`:881-883, 910` — intentional dark scrim over art, should still live in semantic helper/tokens).
  - `src/render/render.c:1974, 1984, 2236, 2358, 2425` also read `cfg->accent_color` / `cfg->bg_color` via duplicate `cfg_col()` instead of `th->accent` / `th->bg`.
- **Inconsistent `th->surface.a` (`hud_bg_alpha`) handling:**
  - Forced `1.0f` in `power_panel.c:227`, `network_panel.c:748`, `bluetooth_panel.c:578`; `0.97f` in `launcher.c:1351`; capped `0.92f` in `render.c:1393`; hardcoded `0.82/0.72/0.94` in `lockscreen.c:1145, 1176, 1201`.
- **Corner radii bypass `cfg->corner_radius`:**
  - `launcher.c`, `network_panel.c`, `bluetooth_panel.c`, and `osk.c` have **zero** reads of `cfg->corner_radius`.
  - Panels mix `12.0` / `14.0` / `min(r+6, 20)`; HUD widgets mix `min(r, h*0.45)` / `8.0` / `12.0`; buttons/rows mix `5.0`, `6.0`, `7.0`, `8.0`, `10.0`, `12.0`.
- **Outline thicknesses & shadow strengths:**
  - HUD outlines vary across `1.0` / `1.2` / `1.3` / `1.5`.
  - Shadows span **11 distinct arbitrary strengths** (`0.42`, `0.45`, `0.55`, `0.60`, `0.65`, `0.72`, `0.78`, `0.80`, `0.90`, `1.0`, `1.1`). Define 3–4 semantic tiers (e.g., `SHADOW_SUBTLE`, `SHADOW_HUD`, `SHADOW_ELEVATED`, `SHADOW_MODAL`).
- **Remaining sharp rects where rounded fits the UI language:**
  - `launcher.c:1105` (fallback icon tile), `launcher.c:1274` (dock running indicator), `render.c:1224` (maximize glyph), `render.c:1268` & `overview.c:495` (minimized placeholder), `render.c:1407-1481` (minimap dots/windows/zoom bar), `render.c:1851` (battery fill bar), `render.c:2429` (stylus reticle).
- **Inconsistent widget heights, headers, close glyphs & font sizes:**
  - Top-row heights: `24` (`islands`), `26` (`clock`/`cpu`/`ram`/`battery`/`caffeine`), `30` (`wifi`/`bluetooth`/`ink`), `34` (`osd`).
  - Panel headers: title-case bold `2.2` (`launcher.c:1355`) vs ALL-CAPS regular `2.0` (`network`/`bluetooth`) vs muted `1.8` (`power_panel`).
  - Close button glyphs: `"×"` (`launcher`, `overview`, `widgets`, `osk`) vs `"X"` (`network_panel.c:774`, `bluetooth_panel.c:604`).
  - List row heights: `42` (Wi-Fi), `44` (VPN), `46` (BT).
- **Text vertical centering & bold measurement:**
  - `il_font_line_height()` (`font.c:156`) is an approximation (`px_size * 8.2 * g_font_scale * 1.25`) used at only 5 call sites; **~45+ sites** use hardcoded `y + N` offsets that drift when `font_scale != 1.0`.
  - `il_font_measure_width()` (`font.c:143`) always measures `bold = false`, causing slight horizontal drift on bold centered labels.

---

### 4D. Widget System Homogeneity Gaps

- **12 of 13 built-ins** still hardcode render & tap inside `render.c` / `launcher.c` / `network_panel.c` / `bluetooth_panel.c` instead of going through `struct il_widget_desc` (`media` is the only unified built-in).
- **None** of the 13 built-ins implement `measure()`; `dock` (`380` vs dynamic `256–406`), `islands` (`88` vs dynamic), `battery` (`152` vs `86`), `caffeine` (`58` vs `74`), `clock`/`cpu`/`ram` rely on stale `s->rw`/`s->rh` from the previous frame.
- Default positions in `g_builtins[]` diverge from renderer fallbacks (`clock` `y=16` vs `12`, `cpu` `16,16` vs `14,12`, `controls` `y=48` vs `44`, `wifi` `y=120` vs `114`, `bluetooth` `y=160` vs `150`, `toolbar` `16` vs `12`).
- `src/render/render.c:563` — `g_active_hud_server` global hack omits `struct il_server *` from `il_render_minimap_box` / `il_render_hud_hit_test` / `hud_button_box` / `controls_geometry`.
- `launcher.c:1123-1124` (`dock_layout`) and `render.c:2000-2102` (`islands`) hardcode neighbor limits (`left_lim=354`, `vp_w-196`, `vp_w-236`) assuming adjacent widgets are always enabled at default corners.
- Multi-output bug: `network_panel.c:29-31`, `bluetooth_panel.c:27-29`, and `render.c:588, 1746, 2028` mix caller's `vp_w` with `il_output_primary()`'s size.
- External API v1 gaps: missing `draw_texture`, `line_height`, `measure_text_bold`, clip helpers, damage request; `on_drag` is declared in `widgets.h:71-72` but never called.
- `tools/infiniland-settings:1010-1024` duplicates widget display names with drift (`"Media Controls (MPRIS)"` vs `"Media Controls"`).

---

### 4E. Code Duplication, Module Decomposition & Build/Test Hygiene

- **Shared `util.h` / `util.c` candidates** (currently duplicated across 2–6 files each):
  - `now_ms()` / `media_now_ms()` / `sys_now_ms()` (+ 10 inline `clock_gettime` calls)
  - `fnv1a_hash` (`widgets.c:131`, `launcher.c:52`)
  - `trim` / `trim_ws` / `trim_eol` (`config.c:86`, `widgets.c:969`, `persistence.c:48`)
  - `contains_icase` / `ci_contains` (`launcher.c:636`, `layer.c:13`)
  - `il_pipe_nonblock_cloexec()` (`pipe2(..., O_NONBLOCK | O_CLOEXEC)` replacing 4 `pipe()`+`fcntl()` blocks)
  - `il_atomic_write_file()` (`.tmp` + `fsync`/error-checked `fclose` + `rename` + `unlink` on error)
  - `il_mkdir_p()`, `il_config_dir()`, `il_state_dir()`
  - `il_utf8_pop_char()` (4 copies in `launcher.c:798`, `lockscreen.c:863`, `osk.c:444`, `input.c:356`)
  - `clampf01` / `clampd` (with `isfinite()` guard!)
  - Delete duplicate `cfg_col()` (`render.c:615`), use `il_wlr_col()`.
  - Shared `il_render_draw_pill()` and `il_render_draw_close_button()` (unifying `×` vs `X`).
  - Shared `panel_worker` scaffolding between `bluetooth_panel.c` and `network_panel.c` (plus removing `const` casts on `server`).
- **Clean `0.2.0` module splits:**
  - `render.c` (2,445) → `render_primitives.c` + `render_hud.c` + `render.c` (scene pass)
  - `widgets.c` (1,518) → `media_widget.c` + `widgets.c` (host/API/edit mode)
  - `launcher.c` (1,483) → `launcher_index.c` (`.desktop` + icon loader) + `launcher.c` (UI/dock/pins)
  - `lockscreen.c` (1,329) → `lock_crypto.c` (SHA-256 + secrets) + `lock_pam.c` + `lockscreen.c`
  - `input.c` (1,402) → `keyboard.c` + `pointer.c` + `input.c` (seat/DnD/lifecycle)
  - `touch.c` (1,170) → extract gesture pill / edge-swipe / banner-tap helpers out of `il_touch_on_down()`
  - `view.c` (1,178) → `view_geometry.c` + `view.c` (protocol glue)
- **Build & Packaging (`meson.build` vs `PKGBUILD`):**
  - Add missing direct `NEEDED` libs to `PKGBUILD` `depends`: `gdk-pixbuf2`, `glib2`, `libxcb`.
  - Explicitly declare `dependency('threads')` and `cc.find_library('dl', required: false)` in `meson.build`.
  - Remove unused `libinput_dep` (`meson.build:29`) and unused `#include <xcb/xproto.h>` (`src/shell/view.c:20`); unify `<libdrm/drm_fourcc.h>` vs `<drm_fourcc.h>`.
  - Dead header declarations (0 callers): `il_background_invalidate`, `il_font_get_family`, `il_font_get_size_scale`, `il_widgets_toggle_edit_mode`.
  - Config parity is already **100%** (all 60 fields load/save/default match); move `widget_grid_px` from `[security]` to `[widgets]` (backward-compatible).
- **Tests:** Only `tests/test_canvas.c` (101 lines) exists; `0.2.0` should add unit tests for `util`, `config` (including `NaN`/clamp round-trip), `lock_crypto` (SHA-256 vectors + swipe/knock), `widgets` (half-step `.5` round-trip), and `.desktop` parsing.
- **Version bump locations (`0.1.0` → `0.2.0`):** `meson.build:4` and `packaging/arch/PKGBUILD:3` (reset `pkgrel=1`).
