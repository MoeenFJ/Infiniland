#include "input_internal.h"
#include "infiniland/input.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/canvas.h"
#include "infiniland/launcher.h"
#include "infiniland/layer.h"
#include "infiniland/network_panel.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/overview.h"
#include "infiniland/persistence.h"
#include "infiniland/power_panel.h"
#include "infiniland/render.h"
#include "infiniland/sensors.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/text_input.h"
#include "infiniland/view.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

static void spawn_cmd(const char *cmd)
{
	pid_t pid = fork();
	if (pid == 0) {
		execl("/bin/sh", "/bin/sh", "-c", cmd, (void *)NULL);
		_exit(127);
	}
}

bool il_input_trigger_hud_action(struct il_server *server, enum il_hud_action action)
{
	switch (action) {
	case IL_HUD_LAUNCHER:
		il_power_panel_close(server);
		il_network_panel_close(server);
		il_bluetooth_panel_close(server);
		il_launcher_toggle(server);
		return true;
	case IL_HUD_HOME:
		il_canvas_fly_to(&server->canvas, 0.0, 0.0, 1.0);
		il_outputs_damage_all(server);
		return true;
	case IL_HUD_LOCK_TOGGLE:
		server->canvas.locked = !server->canvas.locked;
		il_outputs_damage_all(server);
		return true;
	case IL_HUD_ROTATE:
		il_sensors_toggle_rotation_lock(&server->sensors);
		return true;
	case IL_HUD_OSK:
		il_osk_toggle(server);
		return true;
	case IL_HUD_INK:
		il_launcher_close(server);
		il_power_panel_close(server);
		il_network_panel_close(server);
		il_bluetooth_panel_close(server);
		server->whiteboard.ink_mode = !server->whiteboard.ink_mode;
		il_outputs_damage_all(server);
		return true;
	case IL_HUD_POWER:
		il_launcher_close(server);
		il_network_panel_close(server);
		il_bluetooth_panel_close(server);
		il_power_panel_toggle(server);
		return true;
	default:
		return false;
	}
}

bool il_input_primary_viewport(struct il_server *server, int *vp_w, int *vp_h)
{
	struct il_output *output = il_output_primary(server);
	if (!output) {
		return false;
	}
	il_output_logical_size(output, vp_w, vp_h);
	return true;
}

void il_input_norm_to_screen(struct il_input *input, struct wlr_input_device *device,
		double nx, double ny, double *sx, double *sy)
{
	struct il_output *output = il_output_primary(input->server);
	double tx = nx, ty = ny;
	if (output && output->wlr_output &&
	    output->wlr_output->transform != WL_OUTPUT_TRANSFORM_NORMAL) {
		struct wlr_fbox pt = { .x = nx, .y = ny, .width = 0.0, .height = 0.0 };
		struct wlr_fbox tpt;
		wlr_fbox_transform(&tpt, &pt, output->wlr_output->transform, 1.0, 1.0);
		tx = tpt.x;
		ty = tpt.y;
	}
	wlr_cursor_absolute_to_layout_coords(input->cursor, device, tx, ty, sx, sy);
}

/* ---------------- Keyboard handling ---------------- */

static bool handle_compositor_keybind(struct il_server *server, xkb_keysym_t sym)
{
	switch (sym) {
	case XKB_KEY_Escape:
		wl_display_terminate(server->wl_display);
		return true;
	case XKB_KEY_Return:
		spawn_cmd("foot");
		return true;
	case XKB_KEY_q:
	case XKB_KEY_Q: {
		struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
		struct il_view *fv = focused ? il_view_from_wlr_surface(server, focused) : NULL;
		if (fv) {
			il_view_send_close(fv);
		}
		return true;
	}
	case XKB_KEY_0:
		il_canvas_fly_to(&server->canvas, 0.0, 0.0, 1.0);
		il_outputs_damage_all(server);
		return true;
	case XKB_KEY_f:
	case XKB_KEY_F: {
		struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
		struct il_view *fv = focused ? il_view_from_wlr_surface(server, focused) : NULL;
		if (!fv) {
			struct il_view *v;
			wl_list_for_each(v, &server->views, link) {
				if (il_view_is_visible(v)) {
					fv = v;
					break;
				}
			}
		}
		if (fv) {
			il_view_fit_and_focus(fv);
		}
		return true;
	}
	case XKB_KEY_l:
	case XKB_KEY_L:
		server->canvas.locked = !server->canvas.locked;
		il_outputs_damage_all(server);
		return true;
	case XKB_KEY_r:
	case XKB_KEY_R:
		il_output_rotate_cw(il_output_primary(server));
		return true;
	case XKB_KEY_space:
	case XKB_KEY_d:
	case XKB_KEY_D:
		il_launcher_toggle(server);
		return true;
	case XKB_KEY_k:
	case XKB_KEY_K:
		il_osk_toggle(server);
		return true;
	case XKB_KEY_p:
	case XKB_KEY_P:
		il_launcher_close(server);
		il_power_panel_toggle(server);
		return true;
	case XKB_KEY_equal:
	case XKB_KEY_plus: {
		int vp_w = 1280, vp_h = 800;
		il_input_primary_viewport(server, &vp_w, &vp_h);
		il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
				vp_w * 0.5, vp_h * 0.5, 1.15);
		il_outputs_damage_all(server);
		return true;
	}
	case XKB_KEY_minus: {
		int vp_w = 1280, vp_h = 800;
		il_input_primary_viewport(server, &vp_w, &vp_h);
		il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
				vp_w * 0.5, vp_h * 0.5, 1.0 / 1.15);
		il_outputs_damage_all(server);
		return true;
	}
	default:
		return false;
	}
}

static void on_keyboard_modifiers(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_keyboard *kb = wl_container_of(listener, kb, modifiers);
	wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static uint32_t classify_hw_media_key(uint32_t ev_keycode, const xkb_keysym_t *syms, int nsyms)
{
	switch (ev_keycode) {
	case KEY_POWER:
		return KEY_POWER;
	case KEY_VOLUMEUP:
		return KEY_VOLUMEUP;
	case KEY_VOLUMEDOWN:
		return KEY_VOLUMEDOWN;
	case KEY_MUTE:
		return KEY_MUTE;
	case KEY_BRIGHTNESSUP:
		return KEY_BRIGHTNESSUP;
	case KEY_BRIGHTNESSDOWN:
		return KEY_BRIGHTNESSDOWN;
	default:
		break;
	}
	for (int i = 0; i < nsyms; i++) {
		switch (syms[i]) {
		case XKB_KEY_XF86PowerOff:
			return KEY_POWER;
		case XKB_KEY_XF86AudioRaiseVolume:
			return KEY_VOLUMEUP;
		case XKB_KEY_XF86AudioLowerVolume:
			return KEY_VOLUMEDOWN;
		case XKB_KEY_XF86AudioMute:
			return KEY_MUTE;
		case XKB_KEY_XF86MonBrightnessUp:
			return KEY_BRIGHTNESSUP;
		case XKB_KEY_XF86MonBrightnessDown:
			return KEY_BRIGHTNESSDOWN;
		default:
			break;
		}
	}
	return 0;
}

static void apply_hw_media_step(struct il_server *server, uint32_t hw_key)
{
	switch (hw_key) {
	case KEY_VOLUMEUP:
		il_system_adjust_volume(server, 5);
		break;
	case KEY_VOLUMEDOWN:
		il_system_adjust_volume(server, -5);
		break;
	case KEY_MUTE:
		il_system_toggle_mute(server);
		il_system_show_osd(server, 1);
		break;
	case KEY_BRIGHTNESSUP:
		il_system_adjust_brightness(server, 5);
		break;
	case KEY_BRIGHTNESSDOWN:
		il_system_adjust_brightness(server, -5);
		break;
	case KEY_POWER:
		il_system_suspend(server);
		break;
	default:
		break;
	}
}

static int on_hw_key_repeat_timer(void *data)
{
	struct il_server *server = data;
	struct il_input *input = &server->input;
	if (input->hw_repeat_keycode == 0) {
		return 0;
	}
	apply_hw_media_step(server, input->hw_repeat_keycode);
	wl_event_source_timer_update(input->hw_key_repeat_timer, 90);
	return 0;
}

static void stop_hw_key_repeat(struct il_input *input, uint32_t hw_key)
{
	if (hw_key == 0 || input->hw_repeat_keycode == hw_key) {
		input->hw_repeat_keycode = 0;
		if (input->hw_key_repeat_timer) {
			wl_event_source_timer_update(input->hw_key_repeat_timer, 0);
		}
	}
}

static void on_keyboard_key(struct wl_listener *listener, void *data)
{
	struct il_keyboard *kb = wl_container_of(listener, kb, key);
	struct il_server *server = kb->server;
	struct il_input *input = &server->input;
	struct wlr_keyboard_key_event *event = data;

	uint32_t keycode = event->keycode + 8;
	const xkb_keysym_t *syms = NULL;
	int nsyms = xkb_state_key_get_syms(kb->wlr_keyboard->xkb_state, keycode, &syms);

	uint32_t hw_key = classify_hw_media_key(event->keycode, syms, nsyms);
	if (hw_key != 0) {
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
			if (hw_key == KEY_POWER) {
				il_system_suspend(server);
				return;
			}
			il_system_notify_activity(server, false);
			apply_hw_media_step(server, hw_key);
			if (hw_key == KEY_VOLUMEUP || hw_key == KEY_VOLUMEDOWN ||
			    hw_key == KEY_BRIGHTNESSUP || hw_key == KEY_BRIGHTNESSDOWN) {
				input->hw_repeat_keycode = hw_key;
				if (input->hw_key_repeat_timer) {
					wl_event_source_timer_update(input->hw_key_repeat_timer, 360);
				}
			}
		} else if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
			stop_hw_key_repeat(input, hw_key);
		}
		return;
	}

	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
	    il_system_notify_activity(server, true)) {
		return;
	}
	if (server->lockscreen.locked) {
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
			char utf8[16] = {0};
			int ulen = xkb_state_key_get_utf8(kb->wlr_keyboard->xkb_state, keycode, utf8, sizeof(utf8));
			xkb_keysym_t sym = (nsyms > 0) ? syms[0] : XKB_KEY_NoSymbol;
			il_lockscreen_handle_key(server, event->keycode, sym, utf8, (ulen > 0) ? (size_t)ulen : 0);
		}
		return;
	}

	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		server->osk.hw_kb_active = true;
	}

	bool is_super_key = (event->keycode == KEY_LEFTMETA || event->keycode == KEY_RIGHTMETA);
	for (int i = 0; !is_super_key && i < nsyms; i++) {
		if (syms[i] == XKB_KEY_Super_L || syms[i] == XKB_KEY_Super_R) {
			is_super_key = true;
		}
	}
	if (is_super_key) {
		if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
			if (!input->super_down) {
				input->super_down = true;
				input->super_used = false;
			}
		} else if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
			bool tap_super = input->super_down && !input->super_used;
			input->super_down = false;
			input->super_used = false;
			if (tap_super) {
				il_power_panel_close(server);
				il_network_panel_close(server);
				il_bluetooth_panel_close(server);
				il_mixer_panel_close(server);
				il_launcher_toggle(server);
			}
		}
		wlr_seat_set_keyboard(server->seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_key(server->seat, event->time_msec,
				event->keycode, event->state);
		return;
	}

	bool handled = false;
	uint32_t mods = wlr_keyboard_get_modifiers(kb->wlr_keyboard);
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		if (input->super_down) {
			input->super_used = true;
		}
		if (server->canvas.editing_bookmark >= 0) {
			int idx = server->canvas.editing_bookmark;
			char utf8[16] = {0};
			int ulen = xkb_state_key_get_utf8(kb->wlr_keyboard->xkb_state, keycode, utf8, sizeof(utf8));
			if (event->keycode == KEY_ESC) {
				server->canvas.editing_bookmark = -1;
				il_outputs_damage_all(server);
			} else if (event->keycode == KEY_ENTER || event->keycode == KEY_KPENTER) {
				if (idx >= 0 && idx < IL_CANVAS_MAX_BOOKMARKS &&
				    server->canvas.bookmarks[idx].used &&
				    server->canvas.edit_buf[0] != '\0') {
					snprintf(server->canvas.bookmarks[idx].name,
							sizeof(server->canvas.bookmarks[idx].name),
							"%s", server->canvas.edit_buf);
					il_persistence_mark_dirty(server);
				}
				server->canvas.editing_bookmark = -1;
				il_outputs_damage_all(server);
			} else if (event->keycode == KEY_BACKSPACE) {
				size_t len = strlen(server->canvas.edit_buf);
				while (len > 0 && ((unsigned char)server->canvas.edit_buf[len - 1] & 0xC0) == 0x80) {
					len--;
				}
				if (len > 0) {
					len--;
				}
				server->canvas.edit_buf[len] = '\0';
				il_outputs_damage_all(server);
			} else if (ulen > 0 && (unsigned char)utf8[0] >= 0x20) {
				size_t len = strlen(server->canvas.edit_buf);
				if (len + (size_t)ulen < sizeof(server->canvas.edit_buf)) {
					memcpy(server->canvas.edit_buf + len, utf8, (size_t)ulen);
					server->canvas.edit_buf[len + (size_t)ulen] = '\0';
					il_outputs_damage_all(server);
				}
			}
			handled = true;
		}
		if (!handled && server->network_panel.open && server->network_panel.prompt_active) {
			char utf8[16] = {0};
			xkb_state_key_get_utf8(kb->wlr_keyboard->xkb_state, keycode, utf8, sizeof(utf8));
			if (il_network_panel_handle_key(server, event->keycode, utf8)) {
				handled = true;
			}
		}
		if (!handled && server->launcher.open) {
			char utf8[16] = {0};
			int ulen = xkb_state_key_get_utf8(kb->wlr_keyboard->xkb_state, keycode, utf8, sizeof(utf8));
			xkb_keysym_t sym = (nsyms > 0) ? syms[0] : XKB_KEY_NoSymbol;
			if (il_launcher_handle_key(server, sym, utf8, (ulen > 0) ? (size_t)ulen : 0)) {
				handled = true;
			}
		}
		if (!handled && (server->widgets.edit_mode || server->overview.active || server->launcher.open || server->power_panel.open ||
		    server->network_panel.open || server->bluetooth_panel.open || server->mixer_panel.open || server->osk.open)) {
			for (int i = 0; i < nsyms; i++) {
				if (syms[i] == XKB_KEY_Escape) {
					if (server->widgets.edit_mode) {
						il_widgets_set_edit_mode(server, false);
					}
					if (server->overview.active) {
						il_overview_close_restore(server);
					}
					il_launcher_close(server);
					il_power_panel_close(server);
					il_network_panel_close(server);
					il_bluetooth_panel_close(server);
					il_mixer_panel_close(server);
					il_osk_builtin_close(server);
					handled = true;
					break;
				}
			}
		}
		if (!handled && (mods & WLR_MODIFIER_LOGO)) {
			for (int i = 0; i < nsyms; i++) {
				if (handle_compositor_keybind(server, syms[i])) {
					handled = true;
					break;
				}
			}
		}
	}

	if (!handled) {
		wlr_seat_set_keyboard(server->seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_key(server->seat, event->time_msec,
				event->keycode, event->state);
	}
}

static void on_keyboard_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_keyboard *kb = wl_container_of(listener, kb, destroy);
	stop_hw_key_repeat(&kb->server->input, 0);
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
}

static void register_keyboard(struct il_server *server, struct wlr_keyboard *wlr_kb)
{
	struct il_keyboard *kb = calloc(1, sizeof(*kb));
	kb->server = server;
	kb->wlr_keyboard = wlr_kb;

	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, NULL,
			XKB_KEYMAP_COMPILE_NO_FLAGS);
	wlr_keyboard_set_keymap(wlr_kb, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);
	wlr_keyboard_set_repeat_info(wlr_kb, 25, 450);

	kb->modifiers.notify = on_keyboard_modifiers;
	wl_signal_add(&wlr_kb->events.modifiers, &kb->modifiers);

	kb->key.notify = on_keyboard_key;
	wl_signal_add(&wlr_kb->events.key, &kb->key);

	kb->destroy.notify = on_keyboard_destroy;
	wl_signal_add(&wlr_kb->base.events.destroy, &kb->destroy);

	wlr_seat_set_keyboard(server->seat, wlr_kb);
	wl_list_insert(&server->input.keyboards, &kb->link);
}

/* ---------------- Pointer handling (for desktop/mouse testing) ---------------- */

struct wlr_surface *il_input_hit_test_screen_surface(struct il_server *server,
		double sx, double sy, double *sub_x, double *sub_y)
{
	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);

	struct il_output *output = il_output_primary(server);
	struct wlr_surface *surface = NULL;

	if (output) {
		surface = il_layer_surface_at(output, sx, sy, sub_x, sub_y, true);
	}
	if (!surface) {
		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
		il_view_at(server, wx, wy, &surface, sub_x, sub_y);
	}
	if (!surface && output) {
		surface = il_layer_surface_at(output, sx, sy, sub_x, sub_y, false);
	}
	return surface;
}

bool il_input_is_resize_hit(enum il_chrome_hit hit)
{
	return hit == IL_CHROME_RESIZE_TL || hit == IL_CHROME_RESIZE_TR ||
	       hit == IL_CHROME_RESIZE_BL || hit == IL_CHROME_RESIZE_BR;
}

void il_input_begin_view_resize(struct il_input *input, struct il_view *view,
		enum il_chrome_hit corner, double wx, double wy)
{
	double vx, vy, vw, vh;
	il_view_get_world_box(view, &vx, &vy, &vw, &vh);

	input->resize_corner = corner;
	input->grab_wx = wx;
	input->grab_wy = wy;
	input->grab_geobox.x = (int)llround(view->wx);
	input->grab_geobox.y = (int)llround(view->wy);
	input->grab_geobox.width = (int)llround(vw);
	input->grab_geobox.height = (int)llround(vh);
	input->grab_aspect = (vw > 16.0 && vh > 16.0) ? (vw / vh) : (16.0 / 10.0);
	input->resize_aspect_broken = false;

	view->pin_right = (corner == IL_CHROME_RESIZE_TL || corner == IL_CHROME_RESIZE_BL);
	view->pin_bottom = (corner == IL_CHROME_RESIZE_TL || corner == IL_CHROME_RESIZE_TR);
	view->pinned_right_wx = vx + vw;
	view->pinned_bottom_wy = vy + vh;
}

void il_input_apply_view_resize(struct il_input *input, struct il_view *view,
		double cur_wx, double cur_wy)
{
	double dx = cur_wx - input->grab_wx;
	double dy = cur_wy - input->grab_wy;
	double raw_w = (double)input->grab_geobox.width;
	double raw_h = (double)input->grab_geobox.height;

	if (input->resize_corner == IL_CHROME_RESIZE_TL ||
	    input->resize_corner == IL_CHROME_RESIZE_BL) {
		raw_w -= dx;
	} else {
		raw_w += dx;
	}

	if (input->resize_corner == IL_CHROME_RESIZE_TL ||
	    input->resize_corner == IL_CHROME_RESIZE_TR) {
		raw_h -= dy;
	} else {
		raw_h += dy;
	}

	if (raw_w < 180.0) raw_w = 180.0;
	if (raw_h < 120.0) raw_h = 120.0;

	/* Lock to original aspect ratio unless user pulls far off-diagonal (>=56px). */
	double aspect = (input->grab_aspect > 0.1) ? input->grab_aspect : 1.6;
	double proj_h = (raw_w * aspect + raw_h) / (aspect * aspect + 1.0);
	double locked_w = proj_h * aspect;
	double locked_h = proj_h;
	if (locked_w < 180.0) {
		locked_w = 180.0;
		locked_h = 180.0 / aspect;
	}
	if (locked_h < 120.0) {
		locked_h = 120.0;
		locked_w = 120.0 * aspect;
	}

	double off_px = hypot(raw_w - locked_w, raw_h - locked_h) * view->server->canvas.zoom;
	if (!input->resize_aspect_broken && off_px >= 56.0) {
		input->resize_aspect_broken = true;
	} else if (input->resize_aspect_broken && off_px < 14.0) {
		input->resize_aspect_broken = false;
	}

	int new_w = input->resize_aspect_broken ? (int)llround(raw_w) : (int)llround(locked_w);
	int new_h = input->resize_aspect_broken ? (int)llround(raw_h) : (int)llround(locked_h);
	if (new_w < 180) new_w = 180;
	if (new_h < 120) new_h = 120;
	il_view_set_size(view, new_w, new_h);
}

void il_input_end_view_resize(struct il_view *view)
{
	if (view) {
		view->pin_right = false;
		view->pin_bottom = false;
		il_xwayland_sync_geometry(view);
	}
}

static void process_cursor_motion(struct il_server *server, uint32_t time_msec)
{
	struct il_input *input = &server->input;
	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);

	double sx = input->cursor->x;
	double sy = input->cursor->y;
	double dsx = sx - input->last_ptr_sx;
	double dsy = sy - input->last_ptr_sy;
	input->last_ptr_sx = sx;
	input->last_ptr_sy = sy;

	if (input->active_drag &&
	    input->active_drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_POINTER) {
		input->drag_sx = sx;
		input->drag_sy = sy;
		il_outputs_damage_all(server);
	}

	if (server->osk.open && server->osk.drag_mode != IL_OSK_DRAG_NONE) {
		il_osk_handle_touch_motion(server, vp_w, vp_h, sx, sy);
		return;
	}

	if (server->overview.active) {
		il_overview_handle_motion(server, sx, sy);
		return;
	}

	if (input->cursor_mode == IL_CURSOR_HUD_SLIDER) {
		il_render_controls_drag(server, vp_w, vp_h,
				(enum il_hud_control)input->active_slider, sx, false);
		return;
	}

	if (input->cursor_mode == IL_CURSOR_PAN_CANVAS) {
		il_canvas_pan_screen(&server->canvas, dsx, dsy);
		il_outputs_damage_all(server);
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);

	if (server->mixer_panel.open &&
	    il_mixer_panel_handle_motion(server, vp_w, vp_h, sx, sy)) {
		return;
	}
	if (input->cursor_mode == IL_CURSOR_MOVE_VIEW && input->grabbed_view) {
		il_view_move_snapped(input->grabbed_view, wx - input->grab_wx, wy - input->grab_wy);
		return;
	}

	if (server->widgets.edit_mode || server->widgets.active_drag_idx >= 0) {
		il_widgets_handle_motion(server, vp_w, vp_h, sx, sy);
		return;
	}
	if (input->cursor_mode == IL_CURSOR_RESIZE_VIEW && input->grabbed_view) {
		il_input_apply_view_resize(input, input->grabbed_view, wx, wy);
		return;
	}

	double sub_x = 0.0, sub_y = 0.0;
	struct wlr_surface *surface = il_input_hit_test_screen_surface(server, sx, sy, &sub_x, &sub_y);

	if (surface) {
		wlr_seat_pointer_notify_enter(server->seat, surface, sub_x, sub_y);
		wlr_seat_pointer_notify_motion(server->seat, time_msec, sub_x, sub_y);
	} else {
		if (server->seat->pointer_state.focused_surface != NULL) {
			wlr_cursor_set_xcursor(input->cursor, input->cursor_mgr, "default");
		}
		wlr_seat_pointer_clear_focus(server->seat);
	}
}

static void on_cursor_motion(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_motion);
	struct wlr_pointer_motion_event *ev = data;
	il_system_notify_activity(input->server, false);
	wlr_cursor_move(input->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
	process_cursor_motion(input->server, ev->time_msec);
}

static void on_cursor_motion_abs(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *ev = data;
	il_system_notify_activity(input->server, false);
	wlr_cursor_warp_absolute(input->cursor, &ev->pointer->base, ev->x, ev->y);
	process_cursor_motion(input->server, ev->time_msec);
}

static void on_cursor_button(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_button);
	struct il_server *server = input->server;
	struct wlr_pointer_button_event *ev = data;

	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);
	double sx = input->cursor->x;
	double sy = input->cursor->y;

	if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED &&
	    il_system_notify_activity(server, true)) {
		return;
	}
	if (server->lockscreen.locked) {
		if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED) {
			if (ev->button == BTN_LEFT && server->osk.open &&
			    il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, ev->time_msec)) {
				return;
			}
			il_lockscreen_handle_touch_down(server, vp_w, vp_h, sx, sy);
			il_lockscreen_handle_touch_up(server, vp_w, vp_h, sx, sy);
		} else if (ev->button == BTN_LEFT && server->osk.open &&
		           (server->osk.drag_mode != IL_OSK_DRAG_NONE || server->osk.pressed_row >= 0)) {
			il_osk_handle_touch_up(server, ev->time_msec);
		}
		return;
	}
	if (ev->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		if (input->cursor_mode != IL_CURSOR_PASSTHROUGH) {
			bool was_pan = (input->cursor_mode == IL_CURSOR_PAN_CANVAS);
			bool was_move = (input->cursor_mode == IL_CURSOR_MOVE_VIEW);
			bool was_resize = (input->cursor_mode == IL_CURSOR_RESIZE_VIEW);
			bool was_slider = (input->cursor_mode == IL_CURSOR_HUD_SLIDER);
			if (was_resize) {
				il_input_end_view_resize(input->grabbed_view);
			}
			if (was_slider) {
				il_render_controls_drag(server, vp_w, vp_h,
						(enum il_hud_control)input->active_slider, sx, true);
				input->active_slider = IL_CTRL_NONE;
			}
			struct il_view *rel_view = input->grabbed_view;
			input->cursor_mode = IL_CURSOR_PASSTHROUGH;
			input->grabbed_view = NULL;
			input->edge_pan_mask = 0;
			if (was_move) {
				il_view_clear_snap_guides(server);
				il_xwayland_sync_geometry(rel_view);
				il_persistence_mark_dirty(server);
			}
			if (was_pan) {
				il_view_snap_magnetic(server);
			}
			return;
		}
		if (server->mixer_panel.open &&
		    il_mixer_panel_handle_up(server, vp_w, vp_h, sx, sy)) {
			return;
		}
		if (server->mixer_panel.open &&
		    il_mixer_panel_handle_up(server, vp_w, vp_h, sx, sy)) {
			return;
		}
		if (server->widgets.edit_mode || server->widgets.active_drag_idx >= 0) {
			il_widgets_handle_up(server, vp_w, vp_h, sx, sy);
			return;
		}
		if (server->osk.open &&
		    (server->osk.drag_mode != IL_OSK_DRAG_NONE || server->osk.pressed_row >= 0)) {
			il_osk_handle_touch_up(server, ev->time_msec);
			return;
		}
		wlr_seat_pointer_notify_button(server->seat, ev->time_msec, ev->button, ev->state);
		return;
	}

	if (input->super_down) {
		input->super_used = true;
	}
	if (ev->button == BTN_LEFT &&
	    il_render_rotate_prompt_handle_tap(server, vp_w, vp_h, sx, sy)) {
		return;
	}
	if (ev->button == BTN_LEFT && server->osk.open &&
	    il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, ev->time_msec)) {
		return;
	}
	if (ev->button == BTN_LEFT && server->overview.active) {
		il_overview_handle_tap(server, vp_w, vp_h, sx, sy);
		return;
	}
	/* Modal overlays capture input strictly before HUD/dock/widgets behind the scrim */
	if (server->network_panel.open) {
		if (ev->button == BTN_LEFT) {
			il_network_panel_handle_tap(server, vp_w, vp_h, sx, sy);
		}
		return;
	}
	if (server->bluetooth_panel.open) {
		if (ev->button == BTN_LEFT) {
			il_bluetooth_panel_handle_tap(server, vp_w, vp_h, sx, sy);
		}
		return;
	}
	if (server->launcher.open) {
		if (ev->button == BTN_RIGHT &&
		    il_launcher_toggle_pin_at(server, vp_w, vp_h, sx, sy)) {
			return;
		}
		if (ev->button == BTN_LEFT) {
			il_launcher_handle_tap(server, vp_w, vp_h, sx, sy);
		}
		return;
	}
	if (server->mixer_panel.open) {
		if (ev->button == BTN_LEFT) {
			il_mixer_panel_handle_down(server, vp_w, vp_h, sx, sy);
		}
		return;
	}
	if (server->power_panel.open) {
		if (ev->button == BTN_LEFT) {
			il_power_panel_handle_tap(server, vp_w, vp_h, sx, sy);
		}
		return;
	}
	if (ev->button == BTN_LEFT && server->widgets.edit_mode) {
		il_widgets_handle_down(server, vp_w, vp_h, sx, sy);
		return;
	}

	/* Middle button pans canvas when no modal overlay is active */
	if (ev->button == BTN_MIDDLE) {
		il_canvas_stop_motion(&server->canvas);
		input->cursor_mode = IL_CURSOR_PAN_CANVAS;
		return;
	}

	double jump_wx, jump_wy;
	if (ev->button == BTN_LEFT && il_server_hud_visible(server) &&
	    il_input_trigger_hud_action(server, il_render_hud_hit_test(vp_w, vp_h, sx, sy))) {
		return;
	}
	if (ev->button == BTN_LEFT && il_server_hud_visible(server) &&
	    (il_render_ink_toolbar_handle_tap(server, vp_w, sx, sy) ||
	     il_render_islands_handle_tap(server, vp_w, sx, sy))) {
		return;
	}
	if (ev->button == BTN_LEFT) {
		enum il_hud_control ctrl = il_render_controls_hit_test(server, vp_w, vp_h, sx, sy);
		if (ctrl == IL_CTRL_MIXER) {
			il_mixer_panel_toggle(server);
			return;
		}
		if (ctrl == IL_CTRL_MUTE) {
			il_system_toggle_mute(server);
			il_outputs_damage_all(server);
			return;
		}
		if (ctrl == IL_CTRL_VOLUME || ctrl == IL_CTRL_BRIGHTNESS) {
			input->cursor_mode = IL_CURSOR_HUD_SLIDER;
			input->active_slider = (int)ctrl;
			il_render_controls_drag(server, vp_w, vp_h, ctrl, sx, false);
			return;
		}
	}
	if (ev->button == BTN_LEFT &&
	    il_launcher_dock_handle_tap(server, vp_w, vp_h, sx, sy)) {
		return;
	}
	if (ev->button == BTN_LEFT &&
	    il_widgets_handle_down(server, vp_w, vp_h, sx, sy)) {
		return;
	}
	if (ev->button == BTN_LEFT &&
	    il_render_caffeine_hit_test(server, vp_w, sx, sy)) {
		il_system_cycle_caffeine(server);
		return;
	}
	if (ev->button == BTN_LEFT &&
	    il_network_panel_button_hit_test(server, vp_w, sx, sy)) {
		il_launcher_close(server);
		il_power_panel_close(server);
		il_bluetooth_panel_close(server);
		il_network_panel_toggle(server);
		return;
	}
	if (ev->button == BTN_LEFT &&
	    il_bluetooth_panel_button_hit_test(server, vp_w, sx, sy)) {
		il_launcher_close(server);
		il_power_panel_close(server);
		il_network_panel_close(server);
		il_bluetooth_panel_toggle(server);
		return;
	}
	if (ev->button == BTN_LEFT && il_server_hud_visible(server) &&
	    il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
		il_canvas_fly_to(&server->canvas, jump_wx, jump_wy, server->canvas.zoom);
		il_outputs_damage_all(server);
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);

	struct il_output *output = il_output_primary(server);
	struct wlr_surface *surface = NULL;
	double sub_x = 0.0, sub_y = 0.0;
	if (output) {
		surface = il_layer_surface_at(output, sx, sy, &sub_x, &sub_y, true);
	}
	if (surface) {
		wlr_seat_pointer_notify_button(server->seat, ev->time_msec, ev->button, ev->state);
		return;
	}

	enum il_chrome_hit hit = IL_CHROME_NONE;
	struct il_view *view = il_view_hit_test(server, wx, wy, &hit, &surface, &sub_x, &sub_y);
	if (view) {
		il_view_focus(view);
		if (ev->button == BTN_LEFT && hit == IL_CHROME_CLOSE) {
			il_view_send_close(view);
			return;
		}
		if (ev->button == BTN_LEFT && hit == IL_CHROME_MAXIMIZE) {
			il_view_toggle_maximize(view);
			return;
		}
		if (ev->button == BTN_LEFT && hit == IL_CHROME_DRAG) {
			input->grabbed_view = view;
			input->cursor_mode = IL_CURSOR_MOVE_VIEW;
			input->grab_wx = wx - view->wx;
			input->grab_wy = wy - view->wy;
			return;
		}
		if (ev->button == BTN_LEFT && il_input_is_resize_hit(hit)) {
			input->grabbed_view = view;
			input->cursor_mode = IL_CURSOR_RESIZE_VIEW;
			il_input_begin_view_resize(input, view, hit, wx, wy);
			return;
		}
		if (surface) {
			wlr_seat_pointer_notify_button(server->seat, ev->time_msec, ev->button, ev->state);
		}
	} else if (ev->button == BTN_LEFT) {
		il_canvas_stop_motion(&server->canvas);
		input->cursor_mode = IL_CURSOR_PAN_CANVAS;
	}
}

static void on_cursor_axis(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_axis);
	struct il_server *server = input->server;
	struct wlr_pointer_axis_event *ev = data;

	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;

	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);

	bool logo_held = (mods & WLR_MODIFIER_LOGO) != 0 || input->super_down;
	if (logo_held) {
		input->super_used = true;
	}

	if (server->lockscreen.locked || server->overview.active ||
	    server->power_panel.open || server->mixer_panel.open ||
	    server->widgets.edit_mode || (!logo_held && server->osk.open)) {
		return;
	}
	if (server->network_panel.open && ev->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		il_network_panel_scroll(server, vp_w, vp_h, input->cursor->x, input->cursor->y, -ev->delta * 2.5);
		return;
	}
	if (server->bluetooth_panel.open && ev->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		il_bluetooth_panel_scroll(server, -ev->delta * 2.5);
		return;
	}
	if (server->launcher.open && ev->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		il_launcher_scroll(server, -ev->delta * 2.5);
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h,
			input->cursor->x, input->cursor->y, &wx, &wy);

	bool over_view = il_view_at(server, wx, wy, NULL, NULL, NULL) != NULL;
	if (logo_held || (mods & WLR_MODIFIER_CTRL) || !over_view) {
		if (ev->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
			double factor = (ev->delta < 0) ? 1.10 : (1.0 / 1.10);
			il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
					input->cursor->x, input->cursor->y, factor);
			if (!logo_held) {
				il_canvas_apply_zoom_detent(&server->canvas);
				if (input->scroll_snap_timer) {
					wl_event_source_timer_update(input->scroll_snap_timer, 250);
				}
			} else if (input->scroll_snap_timer) {
				wl_event_source_timer_update(input->scroll_snap_timer, 0);
			}
			il_outputs_damage_all(server);
			return;
		}
	}

	wlr_seat_pointer_notify_axis(server->seat, ev->time_msec, ev->orientation,
			ev->delta, ev->delta_discrete, ev->source, ev->relative_direction);
}

static void on_cursor_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_input *input = wl_container_of(listener, input, cursor_frame);
	wlr_seat_pointer_notify_frame(input->server->seat);
}

/* ---------------- Device & Seat wiring ---------------- */

static void update_seat_capabilities(struct il_server *server, uint32_t caps)
{
	wlr_seat_set_capabilities(server->seat, caps);
}

static void on_new_input(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, new_input);
	struct il_server *server = input->server;
	struct wlr_input_device *device = data;

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		register_keyboard(server, wlr_keyboard_from_input_device(device));
		break;
	case WLR_INPUT_DEVICE_POINTER:
		wlr_cursor_attach_input_device(input->cursor, device);
		break;
	case WLR_INPUT_DEVICE_TOUCH:
		wlr_cursor_attach_input_device(input->cursor, device);
		wlr_log(WLR_INFO, "Attached touch device: %s", device->name);
		break;
	case WLR_INPUT_DEVICE_TABLET:
		il_tablet_attach(server, device);
		break;
	default:
		break;
	}

	uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_TOUCH;
	if (!wl_list_empty(&input->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	update_seat_capabilities(server, caps);
}

static void on_new_virtual_keyboard(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *vkb = data;
	register_keyboard(server, &vkb->keyboard);
	update_seat_capabilities(server,
			WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_TOUCH | WL_SEAT_CAPABILITY_KEYBOARD);
}

static void on_request_cursor(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *ev = data;
	if (input->server->seat->pointer_state.focused_client == ev->seat_client) {
		wlr_cursor_set_surface(input->cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
	}
}

static void on_request_set_selection(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, request_set_selection);
	struct wlr_seat_request_set_selection_event *ev = data;
	wlr_seat_set_selection(input->server->seat, ev->source, ev->serial);
}

static void on_request_set_primary_selection(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, request_set_primary_selection);
	struct wlr_seat_request_set_primary_selection_event *ev = data;
	wlr_seat_set_primary_selection(input->server->seat, ev->source, ev->serial);
}

static void on_request_set_cursor_shape(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, request_set_cursor_shape);
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *ev = data;
	if (ev->device_type == WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER &&
	    server->seat->pointer_state.focused_client == ev->seat_client) {
		const char *name = wlr_cursor_shape_v1_name(ev->shape);
		wlr_cursor_set_xcursor(server->input.cursor, server->input.cursor_mgr,
				name ? name : "default");
	}
}

static void on_drag_icon_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_input *input = wl_container_of(listener, input, drag_icon_destroy);
	wl_list_remove(&input->drag_icon_destroy.link);
	wl_list_init(&input->drag_icon_destroy.link);
	il_outputs_damage_all(input->server);
}

static void on_drag_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_input *input = wl_container_of(listener, input, drag_destroy);
	wl_list_remove(&input->drag_destroy.link);
	wl_list_remove(&input->drag_icon_destroy.link);
	wl_list_init(&input->drag_icon_destroy.link);
	input->active_drag = NULL;
	il_outputs_damage_all(input->server);
}

static void on_request_start_drag(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, request_start_drag);
	struct il_server *server = input->server;
	struct wlr_seat_request_start_drag_event *ev = data;

	struct wlr_touch_point *point = NULL;
	if (wlr_seat_validate_pointer_grab_serial(server->seat, ev->origin, ev->serial)) {
		wlr_seat_start_pointer_drag(server->seat, ev->drag, ev->serial);
	} else if (wlr_seat_validate_touch_grab_serial(server->seat, ev->origin,
	                                               ev->serial, &point)) {
		wlr_seat_start_touch_drag(server->seat, ev->drag, ev->serial, point);
	} else {
		wlr_log(WLR_DEBUG, "Ignoring start_drag request with invalid serial");
		if (ev->drag->source) {
			wlr_data_source_destroy(ev->drag->source);
		}
	}
}

static void on_start_drag(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, start_drag);
	struct wlr_drag *drag = data;
	input->active_drag = drag;

	if (drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_TOUCH) {
		input->drag_touch_id = drag->touch_id;
		struct il_touch_slot *slot = il_touch_find_slot(input, drag->touch_id);
		if (slot) {
			input->drag_sx = slot->cur_sx;
			input->drag_sy = slot->cur_sy;
		}
	} else {
		input->drag_sx = input->cursor->x;
		input->drag_sy = input->cursor->y;
	}

	input->drag_destroy.notify = on_drag_destroy;
	wl_signal_add(&drag->events.destroy, &input->drag_destroy);

	wl_list_init(&input->drag_icon_destroy.link);
	if (drag->icon) {
		input->drag_icon_destroy.notify = on_drag_icon_destroy;
		wl_signal_add(&drag->icon->events.destroy, &input->drag_icon_destroy);
	}
	il_outputs_damage_all(input->server);
}

void il_input_refresh_drag_target(struct il_server *server, uint32_t time_msec)
{
	struct il_input *input = &server->input;
	if (!input->active_drag) {
		return;
	}
	double sub_x = 0.0, sub_y = 0.0;
	struct wlr_surface *hit = il_input_hit_test_screen_surface(
			server, input->drag_sx, input->drag_sy, &sub_x, &sub_y);

	if (input->active_drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_TOUCH) {
		if (hit) {
			wlr_seat_touch_point_focus(server->seat, hit, time_msec,
					input->drag_touch_id, sub_x, sub_y);
			wlr_seat_touch_notify_motion(server->seat, time_msec,
					input->drag_touch_id, sub_x, sub_y);
		} else {
			wlr_seat_touch_notify_clear_focus(server->seat, time_msec,
					input->drag_touch_id);
		}
	} else if (input->active_drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_POINTER) {
		if (hit) {
			wlr_seat_pointer_notify_enter(server->seat, hit, sub_x, sub_y);
			wlr_seat_pointer_notify_motion(server->seat, time_msec, sub_x, sub_y);
		} else {
			wlr_seat_pointer_clear_focus(server->seat);
		}
	}
}

bool il_input_edge_pan_step(struct il_server *server, int vp_w, int vp_h,
		double dt, uint32_t time_msec)
{
	struct il_input *input = &server->input;
	uint8_t prev_mask = input->edge_pan_mask;
	input->edge_pan_mask = 0;

	if (server->canvas.locked) {
		if (prev_mask != 0) {
			il_outputs_damage_all(server);
		}
		return false;
	}

	bool drag_dnd = (input->active_drag != NULL);
	bool drag_touch = (!drag_dnd && input->touch_mode == IL_TOUCH_VIEW_MOVE &&
			input->touch_grabbed_view != NULL);
	bool drag_ptr = (!drag_dnd && !drag_touch && input->cursor_mode == IL_CURSOR_MOVE_VIEW &&
			input->grabbed_view != NULL);
	bool drag_stylus = (!drag_dnd && !drag_touch && !drag_ptr &&
			input->stylus_grabbed_view != NULL);

	if (!drag_dnd && !drag_touch && !drag_ptr && !drag_stylus) {
		if (prev_mask != 0) {
			il_outputs_damage_all(server);
		}
		return false;
	}

	double esx = 0.0, esy = 0.0;
	if (drag_dnd) {
		esx = input->drag_sx;
		esy = input->drag_sy;
	} else if (drag_touch) {
		int cnt = 0;
		for (int i = 0; i < IL_MAX_TOUCH_POINTS; i++) {
			if (input->touch_slots[i].active) {
				esx += input->touch_slots[i].cur_sx;
				esy += input->touch_slots[i].cur_sy;
				cnt++;
			}
		}
		if (cnt == 0) {
			return false;
		}
		esx /= (double)cnt;
		esy /= (double)cnt;
	} else if (drag_ptr) {
		esx = input->cursor->x;
		esy = input->cursor->y;
	} else {
		esx = input->stylus_sx;
		esy = input->stylus_sy;
	}

	const double edge = 56.0;
	const double max_speed = 540.0;
	double vx = 0.0, vy = 0.0;
	uint8_t mask = 0;

	if (esx < edge) {
		vx = max_speed * (edge - esx) / edge;
		mask |= 1;
	} else if (esx > (double)vp_w - edge) {
		vx = -max_speed * (esx - ((double)vp_w - edge)) / edge;
		mask |= 2;
	}
	if (esy < edge) {
		vy = max_speed * (edge - esy) / edge;
		mask |= 4;
	} else if (esy > (double)vp_h - edge) {
		vy = -max_speed * (esy - ((double)vp_h - edge)) / edge;
		mask |= 8;
	}

	if (fabs(vx) <= 1.0 && fabs(vy) <= 1.0) {
		if (prev_mask != 0) {
			il_outputs_damage_all(server);
		}
		return false;
	}

	double cdt = (dt > 0.0 && dt < 0.05) ? dt : 0.016;
	il_canvas_pan_screen(&server->canvas, vx * cdt, vy * cdt);

	if (drag_dnd) {
		il_input_refresh_drag_target(server, time_msec);
	} else {
		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, esx, esy, &wx, &wy);
		if (drag_touch) {
			il_view_move_snapped(input->touch_grabbed_view,
					wx + input->touch_view_offset_wx,
					wy + input->touch_view_offset_wy);
		} else if (drag_ptr) {
			il_view_move_snapped(input->grabbed_view,
					wx - input->grab_wx, wy - input->grab_wy);
		} else {
			il_view_move_snapped(input->stylus_grabbed_view,
					wx + input->stylus_view_offset_wx,
					wy + input->stylus_view_offset_wy);
		}
	}

	input->edge_pan_mask = mask;
	return true;
}

static int on_widget_lp_timer(void *data)
{
	struct il_server *server = data;
	struct il_input *input = &server->input;
	if (!input->widget_lp_armed || input->touch_count != 1 ||
	    input->touch_mode != IL_TOUCH_CANVAS_PAN) {
		input->widget_lp_armed = false;
		return 0;
	}
	input->widget_lp_armed = false;
	input->tap_candidate = false;
	input->touch_mode = IL_TOUCH_WIDGET_EDIT;
	il_widgets_set_edit_mode(server, true);
	return 0;
}

static int on_scroll_snap_timer(void *data)
{
	struct il_server *server = data;
	il_view_snap_magnetic(server);
	return 0;
}

void il_input_init(struct il_server *server)
{
	struct il_input *input = &server->input;
	input->server = server;
	wl_list_init(&input->keyboards);
	wl_list_init(&input->tablets);
	input->widget_lp_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_widget_lp_timer, server);
	input->scroll_snap_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_scroll_snap_timer, server);
	input->hw_key_repeat_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_hw_key_repeat_timer, server);

	input->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(input->cursor, server->output_layout);
	input->cursor_mgr = wlr_xcursor_manager_create(NULL, 24);
	wlr_cursor_set_xcursor(input->cursor, input->cursor_mgr, "default");

	input->cursor_motion.notify = on_cursor_motion;
	wl_signal_add(&input->cursor->events.motion, &input->cursor_motion);

	input->cursor_motion_absolute.notify = on_cursor_motion_abs;
	wl_signal_add(&input->cursor->events.motion_absolute, &input->cursor_motion_absolute);

	input->cursor_button.notify = on_cursor_button;
	wl_signal_add(&input->cursor->events.button, &input->cursor_button);

	input->cursor_axis.notify = on_cursor_axis;
	wl_signal_add(&input->cursor->events.axis, &input->cursor_axis);

	input->cursor_frame.notify = on_cursor_frame;
	wl_signal_add(&input->cursor->events.frame, &input->cursor_frame);

	input->touch_down.notify = il_touch_on_down;
	wl_signal_add(&input->cursor->events.touch_down, &input->touch_down);

	input->touch_up.notify = il_touch_on_up;
	wl_signal_add(&input->cursor->events.touch_up, &input->touch_up);

	input->touch_motion.notify = il_touch_on_motion;
	wl_signal_add(&input->cursor->events.touch_motion, &input->touch_motion);

	input->touch_cancel.notify = il_touch_on_cancel;
	wl_signal_add(&input->cursor->events.touch_cancel, &input->touch_cancel);

	input->touch_frame.notify = il_touch_on_frame;
	wl_signal_add(&input->cursor->events.touch_frame, &input->touch_frame);

	input->new_input.notify = on_new_input;
	wl_signal_add(&server->backend->events.new_input, &input->new_input);

	server->new_virtual_keyboard.notify = on_new_virtual_keyboard;
	wl_signal_add(&server->virtual_keyboard_mgr->events.new_virtual_keyboard,
			&server->new_virtual_keyboard);

	input->request_cursor.notify = on_request_cursor;
	wl_signal_add(&server->seat->events.request_set_cursor, &input->request_cursor);

	input->request_set_selection.notify = on_request_set_selection;
	wl_signal_add(&server->seat->events.request_set_selection, &input->request_set_selection);

	input->request_set_primary_selection.notify = on_request_set_primary_selection;
	wl_signal_add(&server->seat->events.request_set_primary_selection,
			&input->request_set_primary_selection);

	server->request_set_cursor_shape.notify = on_request_set_cursor_shape;
	wl_signal_add(&server->cursor_shape_mgr->events.request_set_shape,
			&server->request_set_cursor_shape);

	input->request_start_drag.notify = on_request_start_drag;
	wl_signal_add(&server->seat->events.request_start_drag, &input->request_start_drag);

	input->start_drag.notify = on_start_drag;
	wl_signal_add(&server->seat->events.start_drag, &input->start_drag);

	/* Initialize fallback virtual keyboard so built-in OSK works without physical keyboard */
	static const struct wlr_keyboard_impl fallback_kb_impl = {0};
	wlr_keyboard_init(&input->fallback_kb, &fallback_kb_impl, "infiniland-osk");
	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, NULL,
			XKB_KEYMAP_COMPILE_NO_FLAGS);
	wlr_keyboard_set_keymap(&input->fallback_kb, keymap);
	xkb_keymap_unref(keymap);
	xkb_context_unref(ctx);
	wlr_seat_set_keyboard(server->seat, &input->fallback_kb);
	wlr_seat_set_capabilities(server->seat,
			WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_TOUCH | WL_SEAT_CAPABILITY_KEYBOARD);
	input->fallback_kb_ready = true;
}

static void safe_remove_listener(struct wl_listener *l)
{
	if (l->link.prev && l->link.next) {
		wl_list_remove(&l->link);
		l->link.prev = NULL;
		l->link.next = NULL;
	}
}

void il_input_fini(struct il_server *server)
{
	struct il_input *input = &server->input;
	if (input->widget_lp_timer) {
		wl_event_source_remove(input->widget_lp_timer);
		input->widget_lp_timer = NULL;
	}
	if (input->scroll_snap_timer) {
		wl_event_source_remove(input->scroll_snap_timer);
		input->scroll_snap_timer = NULL;
	}
	if (input->hw_key_repeat_timer) {
		wl_event_source_remove(input->hw_key_repeat_timer);
		input->hw_key_repeat_timer = NULL;
	}

	safe_remove_listener(&input->cursor_motion);
	safe_remove_listener(&input->cursor_motion_absolute);
	safe_remove_listener(&input->cursor_button);
	safe_remove_listener(&input->cursor_axis);
	safe_remove_listener(&input->cursor_frame);
	safe_remove_listener(&input->touch_down);
	safe_remove_listener(&input->touch_up);
	safe_remove_listener(&input->touch_motion);
	safe_remove_listener(&input->touch_cancel);
	safe_remove_listener(&input->touch_frame);

	safe_remove_listener(&input->new_input);
	safe_remove_listener(&server->new_virtual_keyboard);
	safe_remove_listener(&input->request_cursor);
	safe_remove_listener(&input->request_set_selection);
	safe_remove_listener(&input->request_set_primary_selection);
	safe_remove_listener(&server->request_set_cursor_shape);
	safe_remove_listener(&input->request_start_drag);
	safe_remove_listener(&input->start_drag);

	if (input->cursor_mgr) {
		wlr_xcursor_manager_destroy(input->cursor_mgr);
		input->cursor_mgr = NULL;
	}
	if (input->cursor) {
		wlr_cursor_destroy(input->cursor);
		input->cursor = NULL;
	}
	if (input->fallback_kb_ready) {
		wlr_keyboard_finish(&input->fallback_kb);
		input->fallback_kb_ready = false;
	}
}
