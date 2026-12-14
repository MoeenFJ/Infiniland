#include "infiniland/input.h"
#include "infiniland/canvas.h"
#include "infiniland/launcher.h"
#include "infiniland/layer.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/power_panel.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/text_input.h"
#include "infiniland/view.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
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

static bool trigger_hud_action(struct il_server *server, enum il_hud_action action)
{
	switch (action) {
	case IL_HUD_LAUNCHER:
		il_power_panel_close(server);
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
		il_output_rotate_cw(il_output_primary(server));
		return true;
	case IL_HUD_OSK:
		il_osk_toggle(server);
		return true;
	case IL_HUD_POWER:
		il_launcher_close(server);
		il_power_panel_toggle(server);
		return true;
	default:
		return false;
	}
}

static bool primary_viewport(struct il_server *server, int *vp_w, int *vp_h)
{
	struct il_output *output = il_output_primary(server);
	if (!output) {
		return false;
	}
	il_output_logical_size(output, vp_w, vp_h);
	return true;
}

static void touch_norm_to_screen(struct il_input *input, struct wlr_touch *touch,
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
	wlr_cursor_absolute_to_layout_coords(input->cursor,
			touch ? &touch->base : NULL, tx, ty, sx, sy);
}

static struct il_touch_slot *find_touch_slot(struct il_input *input, int32_t id)
{
	for (int i = 0; i < IL_MAX_TOUCH_POINTS; i++) {
		if (input->touch_slots[i].active && input->touch_slots[i].id == id) {
			return &input->touch_slots[i];
		}
	}
	return NULL;
}

static struct il_touch_slot *alloc_touch_slot(struct il_input *input, int32_t id)
{
	struct il_touch_slot *existing = find_touch_slot(input, id);
	if (existing) {
		return existing;
	}
	for (int i = 0; i < IL_MAX_TOUCH_POINTS; i++) {
		if (!input->touch_slots[i].active) {
			input->touch_slots[i].active = true;
			input->touch_slots[i].id = id;
			input->touch_count++;
			return &input->touch_slots[i];
		}
	}
	return NULL;
}

static void free_touch_slot(struct il_input *input, int32_t id)
{
	struct il_touch_slot *slot = find_touch_slot(input, id);
	if (slot) {
		slot->active = false;
		if (input->touch_count > 0) {
			input->touch_count--;
		}
	}
}

static int collect_active_slots(struct il_input *input,
		struct il_touch_slot *out[IL_MAX_TOUCH_POINTS])
{
	int n = 0;
	for (int i = 0; i < IL_MAX_TOUCH_POINTS; i++) {
		if (input->touch_slots[i].active) {
			out[n++] = &input->touch_slots[i];
		}
	}
	return n;
}

static void cancel_all_client_touches(struct il_input *input)
{
	struct wlr_seat *seat = input->server->seat;
	for (int i = 0; i < IL_MAX_TOUCH_POINTS; i++) {
		if (!input->touch_slots[i].active) {
			continue;
		}
		struct wlr_touch_point *pt = wlr_seat_touch_get_point(seat, input->touch_slots[i].id);
		if (pt && pt->client) {
			wlr_seat_touch_notify_cancel(seat, pt->client);
		}
	}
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
		if (focused) {
			struct wlr_xdg_toplevel *tl = wlr_xdg_toplevel_try_from_wlr_surface(focused);
			if (tl) {
				wlr_xdg_toplevel_send_close(tl);
			}
		}
		return true;
	}
	case XKB_KEY_0:
		il_canvas_fly_to(&server->canvas, 0.0, 0.0, 1.0);
		il_outputs_damage_all(server);
		return true;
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
		primary_viewport(server, &vp_w, &vp_h);
		il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
				vp_w * 0.5, vp_h * 0.5, 1.15);
		il_outputs_damage_all(server);
		return true;
	}
	case XKB_KEY_minus: {
		int vp_w = 1280, vp_h = 800;
		primary_viewport(server, &vp_w, &vp_h);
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

static void on_keyboard_key(struct wl_listener *listener, void *data)
{
	struct il_keyboard *kb = wl_container_of(listener, kb, key);
	struct il_server *server = kb->server;
	struct wlr_keyboard_key_event *event = data;

	uint32_t keycode = event->keycode + 8;
	const xkb_keysym_t *syms = NULL;
	int nsyms = xkb_state_key_get_syms(kb->wlr_keyboard->xkb_state, keycode, &syms);

	bool handled = false;
	uint32_t mods = wlr_keyboard_get_modifiers(kb->wlr_keyboard);
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		for (int i = 0; i < nsyms; i++) {
			if (syms[i] == XKB_KEY_XF86PowerOff) {
				il_system_suspend(server);
				handled = true;
				break;
			}
		}
		if (!handled && (server->launcher.open || server->power_panel.open || server->osk.open)) {
			for (int i = 0; i < nsyms; i++) {
				if (syms[i] == XKB_KEY_Escape) {
					il_launcher_close(server);
					il_power_panel_close(server);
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

static struct wlr_surface *hit_test_screen_surface(struct il_server *server,
		double sx, double sy, double *sub_x, double *sub_y)
{
	int vp_w = 1280, vp_h = 800;
	primary_viewport(server, &vp_w, &vp_h);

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

static bool is_resize_hit(enum il_chrome_hit hit)
{
	return hit == IL_CHROME_RESIZE_TL || hit == IL_CHROME_RESIZE_TR ||
	       hit == IL_CHROME_RESIZE_BL || hit == IL_CHROME_RESIZE_BR;
}

static void begin_view_resize(struct il_input *input, struct il_view *view,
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

	view->pin_right = (corner == IL_CHROME_RESIZE_TL || corner == IL_CHROME_RESIZE_BL);
	view->pin_bottom = (corner == IL_CHROME_RESIZE_TL || corner == IL_CHROME_RESIZE_TR);
	view->pinned_right_wx = vx + vw;
	view->pinned_bottom_wy = vy + vh;
}

static void apply_view_resize(struct il_input *input, struct il_view *view,
		double cur_wx, double cur_wy)
{
	double dx = cur_wx - input->grab_wx;
	double dy = cur_wy - input->grab_wy;
	int new_w = input->grab_geobox.width;
	int new_h = input->grab_geobox.height;

	if (input->resize_corner == IL_CHROME_RESIZE_TL ||
	    input->resize_corner == IL_CHROME_RESIZE_BL) {
		new_w -= (int)llround(dx);
	} else {
		new_w += (int)llround(dx);
	}

	if (input->resize_corner == IL_CHROME_RESIZE_TL ||
	    input->resize_corner == IL_CHROME_RESIZE_TR) {
		new_h -= (int)llround(dy);
	} else {
		new_h += (int)llround(dy);
	}

	if (new_w < 180) new_w = 180;
	if (new_h < 120) new_h = 120;
	wlr_xdg_toplevel_set_size(view->xdg_toplevel, new_w, new_h);
}

static void end_view_resize(struct il_view *view)
{
	if (view) {
		view->pin_right = false;
		view->pin_bottom = false;
	}
}

static bool hud_controls_visible(const struct il_server *server)
{
	return (server->canvas.zoom < IL_ZOOM_INTERACT_MIN) ||
	       server->launcher.open || server->power_panel.open;
}

static void process_cursor_motion(struct il_server *server, uint32_t time_msec)
{
	struct il_input *input = &server->input;
	int vp_w = 1280, vp_h = 800;
	primary_viewport(server, &vp_w, &vp_h);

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

	if (input->cursor_mode == IL_CURSOR_PAN_CANVAS) {
		il_canvas_pan_screen(&server->canvas, dsx, dsy);
		il_outputs_damage_all(server);
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);

	if (input->cursor_mode == IL_CURSOR_MOVE_VIEW && input->grabbed_view) {
		il_view_move_snapped(input->grabbed_view, wx - input->grab_wx, wy - input->grab_wy);
		return;
	}

	if (input->cursor_mode == IL_CURSOR_RESIZE_VIEW && input->grabbed_view) {
		apply_view_resize(input, input->grabbed_view, wx, wy);
		return;
	}

	double sub_x = 0.0, sub_y = 0.0;
	struct wlr_surface *surface = hit_test_screen_surface(server, sx, sy, &sub_x, &sub_y);

	if (surface) {
		wlr_seat_pointer_notify_enter(server->seat, surface, sub_x, sub_y);
		wlr_seat_pointer_notify_motion(server->seat, time_msec, sub_x, sub_y);
	} else {
		wlr_cursor_set_xcursor(input->cursor, input->cursor_mgr, "default");
		wlr_seat_pointer_clear_focus(server->seat);
	}
}

static void on_cursor_motion(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_motion);
	struct wlr_pointer_motion_event *ev = data;
	wlr_cursor_move(input->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
	process_cursor_motion(input->server, ev->time_msec);
}

static void on_cursor_motion_abs(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *ev = data;
	wlr_cursor_warp_absolute(input->cursor, &ev->pointer->base, ev->x, ev->y);
	process_cursor_motion(input->server, ev->time_msec);
}

static void on_cursor_button(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, cursor_button);
	struct il_server *server = input->server;
	struct wlr_pointer_button_event *ev = data;

	int vp_w = 1280, vp_h = 800;
	primary_viewport(server, &vp_w, &vp_h);
	double sx = input->cursor->x;
	double sy = input->cursor->y;

	if (ev->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		if (input->cursor_mode != IL_CURSOR_PASSTHROUGH) {
			bool was_pan = (input->cursor_mode == IL_CURSOR_PAN_CANVAS);
			bool was_move = (input->cursor_mode == IL_CURSOR_MOVE_VIEW);
			bool was_resize = (input->cursor_mode == IL_CURSOR_RESIZE_VIEW);
			if (was_resize) {
				end_view_resize(input->grabbed_view);
			}
			input->cursor_mode = IL_CURSOR_PASSTHROUGH;
			input->grabbed_view = NULL;
			if (was_move) {
				il_view_clear_snap_guides(server);
			}
			if (was_pan) {
				il_view_snap_magnetic(server);
			}
			return;
		}
		wlr_seat_pointer_notify_button(server->seat, ev->time_msec, ev->button, ev->state);
		return;
	}

	/* Middle button or clicking empty canvas with left button pans canvas */
	if (ev->button == BTN_MIDDLE) {
		il_canvas_stop_motion(&server->canvas);
		input->cursor_mode = IL_CURSOR_PAN_CANVAS;
		return;
	}

	if (ev->button == BTN_LEFT && server->osk.open &&
	    il_osk_handle_click(server, vp_w, vp_h, sx, sy, ev->time_msec)) {
		return;
	}
	double jump_wx, jump_wy;
	if (ev->button == BTN_LEFT && hud_controls_visible(server) &&
	    trigger_hud_action(server, il_render_hud_hit_test(vp_w, vp_h, sx, sy))) {
		return;
	}
	if (ev->button == BTN_LEFT && server->launcher.open &&
	    il_launcher_handle_tap(server, vp_w, vp_h, sx, sy)) {
		return;
	}
	if (ev->button == BTN_LEFT && server->power_panel.open &&
	    il_power_panel_handle_tap(server, vp_w, vp_h, sx, sy)) {
		return;
	}
	if (ev->button == BTN_LEFT && hud_controls_visible(server) &&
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
			wlr_xdg_toplevel_send_close(view->xdg_toplevel);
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
		if (ev->button == BTN_LEFT && is_resize_hit(hit)) {
			input->grabbed_view = view;
			input->cursor_mode = IL_CURSOR_RESIZE_VIEW;
			begin_view_resize(input, view, hit, wx, wy);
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
	primary_viewport(server, &vp_w, &vp_h);

	if (server->launcher.open && ev->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		il_launcher_scroll(server, -ev->delta * 2.5);
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h,
			input->cursor->x, input->cursor->y, &wx, &wy);

	bool over_view = il_view_at(server, wx, wy, NULL, NULL, NULL) != NULL;
	if ((mods & (WLR_MODIFIER_LOGO | WLR_MODIFIER_CTRL)) || !over_view) {
		if (ev->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
			double factor = (ev->delta < 0) ? 1.10 : (1.0 / 1.10);
			il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
					input->cursor->x, input->cursor->y, factor);
			il_canvas_apply_zoom_detent(&server->canvas);
			if (input->scroll_snap_timer) {
				wl_event_source_timer_update(input->scroll_snap_timer, 250);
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

/* ---------------- Touch-first multi-finger gesture engine ---------------- */

static void on_touch_down(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_down);
	struct il_server *server = input->server;
	struct wlr_touch_down_event *ev = data;

	double sx, sy;
	touch_norm_to_screen(input, ev->touch, ev->x, ev->y, &sx, &sy);

	struct il_touch_slot *slot = alloc_touch_slot(input, ev->touch_id);
	if (!slot) {
		return;
	}
	slot->start_sx = slot->cur_sx = slot->prev_sx = sx;
	slot->start_sy = slot->cur_sy = slot->prev_sy = sy;
	slot->down_msec = ev->time_msec;
	input->last_motion_msec = ev->time_msec;

	int vp_w = 1280, vp_h = 800;
	primary_viewport(server, &vp_w, &vp_h);

	/* 2 fingers: reserved for apps (native multi-touch scroll/pinch) */
	if (input->touch_count == 2) {
		if (input->touch_mode == IL_TOUCH_CLIENT && !input->active_drag) {
			double sub_x = 0.0, sub_y = 0.0;
			struct wlr_surface *surface = hit_test_screen_surface(
					server, sx, sy, &sub_x, &sub_y);
			if (surface) {
				wlr_seat_touch_notify_down(server->seat, surface,
						ev->time_msec, ev->touch_id, sub_x, sub_y);
			}
		}
		input->tap_candidate = false;
		return;
	}

	/* 3+ fingers anywhere: universal canvas pan & pinch-to-zoom */
	if (input->touch_count >= 3) {
		if (input->touch_mode == IL_TOUCH_CLIENT && !input->active_drag) {
			cancel_all_client_touches(input);
		}
		if (!input->active_drag) {
			il_canvas_stop_motion(&server->canvas);
			input->touch_mode = IL_TOUCH_CANVAS_PINCH;
			input->touch_vx = 0.0;
			input->touch_vy = 0.0;
		}
		input->tap_candidate = false;
		return;
	}

	/* Single-finger touch down */
	if (server->osk.open &&
	    il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, ev->time_msec)) {
		input->touch_mode = IL_TOUCH_OSK;
		input->tap_candidate = false;
		return;
	}
	if (hud_controls_visible(server) &&
	    trigger_hud_action(server, il_render_hud_hit_test(vp_w, vp_h, sx, sy))) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (server->launcher.open) {
		input->touch_mode = IL_TOUCH_LAUNCHER;
		input->tap_candidate = true;
		return;
	}
	if (server->power_panel.open) {
		input->touch_mode = IL_TOUCH_POWER_PANEL;
		input->tap_candidate = true;
		return;
	}
	double jump_wx, jump_wy;
	if (hud_controls_visible(server) &&
	    il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
		input->touch_mode = IL_TOUCH_MINIMAP;
		il_canvas_fly_to(&server->canvas, jump_wx, jump_wy, server->canvas.zoom);
		il_outputs_damage_all(server);
		return;
	}

	struct il_output *output = il_output_primary(server);
	struct wlr_surface *surface = NULL;
	double sub_x = 0.0, sub_y = 0.0;

	if (output) {
		surface = il_layer_surface_at(output, sx, sy, &sub_x, &sub_y, true);
	}
	if (surface) {
		input->touch_mode = IL_TOUCH_CLIENT;
		wlr_seat_touch_notify_down(server->seat, surface, ev->time_msec,
				ev->touch_id, sub_x, sub_y);
		return;
	}

	/* Bottom-edge swipe up gesture to toggle OSK */
	if (sy >= (double)vp_h - 24.0) {
		input->touch_mode = IL_TOUCH_BOTTOM_EDGE;
		input->tap_candidate = false;
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
	enum il_chrome_hit hit = IL_CHROME_NONE;
	struct il_view *view = il_view_hit_test(server, wx, wy, &hit, &surface, &sub_x, &sub_y);
	if (view) {
		il_view_focus(view);
		if (hit == IL_CHROME_CLOSE) {
			wlr_xdg_toplevel_send_close(view->xdg_toplevel);
			input->touch_mode = IL_TOUCH_IDLE;
			return;
		}
		if (hit == IL_CHROME_MAXIMIZE) {
			il_view_toggle_maximize(view);
			input->touch_mode = IL_TOUCH_IDLE;
			return;
		}
		if (hit == IL_CHROME_DRAG) {
			input->touch_mode = IL_TOUCH_VIEW_MOVE;
			input->touch_grabbed_view = view;
			input->touch_view_offset_wx = view->wx - wx;
			input->touch_view_offset_wy = view->wy - wy;
			input->tap_candidate = (server->canvas.zoom < IL_ZOOM_INTERACT_MIN);
			return;
		}
		if (is_resize_hit(hit)) {
			input->touch_mode = IL_TOUCH_VIEW_RESIZE;
			input->touch_grabbed_view = view;
			begin_view_resize(input, view, hit, wx, wy);
			return;
		}
		if (surface) {
			input->touch_mode = IL_TOUCH_CLIENT;
			wlr_seat_touch_notify_down(server->seat, surface, ev->time_msec,
					ev->touch_id, sub_x, sub_y);
			return;
		}
	}

	/* Empty canvas: single-finger pan + double-tap reset candidate */
	il_canvas_stop_motion(&server->canvas);
	input->touch_mode = IL_TOUCH_CANVAS_PAN;
	input->touch_vx = 0.0;
	input->touch_vy = 0.0;
	input->tap_candidate = true;
}

static void on_touch_motion(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_motion);
	struct il_server *server = input->server;
	struct wlr_touch_motion_event *ev = data;

	struct il_touch_slot *slot = find_touch_slot(input, ev->touch_id);
	if (!slot) {
		return;
	}

	double sx, sy;
	touch_norm_to_screen(input, ev->touch, ev->x, ev->y, &sx, &sy);
	slot->prev_sx = slot->cur_sx;
	slot->prev_sy = slot->cur_sy;
	slot->cur_sx = sx;
	slot->cur_sy = sy;

	int vp_w = 1280, vp_h = 800;
	primary_viewport(server, &vp_w, &vp_h);

	double dt = (double)(ev->time_msec - input->last_motion_msec) * 1e-3;
	input->last_motion_msec = ev->time_msec;

	if (input->active_drag &&
	    input->active_drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_TOUCH &&
	    ev->touch_id == input->drag_touch_id) {
		input->drag_sx = sx;
		input->drag_sy = sy;
		double sub_x = 0.0, sub_y = 0.0;
		struct wlr_surface *hit = hit_test_screen_surface(server, sx, sy, &sub_x, &sub_y);
		if (hit) {
			wlr_seat_touch_point_focus(server->seat, hit, ev->time_msec,
					ev->touch_id, sub_x, sub_y);
			wlr_seat_touch_notify_motion(server->seat, ev->time_msec,
					ev->touch_id, sub_x, sub_y);
		} else {
			wlr_seat_touch_notify_clear_focus(server->seat, ev->time_msec, ev->touch_id);
		}
		il_outputs_damage_all(server);
		return;
	}

	if (input->touch_mode == IL_TOUCH_CLIENT) {
		struct wlr_touch_point *pt = wlr_seat_touch_get_point(server->seat, ev->touch_id);
		if (pt && pt->surface) {
			double sub_x = 0.0, sub_y = 0.0;
			struct wlr_surface *hit = hit_test_screen_surface(server, sx, sy, &sub_x, &sub_y);
			if (hit == pt->surface) {
				wlr_seat_touch_notify_motion(server->seat, ev->time_msec,
						ev->touch_id, sub_x, sub_y);
				return;
			}

			double wx, wy;
			il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
			struct wlr_surface *root = wlr_surface_get_root_surface(pt->surface);
			struct wlr_xdg_toplevel *tl = wlr_xdg_toplevel_try_from_wlr_surface(root);
			if (tl) {
				struct il_view *owner;
				wl_list_for_each(owner, &server->views, link) {
					if (owner->xdg_toplevel == tl) {
						wlr_seat_touch_notify_motion(server->seat, ev->time_msec,
								ev->touch_id, wx - owner->wx, wy - owner->wy);
						break;
					}
				}
			}
		}
		return;
	}

	if (input->touch_mode == IL_TOUCH_LAUNCHER) {
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		il_launcher_scroll(server, slot->cur_sy - slot->prev_sy);
		return;
	}

	if (input->touch_mode == IL_TOUCH_POWER_PANEL) {
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 18.0) {
			input->tap_candidate = false;
		}
		return;
	}

	if (input->touch_mode == IL_TOUCH_BOTTOM_EDGE) {
		return;
	}

	if (input->touch_mode == IL_TOUCH_MINIMAP) {
		double jump_wx, jump_wy;
		if (il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
			server->canvas.cam_x = jump_wx;
			server->canvas.cam_y = jump_wy;
			server->canvas.animating = false;
			il_outputs_damage_all(server);
		}
		return;
	}

	if (input->touch_mode == IL_TOUCH_CANVAS_PAN) {
		double dsx = slot->cur_sx - slot->prev_sx;
		double dsy = slot->cur_sy - slot->prev_sy;
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		il_canvas_pan_screen(&server->canvas, dsx, dsy);
		if (dt > 0.001 && dt < 0.2) {
			double inst_vx = dsx / dt;
			double inst_vy = dsy / dt;
			input->touch_vx = input->touch_vx * 0.65 + inst_vx * 0.35;
			input->touch_vy = input->touch_vy * 0.65 + inst_vy * 0.35;
		}
		il_outputs_damage_all(server);
		return;
	}

	if (input->touch_mode == IL_TOUCH_CANVAS_PINCH) {
		struct il_touch_slot *slots[IL_MAX_TOUCH_POINTS];
		int n = collect_active_slots(input, slots);
		if (n < 2) {
			return;
		}

		double prev_cx = 0.0, prev_cy = 0.0;
		double cur_cx = 0.0, cur_cy = 0.0;
		for (int i = 0; i < n; i++) {
			prev_cx += slots[i]->prev_sx;
			prev_cy += slots[i]->prev_sy;
			cur_cx += slots[i]->cur_sx;
			cur_cy += slots[i]->cur_sy;
		}
		prev_cx /= (double)n;
		prev_cy /= (double)n;
		cur_cx /= (double)n;
		cur_cy /= (double)n;

		double prev_spread = 0.0, cur_spread = 0.0;
		for (int i = 0; i < n; i++) {
			prev_spread += hypot(slots[i]->prev_sx - prev_cx, slots[i]->prev_sy - prev_cy);
			cur_spread += hypot(slots[i]->cur_sx - cur_cx, slots[i]->cur_sy - cur_cy);
		}
		prev_spread /= (double)n;
		cur_spread /= (double)n;

		double dsx = cur_cx - prev_cx;
		double dsy = cur_cy - prev_cy;
		il_canvas_pan_screen(&server->canvas, dsx, dsy);
		if (prev_spread > 14.0 && cur_spread > 14.0) {
			il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
					cur_cx, cur_cy, cur_spread / prev_spread);
		}
		if (dt > 0.001 && dt < 0.2) {
			double inst_vx = dsx / dt;
			double inst_vy = dsy / dt;
			input->touch_vx = input->touch_vx * 0.65 + inst_vx * 0.35;
			input->touch_vy = input->touch_vy * 0.65 + inst_vy * 0.35;
		}

		for (int i = 0; i < n; i++) {
			slots[i]->prev_sx = slots[i]->cur_sx;
			slots[i]->prev_sy = slots[i]->cur_sy;
		}

		il_outputs_damage_all(server);
		return;
	}

	if (input->touch_mode == IL_TOUCH_OSK) {
		return;
	}

	if (input->touch_mode == IL_TOUCH_VIEW_MOVE && input->touch_grabbed_view) {
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		struct il_touch_slot *slots[IL_MAX_TOUCH_POINTS];
		int n = collect_active_slots(input, slots);
		double cx = 0.0, cy = 0.0;
		for (int i = 0; i < n; i++) {
			cx += slots[i]->cur_sx;
			cy += slots[i]->cur_sy;
		}
		cx /= (double)n;
		cy /= (double)n;

		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, cx, cy, &wx, &wy);
		il_view_move_snapped(input->touch_grabbed_view,
				wx + input->touch_view_offset_wx,
				wy + input->touch_view_offset_wy);
		return;
	}

	if (input->touch_mode == IL_TOUCH_VIEW_RESIZE && input->touch_grabbed_view) {
		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
		apply_view_resize(input, input->touch_grabbed_view, wx, wy);
	}
}

static void on_touch_up(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_up);
	struct il_server *server = input->server;
	struct wlr_touch_up_event *ev = data;

	struct il_touch_slot *slot = find_touch_slot(input, ev->touch_id);
	double up_sx = slot ? slot->cur_sx : 0.0;
	double up_sy = slot ? slot->cur_sy : 0.0;

	if (input->touch_mode == IL_TOUCH_CLIENT) {
		wlr_seat_touch_notify_up(server->seat, ev->time_msec, ev->touch_id);
	}

	free_touch_slot(input, ev->touch_id);

	if (input->touch_count == 0) {
		if (input->touch_mode == IL_TOUCH_OSK) {
			il_osk_handle_touch_up(server, ev->time_msec);
		} else if (input->touch_mode == IL_TOUCH_VIEW_MOVE) {
			il_view_clear_snap_guides(server);
			if (input->tap_candidate && input->touch_grabbed_view) {
				uint32_t gap = ev->time_msec - input->last_view_tap_msec;
				if (gap < 350 && input->last_view_tap_ptr == input->touch_grabbed_view) {
					double vx, vy, vw, vh;
					il_view_get_world_box(input->touch_grabbed_view, &vx, &vy, &vw, &vh);
					il_canvas_fly_to(&server->canvas,
							vx + vw * 0.5, vy + vh * 0.5, 1.0);
					il_outputs_damage_all(server);
					input->last_view_tap_msec = 0;
					input->last_view_tap_ptr = NULL;
				} else {
					input->last_view_tap_msec = ev->time_msec;
					input->last_view_tap_ptr = input->touch_grabbed_view;
				}
			}
		} else if (input->touch_mode == IL_TOUCH_VIEW_RESIZE) {
			end_view_resize(input->touch_grabbed_view);
		} else if (input->touch_mode == IL_TOUCH_LAUNCHER && input->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			primary_viewport(server, &vp_w, &vp_h);
			il_launcher_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_POWER_PANEL && input->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			primary_viewport(server, &vp_w, &vp_h);
			il_power_panel_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_BOTTOM_EDGE && slot &&
		           (slot->start_sy - up_sy) > 42.0) {
			il_osk_toggle(server);
		} else if (input->touch_mode == IL_TOUCH_CANVAS_PAN) {
			if (input->tap_candidate) {
				uint32_t gap = ev->time_msec - input->last_canvas_tap_msec;
				double dist = hypot(up_sx - input->last_canvas_tap_sx,
						up_sy - input->last_canvas_tap_sy);
				if (gap < 320 && dist < 36.0) {
					/* Double-tap empty canvas: return to 1.0x zoom, or origin (0,0) */
					if (fabs(server->canvas.zoom - 1.0) > 0.05) {
						il_canvas_fly_to(&server->canvas,
								server->canvas.cam_x, server->canvas.cam_y, 1.0);
					} else {
						il_canvas_fly_to(&server->canvas, 0.0, 0.0, 1.0);
					}
					input->last_canvas_tap_msec = 0;
				} else {
					input->last_canvas_tap_msec = ev->time_msec;
					input->last_canvas_tap_sx = up_sx;
					input->last_canvas_tap_sy = up_sy;
				}
			} else {
				if (hypot(input->touch_vx, input->touch_vy) < 220.0) {
					il_view_snap_magnetic(server);
				} else {
					il_canvas_start_inertia(&server->canvas, input->touch_vx, input->touch_vy);
				}
			}
			il_outputs_damage_all(server);
		} else if (input->touch_mode == IL_TOUCH_CANVAS_PINCH) {
			if (!il_view_snap_magnetic(server)) {
				il_canvas_apply_zoom_detent(&server->canvas);
			}
			il_outputs_damage_all(server);
		}

		input->touch_mode = IL_TOUCH_IDLE;
		input->touch_grabbed_view = NULL;
		input->tap_candidate = false;
	} else if (input->touch_count == 1 && input->touch_mode == IL_TOUCH_CANVAS_PINCH) {
		/* Dropping from multi-finger canvas pinch to 1 finger continues pan without click */
		il_canvas_apply_zoom_detent(&server->canvas);
		input->touch_mode = IL_TOUCH_CANVAS_PAN;
		input->tap_candidate = false;
		input->touch_vx = 0.0;
		input->touch_vy = 0.0;
	} else if (input->touch_count >= 2 && input->touch_mode == IL_TOUCH_CANVAS_PINCH) {
		struct il_touch_slot *slots[IL_MAX_TOUCH_POINTS];
		int n = collect_active_slots(input, slots);
		for (int i = 0; i < n; i++) {
			slots[i]->prev_sx = slots[i]->cur_sx;
			slots[i]->prev_sy = slots[i]->cur_sy;
		}
	}
}

static void on_touch_cancel(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_cancel);
	struct wlr_touch_cancel_event *ev = data;
	if (input->touch_mode == IL_TOUCH_CLIENT) {
		struct wlr_touch_point *pt = wlr_seat_touch_get_point(input->server->seat, ev->touch_id);
		if (pt && pt->client) {
			wlr_seat_touch_notify_cancel(input->server->seat, pt->client);
		}
	}
	free_touch_slot(input, ev->touch_id);
	if (input->touch_count == 0) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->touch_grabbed_view = NULL;
	}
}

static void on_touch_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_input *input = wl_container_of(listener, input, touch_frame);
	if (input->touch_mode == IL_TOUCH_CLIENT) {
		wlr_seat_touch_notify_frame(input->server->seat);
	}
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
		/* Stylus (wlr_tablet_v2) hook reserved for next milestone */
		wlr_log(WLR_INFO, "Detected tablet/stylus device (pending Phase 2): %s",
				device->name);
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
		struct il_touch_slot *slot = find_touch_slot(input, drag->touch_id);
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
	struct wlr_surface *hit = hit_test_screen_surface(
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
	input->scroll_snap_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_scroll_snap_timer, server);

	input->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(input->cursor, server->output_layout);
	input->cursor_mgr = wlr_xcursor_manager_create(NULL, 24);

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

	input->touch_down.notify = on_touch_down;
	wl_signal_add(&input->cursor->events.touch_down, &input->touch_down);

	input->touch_up.notify = on_touch_up;
	wl_signal_add(&input->cursor->events.touch_up, &input->touch_up);

	input->touch_motion.notify = on_touch_motion;
	wl_signal_add(&input->cursor->events.touch_motion, &input->touch_motion);

	input->touch_cancel.notify = on_touch_cancel;
	wl_signal_add(&input->cursor->events.touch_cancel, &input->touch_cancel);

	input->touch_frame.notify = on_touch_frame;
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
	if (input->scroll_snap_timer) {
		wl_event_source_remove(input->scroll_snap_timer);
		input->scroll_snap_timer = NULL;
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
