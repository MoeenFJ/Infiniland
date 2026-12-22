#include "input_internal.h"
#include "infiniland/canvas.h"
#include "infiniland/launcher.h"
#include "infiniland/layer.h"
#include "infiniland/notes.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/overview.h"
#include "infiniland/persistence.h"
#include "infiniland/power_panel.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/network_panel.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/view.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_xdg_shell.h>

struct view_pos_entry {
	struct il_view *view;
	double cx;
	double cy;
	int row_band;
};

static int cmp_view_spatial(const void *pa, const void *pb)
{
	const struct view_pos_entry *a = pa;
	const struct view_pos_entry *b = pb;
	if (a->row_band != b->row_band) {
		return (a->row_band < b->row_band) ? -1 : 1;
	}
	if (fabs(a->cx - b->cx) > 1.0) {
		return (a->cx < b->cx) ? -1 : 1;
	}
	if (a->cy != b->cy) {
		return (a->cy < b->cy) ? -1 : 1;
	}
	return 0;
}

static void cycle_spatial_app(struct il_server *server, int dir)
{
	struct view_pos_entry entries[64];
	int count = 0;
	struct il_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (!il_view_is_visible(v) || count >= 64) {
			continue;
		}
		double wx, wy, ww, wh;
		il_view_get_world_box(v, &wx, &wy, &ww, &wh);
		double cx = wx + ww * 0.5;
		double cy = wy + wh * 0.5;
		entries[count++] = (struct view_pos_entry){
			.view = v,
			.cx = cx,
			.cy = cy,
			.row_band = (int)llround(cy / 450.0),
		};
	}
	if (count == 0) {
		return;
	}
	if (count == 1) {
		il_view_focus_frame(entries[0].view);
		return;
	}

	qsort(entries, (size_t)count, sizeof(entries[0]), cmp_view_spatial);

	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
	int cur = 0;
	bool found = false;
	for (int i = 0; i < count; i++) {
		if (focused && il_view_surface(entries[i].view) == focused) {
			cur = i;
			found = true;
			break;
		}
	}
	if (!found) {
		double best_d = 1e18;
		for (int i = 0; i < count; i++) {
			double d = hypot(entries[i].cx - server->canvas.cam_x,
					entries[i].cy - server->canvas.cam_y);
			if (d < best_d) {
				best_d = d;
				cur = i;
			}
		}
	}

	int next = (cur + count + dir) % count;
	il_view_focus_frame(entries[next].view);
}

static bool stylus_palm_rejected(const struct il_input *input, uint32_t now_msec)
{
	if (input->stylus_in_proximity || input->stylus_tip_down) {
		return true;
	}
	uint32_t ms = input->server->config.palm_reject_ms;
	if (input->stylus_last_active_msec != 0 &&
	    (int32_t)(now_msec - input->stylus_last_active_msec) >= 0 &&
	    (now_msec - input->stylus_last_active_msec) < ms) {
		return true;
	}
	return false;
}

struct il_touch_slot *il_touch_find_slot(struct il_input *input, int32_t id)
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
	struct il_touch_slot *existing = il_touch_find_slot(input, id);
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
	struct il_touch_slot *slot = il_touch_find_slot(input, id);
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

static void update_touch_velocity(struct il_input *input, double dsx, double dsy, double dt)
{
	if (dt > 0.001 && dt < 0.2) {
		input->touch_vx = input->touch_vx * 0.65 + (dsx / dt) * 0.35;
		input->touch_vy = input->touch_vy * 0.65 + (dsy / dt) * 0.35;
	}
}

static void handle_pinch_motion(struct il_input *input, int vp_w, int vp_h, double dt)
{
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
	struct il_server *server = input->server;
	il_canvas_pan_screen(&server->canvas, dsx, dsy);
	if (prev_spread > 14.0 && cur_spread > 14.0) {
		il_canvas_zoom_at(&server->canvas, vp_w, vp_h,
				cur_cx, cur_cy, cur_spread / prev_spread);
	}
	update_touch_velocity(input, dsx, dsy, dt);

	for (int i = 0; i < n; i++) {
		slots[i]->prev_sx = slots[i]->cur_sx;
		slots[i]->prev_sy = slots[i]->cur_sy;
	}
	il_outputs_damage_all(server);
}

static void handle_client_touch_motion(struct il_input *input,
		const struct wlr_touch_motion_event *ev, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_server *server = input->server;
	struct wlr_touch_point *pt = wlr_seat_touch_get_point(server->seat, ev->touch_id);
	if (!pt || !pt->surface) {
		return;
	}

	double sub_x = 0.0, sub_y = 0.0;
	struct wlr_surface *hit = il_input_hit_test_screen_surface(server, sx, sy, &sub_x, &sub_y);
	if (hit == pt->surface) {
		wlr_seat_touch_notify_motion(server->seat, ev->time_msec,
				ev->touch_id, sub_x, sub_y);
		return;
	}

	/* Double-tap world-space island banner in Unfocused mode to rename inline */
	if (il_canvas_is_unfocused(&server->canvas)) {
		static uint32_t s_last_bm_tap_msec = 0;
		static int s_last_bm_tap_idx = -1;
		int bm_idx = il_render_world_island_hit_test(server, vp_w, vp_h, sx, sy);
		if (bm_idx >= 0) {
			uint32_t gap = ev->time_msec - s_last_bm_tap_msec;
			if (s_last_bm_tap_idx == bm_idx && gap < 380) {
				server->canvas.editing_bookmark = bm_idx;
				snprintf(server->canvas.edit_buf, sizeof(server->canvas.edit_buf),
						"%s", server->canvas.bookmarks[bm_idx].name);
				if (!server->osk.open) {
					il_osk_builtin_toggle(server);
				}
				s_last_bm_tap_msec = 0;
				s_last_bm_tap_idx = -1;
				il_outputs_damage_all(server);
			} else {
				s_last_bm_tap_msec = ev->time_msec;
				s_last_bm_tap_idx = bm_idx;
			}
			input->touch_mode = IL_TOUCH_IDLE;
			input->tap_candidate = false;
			return;
		}
		if (server->canvas.editing_bookmark >= 0) {
			int ei = server->canvas.editing_bookmark;
			if (ei >= 0 && ei < IL_CANVAS_MAX_BOOKMARKS &&
			    server->canvas.bookmarks[ei].used &&
			    server->canvas.edit_buf[0] != '\0') {
				snprintf(server->canvas.bookmarks[ei].name,
						sizeof(server->canvas.bookmarks[ei].name),
						"%s", server->canvas.edit_buf);
				il_persistence_mark_dirty(server);
			}
			server->canvas.editing_bookmark = -1;
			il_outputs_damage_all(server);
		}
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
	struct il_view *owner = il_view_from_wlr_surface(server, pt->surface);
	if (owner) {
		wlr_seat_touch_notify_motion(server->seat, ev->time_msec,
				ev->touch_id, wx - owner->wx, wy - owner->wy);
	}
}

void il_touch_reject_palm(struct il_input *input, uint32_t now_msec)
{
	if (input->touch_count != 1 ||
	    (input->touch_mode != IL_TOUCH_CLIENT &&
	     input->touch_mode != IL_TOUCH_CANVAS_PAN)) {
		return;
	}
	struct il_touch_slot *slots[IL_MAX_TOUCH_POINTS];
	if (collect_active_slots(input, slots) != 1) {
		return;
	}
	uint32_t age = now_msec - slots[0]->down_msec;
	if ((int32_t)age < 0 || age > input->server->config.palm_reject_ms) {
		return;
	}
	if (input->touch_mode == IL_TOUCH_CLIENT) {
		cancel_all_client_touches(input);
	}
	slots[0]->active = false;
	input->touch_count = 0;
	input->touch_mode = IL_TOUCH_IDLE;
	input->touch_grabbed_view = NULL;
	input->tap_candidate = false;
}

void il_touch_on_down(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_down);
	struct il_server *server = input->server;
	struct wlr_touch_down_event *ev = data;

	if (stylus_palm_rejected(input, ev->time_msec)) {
		return;
	}

	double sx, sy;
	il_input_norm_to_screen(input, ev->touch ? &ev->touch->base : NULL,
			ev->x, ev->y, &sx, &sy);

	struct il_touch_slot *slot = alloc_touch_slot(input, ev->touch_id);
	if (!slot) {
		return;
	}
	slot->start_sx = slot->cur_sx = slot->prev_sx = sx;
	slot->start_sy = slot->cur_sy = slot->prev_sy = sy;
	slot->down_msec = ev->time_msec;
	input->last_motion_msec = ev->time_msec;

	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);

	if (il_system_notify_activity(server, true)) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}

	/* Lockscreen captures all touch input (except OSK when password view opened it) */
	if (server->lockscreen.locked) {
		if (input->touch_count == 1) {
			if (server->osk.open &&
			    il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, ev->time_msec)) {
				input->touch_mode = IL_TOUCH_OSK;
				input->tap_candidate = false;
				return;
			}
			input->touch_mode = IL_TOUCH_LOCKSCREEN;
			il_lockscreen_handle_touch_down(server, vp_w, vp_h, sx, sy);
		}
		return;
	}

	/* Widget Edit Mode captures touches for dragging widgets onto fine grid */
	if (server->widgets.edit_mode) {
		int vp_w2 = vp_w, vp_h2 = vp_h;
		if (input->touch_count == 1) {
			il_widgets_handle_down(server, vp_w2, vp_h2, sx, sy);
			input->touch_mode = IL_TOUCH_WIDGET_EDIT;
		}
		input->tap_candidate = false;
		return;
	}

	/* All-Windows Overview is modal: ignore 2/3-finger canvas zoom & pan while active. */
	if (server->overview.active) {
		if (input->touch_count == 1) {
			input->touch_mode = IL_TOUCH_OVERVIEW;
			input->tap_candidate = true;
			il_overview_handle_motion(server, sx, sy);
		} else {
			input->tap_candidate = false;
		}
		return;
	}

	/* 2 fingers: zoom/pan in Unfocused mode; reserved for apps in Focus mode */
	if (input->touch_count == 2) {
		if (il_canvas_is_unfocused(&server->canvas) &&
		    input->touch_mode != IL_TOUCH_OSK &&
		    input->touch_mode != IL_TOUCH_LAUNCHER &&
		    input->touch_mode != IL_TOUCH_POWER_PANEL &&
		    !input->active_drag) {
			if (input->touch_mode == IL_TOUCH_CLIENT) {
				cancel_all_client_touches(input);
			} else if (input->touch_mode == IL_TOUCH_VIEW_MOVE) {
				il_view_clear_snap_guides(server);
			}
			il_canvas_stop_motion(&server->canvas);
			input->touch_mode = IL_TOUCH_CANVAS_PINCH;
			input->touch_grabbed_view = NULL;
			input->touch_vx = 0.0;
			input->touch_vy = 0.0;
		} else if (input->touch_mode == IL_TOUCH_CLIENT && !input->active_drag) {
			double sub_x = 0.0, sub_y = 0.0;
			struct wlr_surface *surface = il_input_hit_test_screen_surface(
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
	if (il_server_hud_visible(server) &&
	    il_input_trigger_hud_action(server, il_render_hud_hit_test(vp_w, vp_h, sx, sy))) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (il_server_hud_visible(server) &&
	    (il_render_ink_toolbar_handle_tap(server, vp_w, sx, sy) ||
	     il_render_islands_handle_tap(server, vp_w, sx, sy))) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	{
		enum il_hud_control ctrl = il_render_controls_hit_test(server, vp_w, vp_h, sx, sy);
		if (ctrl == IL_CTRL_MUTE) {
			il_system_toggle_mute(server);
			input->touch_mode = IL_TOUCH_IDLE;
			input->tap_candidate = false;
			il_outputs_damage_all(server);
			return;
		}
		if (ctrl == IL_CTRL_VOLUME || ctrl == IL_CTRL_BRIGHTNESS) {
			input->touch_mode = IL_TOUCH_HUD_SLIDER;
			input->active_slider = (int)ctrl;
			input->tap_candidate = false;
			il_render_controls_drag(server, vp_w, vp_h, ctrl, sx, false);
			return;
		}
	}
	if (il_launcher_dock_handle_tap(server, vp_w, vp_h, sx, sy)) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (il_widgets_handle_down(server, vp_w, vp_h, sx, sy)) {
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (il_render_caffeine_hit_test(server, vp_w, sx, sy)) {
		il_system_cycle_caffeine(server);
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (il_network_panel_button_hit_test(server, vp_w, sx, sy)) {
		il_launcher_close(server);
		il_power_panel_close(server);
		il_bluetooth_panel_close(server);
		il_network_panel_toggle(server);
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (il_bluetooth_panel_button_hit_test(server, vp_w, sx, sy)) {
		il_launcher_close(server);
		il_power_panel_close(server);
		il_network_panel_close(server);
		il_bluetooth_panel_toggle(server);
		input->touch_mode = IL_TOUCH_IDLE;
		input->tap_candidate = false;
		return;
	}
	if (server->network_panel.open) {
		input->touch_mode = IL_TOUCH_NET_PANEL;
		input->tap_candidate = true;
		return;
	}
	if (server->bluetooth_panel.open) {
		input->touch_mode = IL_TOUCH_BT_PANEL;
		input->tap_candidate = true;
		return;
	}
	if (server->launcher.open) {
		server->launcher.inertia_active = false;
		server->launcher.scroll_vel = 0.0;
		input->touch_mode = IL_TOUCH_LAUNCHER;
		input->touch_vx = 0.0;
		input->touch_vy = 0.0;
		input->tap_candidate = true;
		return;
	}
	if (server->power_panel.open) {
		input->touch_mode = IL_TOUCH_POWER_PANEL;
		input->tap_candidate = true;
		return;
	}
	double jump_wx, jump_wy;
	if (il_server_hud_visible(server) &&
	    il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
		input->touch_mode = IL_TOUCH_MINIMAP;
		il_canvas_fly_to(&server->canvas, jump_wx, jump_wy, server->canvas.zoom);
		il_outputs_damage_all(server);
		return;
	}

	/* Android-style bottom gesture pill (Focus mode only): swipe L/R cycles apps, up unfocuses/overview */
	if (!server->osk.open && il_canvas_is_focused(&server->canvas)) {
		struct wlr_box pill = il_render_gesture_pill_box(server, vp_w, vp_h);
		if (sx >= pill.x && sx <= pill.x + pill.width &&
		    sy >= pill.y && sy <= pill.y + pill.height) {
			input->touch_mode = IL_TOUCH_GESTURE_PILL;
			input->pill_drag_dy = 0.0;
			input->tap_candidate = false;
			il_outputs_damage_all(server);
			return;
		}
	}

	/* Left/right side-edge inward swipe gesture: focused cycles apps, unfocused cycles islands */
	double edge_zone = fmax(12.0, server->config.edge_swipe_zone);
	if (sy >= 74.0 && sy <= (double)vp_h - 66.0 && !server->whiteboard.ink_mode &&
	    (sx <= edge_zone || sx >= (double)vp_w - edge_zone)) {
		input->touch_mode = IL_TOUCH_SIDE_EDGE;
		input->side_edge_dir = (sx <= edge_zone) ? -1 : 1;
		input->edge_swipe_progress = 0.0;
		input->tap_candidate = false;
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

	/* Bottom-edge swipe up gesture to open launcher / overview (when unfocused) */
	double bzone = fmax(12.0, server->config.bottom_edge_zone);
	if (sy >= (double)vp_h - bzone) {
		input->touch_mode = IL_TOUCH_BOTTOM_EDGE;
		input->tap_candidate = false;
		return;
	}

	/* Double-tap world-space island banner in Unfocused mode to rename inline */
	if (il_canvas_is_unfocused(&server->canvas)) {
		static uint32_t s_last_bm_tap_msec = 0;
		static int s_last_bm_tap_idx = -1;
		int bm_idx = il_render_world_island_hit_test(server, vp_w, vp_h, sx, sy);
		if (bm_idx >= 0) {
			uint32_t gap = ev->time_msec - s_last_bm_tap_msec;
			if (s_last_bm_tap_idx == bm_idx && gap < 380) {
				server->canvas.editing_bookmark = bm_idx;
				snprintf(server->canvas.edit_buf, sizeof(server->canvas.edit_buf),
						"%s", server->canvas.bookmarks[bm_idx].name);
				if (!server->osk.open) {
					il_osk_builtin_toggle(server);
				}
				s_last_bm_tap_msec = 0;
				s_last_bm_tap_idx = -1;
				il_outputs_damage_all(server);
			} else {
				s_last_bm_tap_msec = ev->time_msec;
				s_last_bm_tap_idx = bm_idx;
			}
			input->touch_mode = IL_TOUCH_IDLE;
			input->tap_candidate = false;
			return;
		}
		if (server->canvas.editing_bookmark >= 0) {
			int ei = server->canvas.editing_bookmark;
			if (ei >= 0 && ei < IL_CANVAS_MAX_BOOKMARKS &&
			    server->canvas.bookmarks[ei].used &&
			    server->canvas.edit_buf[0] != '\0') {
				snprintf(server->canvas.bookmarks[ei].name,
						sizeof(server->canvas.bookmarks[ei].name),
						"%s", server->canvas.edit_buf);
				il_persistence_mark_dirty(server);
			}
			server->canvas.editing_bookmark = -1;
			il_outputs_damage_all(server);
		}
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
	enum il_chrome_hit hit = IL_CHROME_NONE;
	struct il_view *view = il_view_hit_test(server, wx, wy, &hit, &surface, &sub_x, &sub_y);
	if (view) {
		il_view_focus(view);
		if (hit == IL_CHROME_CLOSE) {
			il_view_send_close(view);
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
			input->tap_candidate = il_canvas_is_unfocused(&server->canvas);
			return;
		}
		if (il_input_is_resize_hit(hit)) {
			input->touch_mode = IL_TOUCH_VIEW_RESIZE;
			input->touch_grabbed_view = view;
			il_input_begin_view_resize(input, view, hit, wx, wy);
			return;
		}
	}
	if (surface) {
		input->touch_mode = IL_TOUCH_CLIENT;
		wlr_seat_touch_notify_down(server->seat, surface, ev->time_msec,
				ev->touch_id, sub_x, sub_y);
		return;
	}

	/* Empty canvas: single-finger pan + long-press widget edit mode + double-tap reset candidate */
	il_canvas_stop_motion(&server->canvas);
	input->touch_mode = IL_TOUCH_CANVAS_PAN;
	input->touch_vx = 0.0;
	input->touch_vy = 0.0;
	input->tap_candidate = true;
	if (!server->whiteboard.ink_mode && il_server_hud_visible(server) && input->widget_lp_timer) {
		input->widget_lp_armed = true;
		wl_event_source_timer_update(input->widget_lp_timer, 550);
	}
}

void il_touch_on_motion(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_motion);
	struct il_server *server = input->server;
	struct wlr_touch_motion_event *ev = data;

	struct il_touch_slot *slot = il_touch_find_slot(input, ev->touch_id);
	if (!slot) {
		return;
	}

	double sx, sy;
	il_input_norm_to_screen(input, ev->touch ? &ev->touch->base : NULL,
			ev->x, ev->y, &sx, &sy);
	slot->prev_sx = slot->cur_sx;
	slot->prev_sy = slot->cur_sy;
	slot->cur_sx = sx;
	slot->cur_sy = sy;

	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);

	double dt = (double)(ev->time_msec - input->last_motion_msec) * 1e-3;
	input->last_motion_msec = ev->time_msec;

	if (input->active_drag &&
	    input->active_drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_TOUCH &&
	    ev->touch_id == input->drag_touch_id) {
		input->drag_sx = sx;
		input->drag_sy = sy;
		double sub_x = 0.0, sub_y = 0.0;
		struct wlr_surface *hit = il_input_hit_test_screen_surface(server, sx, sy, &sub_x, &sub_y);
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

	switch (input->touch_mode) {
	case IL_TOUCH_CLIENT:
		handle_client_touch_motion(input, ev, vp_w, vp_h, sx, sy);
		return;
	case IL_TOUCH_LAUNCHER: {
		double dy = slot->cur_sy - slot->prev_sy;
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		il_launcher_scroll(server, dy);
		update_touch_velocity(input, 0.0, dy, dt);
		return;
	}
	case IL_TOUCH_POWER_PANEL:
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 18.0) {
			input->tap_candidate = false;
		}
		return;
	case IL_TOUCH_NET_PANEL: {
		double dy = slot->cur_sy - slot->prev_sy;
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		il_network_panel_scroll(server, vp_w, vp_h, slot->cur_sx, dy);
		return;
	}
	case IL_TOUCH_BT_PANEL: {
		double dy = slot->cur_sy - slot->prev_sy;
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		il_bluetooth_panel_scroll(server, dy);
		return;
	}
	case IL_TOUCH_MINIMAP: {
		double jump_wx, jump_wy;
		if (il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
			server->canvas.cam_x = jump_wx;
			server->canvas.cam_y = jump_wy;
			server->canvas.animating = false;
			il_outputs_damage_all(server);
		}
		return;
	}
	case IL_TOUCH_CANVAS_PAN: {
		double dsx = slot->cur_sx - slot->prev_sx;
		double dsy = slot->cur_sy - slot->prev_sy;
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
			if (input->widget_lp_armed) {
				input->widget_lp_armed = false;
				if (input->widget_lp_timer) wl_event_source_timer_update(input->widget_lp_timer, 0);
			}
		}
		il_canvas_pan_screen(&server->canvas, dsx, dsy);
		update_touch_velocity(input, dsx, dsy, dt);
		il_outputs_damage_all(server);
		return;
	}
	case IL_TOUCH_CANVAS_PINCH:
		handle_pinch_motion(input, vp_w, vp_h, dt);
		return;
	case IL_TOUCH_VIEW_MOVE:
		if (!input->touch_grabbed_view) {
			return;
		}
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		{
			struct il_touch_slot *slots[IL_MAX_TOUCH_POINTS];
			int n = collect_active_slots(input, slots);
			double cx = 0.0, cy = 0.0;
			for (int i = 0; i < n; i++) {
				cx += slots[i]->cur_sx;
				cy += slots[i]->cur_sy;
			}
			cx /= (double)n;
			cy /= (double)n;

			/* Double-tap world-space island banner in Unfocused mode to rename inline */
	if (il_canvas_is_unfocused(&server->canvas)) {
		static uint32_t s_last_bm_tap_msec = 0;
		static int s_last_bm_tap_idx = -1;
		int bm_idx = il_render_world_island_hit_test(server, vp_w, vp_h, sx, sy);
		if (bm_idx >= 0) {
			uint32_t gap = ev->time_msec - s_last_bm_tap_msec;
			if (s_last_bm_tap_idx == bm_idx && gap < 380) {
				server->canvas.editing_bookmark = bm_idx;
				snprintf(server->canvas.edit_buf, sizeof(server->canvas.edit_buf),
						"%s", server->canvas.bookmarks[bm_idx].name);
				if (!server->osk.open) {
					il_osk_builtin_toggle(server);
				}
				s_last_bm_tap_msec = 0;
				s_last_bm_tap_idx = -1;
				il_outputs_damage_all(server);
			} else {
				s_last_bm_tap_msec = ev->time_msec;
				s_last_bm_tap_idx = bm_idx;
			}
			input->touch_mode = IL_TOUCH_IDLE;
			input->tap_candidate = false;
			return;
		}
		if (server->canvas.editing_bookmark >= 0) {
			int ei = server->canvas.editing_bookmark;
			if (ei >= 0 && ei < IL_CANVAS_MAX_BOOKMARKS &&
			    server->canvas.bookmarks[ei].used &&
			    server->canvas.edit_buf[0] != '\0') {
				snprintf(server->canvas.bookmarks[ei].name,
						sizeof(server->canvas.bookmarks[ei].name),
						"%s", server->canvas.edit_buf);
				il_persistence_mark_dirty(server);
			}
			server->canvas.editing_bookmark = -1;
			il_outputs_damage_all(server);
		}
	}

	double wx, wy;
			il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, cx, cy, &wx, &wy);
			il_view_move_snapped(input->touch_grabbed_view,
					wx + input->touch_view_offset_wx,
					wy + input->touch_view_offset_wy);
		}
		return;
	case IL_TOUCH_VIEW_RESIZE:
		if (input->touch_grabbed_view) {
			/* Double-tap world-space island banner in Unfocused mode to rename inline */
	if (il_canvas_is_unfocused(&server->canvas)) {
		static uint32_t s_last_bm_tap_msec = 0;
		static int s_last_bm_tap_idx = -1;
		int bm_idx = il_render_world_island_hit_test(server, vp_w, vp_h, sx, sy);
		if (bm_idx >= 0) {
			uint32_t gap = ev->time_msec - s_last_bm_tap_msec;
			if (s_last_bm_tap_idx == bm_idx && gap < 380) {
				server->canvas.editing_bookmark = bm_idx;
				snprintf(server->canvas.edit_buf, sizeof(server->canvas.edit_buf),
						"%s", server->canvas.bookmarks[bm_idx].name);
				if (!server->osk.open) {
					il_osk_builtin_toggle(server);
				}
				s_last_bm_tap_msec = 0;
				s_last_bm_tap_idx = -1;
				il_outputs_damage_all(server);
			} else {
				s_last_bm_tap_msec = ev->time_msec;
				s_last_bm_tap_idx = bm_idx;
			}
			input->touch_mode = IL_TOUCH_IDLE;
			input->tap_candidate = false;
			return;
		}
		if (server->canvas.editing_bookmark >= 0) {
			int ei = server->canvas.editing_bookmark;
			if (ei >= 0 && ei < IL_CANVAS_MAX_BOOKMARKS &&
			    server->canvas.bookmarks[ei].used &&
			    server->canvas.edit_buf[0] != '\0') {
				snprintf(server->canvas.bookmarks[ei].name,
						sizeof(server->canvas.bookmarks[ei].name),
						"%s", server->canvas.edit_buf);
				il_persistence_mark_dirty(server);
			}
			server->canvas.editing_bookmark = -1;
			il_outputs_damage_all(server);
		}
	}

	double wx, wy;
			il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
			il_input_apply_view_resize(input, input->touch_grabbed_view, wx, wy);
		}
		return;
	case IL_TOUCH_HUD_SLIDER:
		il_render_controls_drag(server, vp_w, vp_h,
				(enum il_hud_control)input->active_slider, sx, false);
		return;
	case IL_TOUCH_SIDE_EDGE: {
		double inward = -(double)input->side_edge_dir * (sx - slot->start_sx);
		if (inward < 0.0) inward = 0.0;
		double need = fmax(20.0, server->config.edge_swipe_dist);
		double p = inward / need;
		if (p > 1.0) p = 1.0;
		input->edge_swipe_progress = p;
		double ex = (input->side_edge_dir < 0) ? 0.0 : ((double)vp_w - 40.0);
		il_outputs_damage_box(server, ex, 0.0, 40.0, (double)vp_h);
		return;
	}
	case IL_TOUCH_OSK:
		il_osk_handle_touch_motion(server, vp_w, vp_h, sx, sy);
		return;
	case IL_TOUCH_LOCKSCREEN:
		il_lockscreen_handle_touch_motion(server, vp_w, vp_h, sx, sy);
		return;
	case IL_TOUCH_WIDGET_EDIT:
		il_widgets_handle_motion(server, vp_w, vp_h, sx, sy);
		return;
	case IL_TOUCH_OVERVIEW:
		if (hypot(slot->cur_sx - slot->start_sx, slot->cur_sy - slot->start_sy) > 12.0) {
			input->tap_candidate = false;
		}
		il_overview_handle_motion(server, sx, sy);
		return;
	case IL_TOUCH_GESTURE_PILL:
		input->pill_drag_dy = sy - slot->start_sy;
		il_outputs_damage_all(server);
		return;
	case IL_TOUCH_BOTTOM_EDGE:
		if (il_canvas_is_unfocused(&server->canvas)) {
			input->pill_drag_dy = sy - slot->start_sy;
			il_outputs_damage_all(server);
		}
		return;
	case IL_TOUCH_IDLE:
	default:
		return;
	}
}

void il_touch_on_up(struct wl_listener *listener, void *data)
{
	struct il_input *input = wl_container_of(listener, input, touch_up);
	struct il_server *server = input->server;
	struct wlr_touch_up_event *ev = data;

	struct il_touch_slot *slot = il_touch_find_slot(input, ev->touch_id);
	double up_sx = slot ? slot->cur_sx : 0.0;
	double up_sy = slot ? slot->cur_sy : 0.0;
	uint32_t down_msec = slot ? slot->down_msec : ev->time_msec;

	if (input->touch_mode == IL_TOUCH_CLIENT) {
		wlr_seat_touch_notify_up(server->seat, ev->time_msec, ev->touch_id);
	}

	free_touch_slot(input, ev->touch_id);

	if (input->touch_count == 0) {
		if (input->widget_lp_armed) {
			input->widget_lp_armed = false;
			if (input->widget_lp_timer) wl_event_source_timer_update(input->widget_lp_timer, 0);
		}
		if (input->touch_mode == IL_TOUCH_WIDGET_EDIT) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_widgets_handle_up(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_LOCKSCREEN) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_lockscreen_handle_touch_up(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_OSK) {
			il_osk_handle_touch_up(server, ev->time_msec);
		} else if (input->touch_mode == IL_TOUCH_VIEW_MOVE) {
			il_view_clear_snap_guides(server);
			il_xwayland_sync_geometry(input->touch_grabbed_view);
			input->edge_pan_mask = 0;
			il_persistence_mark_dirty(server);
			if (input->tap_candidate && input->touch_grabbed_view) {
				uint32_t gap = ev->time_msec - input->last_view_tap_msec;
				if (gap < 350 && input->last_view_tap_ptr == input->touch_grabbed_view) {
					il_view_focus_frame(input->touch_grabbed_view);
					input->last_view_tap_msec = 0;
					input->last_view_tap_ptr = NULL;
				} else {
					input->last_view_tap_msec = ev->time_msec;
					input->last_view_tap_ptr = input->touch_grabbed_view;
				}
			}
		} else if (input->touch_mode == IL_TOUCH_VIEW_RESIZE) {
			il_input_end_view_resize(input->touch_grabbed_view);
			il_persistence_mark_dirty(server);
		} else if (input->touch_mode == IL_TOUCH_HUD_SLIDER) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_render_controls_drag(server, vp_w, vp_h,
					(enum il_hud_control)input->active_slider, up_sx, true);
			input->active_slider = IL_CTRL_NONE;
		} else if (input->touch_mode == IL_TOUCH_OVERVIEW && slot) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			if (input->tap_candidate) {
				il_overview_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
			} else if ((up_sy - slot->start_sy) >= 50.0) {
				il_overview_close_restore(server);
			}
		} else if (input->touch_mode == IL_TOUCH_SIDE_EDGE && slot) {
			double inward = -(double)input->side_edge_dir * (up_sx - slot->start_sx);
			double dy = fabs(up_sy - slot->start_sy);
			double need = fmax(20.0, server->config.edge_swipe_dist);
			if (inward >= need && inward >= dy * 0.8) {
				if (il_canvas_is_focused(&server->canvas)) {
					cycle_spatial_app(server, input->side_edge_dir);
				} else {
					il_canvas_cycle_bookmark(&server->canvas, input->side_edge_dir);
				}
			}
			input->edge_swipe_progress = 0.0;
			il_outputs_damage_all(server);
		} else if (input->touch_mode == IL_TOUCH_GESTURE_PILL && slot) {
			double dx = up_sx - slot->start_sx;
			double dy = up_sy - slot->start_sy;
			double up_dist = -dy;
			input->pill_drag_dy = 0.0;
			if (up_dist >= server->config.pill_overview_swipe && fabs(dy) >= fabs(dx)) {
				il_overview_open(server);
			} else if (up_dist >= server->config.pill_unfocus_swipe && fabs(dy) >= fabs(dx)) {
				server->canvas.snap_focused = false;
				double thr = (server->canvas.unfocus_threshold > 0.0)
					? server->canvas.unfocus_threshold
					: IL_ZOOM_UNFOCUS_THRESHOLD;
				if (server->canvas.zoom >= thr) {
					il_canvas_fly_to(&server->canvas,
							server->canvas.cam_x, server->canvas.cam_y, 0.48);
				}
			} else if (fabs(dx) >= 34.0 && fabs(dx) > fabs(dy)) {
				cycle_spatial_app(server, (dx < 0.0) ? 1 : -1);
			}
			il_outputs_damage_all(server);
		} else if (input->touch_mode == IL_TOUCH_LAUNCHER) {
			if (input->tap_candidate) {
				int vp_w = 1280, vp_h = 800;
				il_input_primary_viewport(server, &vp_w, &vp_h);
				if ((ev->time_msec - down_msec) >= 450 &&
				    il_launcher_toggle_pin_at(server, vp_w, vp_h, up_sx, up_sy)) {
					/* Long press toggled pin badge */
				} else {
					il_launcher_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
				}
			} else {
				il_launcher_start_inertia(server, -input->touch_vy);
			}
		} else if (input->touch_mode == IL_TOUCH_NET_PANEL && input->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_network_panel_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_BT_PANEL && input->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_bluetooth_panel_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_POWER_PANEL && input->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_power_panel_handle_tap(server, vp_w, vp_h, up_sx, up_sy);
		} else if (input->touch_mode == IL_TOUCH_BOTTOM_EDGE && slot) {
			double up_dist = slot->start_sy - up_sy;
			input->pill_drag_dy = 0.0;
			if (il_canvas_is_unfocused(&server->canvas)) {
				if (up_dist >= server->config.pill_overview_swipe) {
					il_overview_open(server);
				} else if (up_dist >= server->config.pill_unfocus_swipe) {
					il_launcher_toggle(server);
				}
			} else if (up_dist > 42.0) {
				il_osk_toggle(server);
			}
			il_outputs_damage_all(server);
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
			} else if (hypot(input->touch_vx, input->touch_vy) < 220.0) {
				il_view_snap_magnetic(server);
			} else {
				il_canvas_start_inertia(&server->canvas, input->touch_vx, input->touch_vy);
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

void il_touch_on_cancel(struct wl_listener *listener, void *data)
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
		if (input->touch_mode == IL_TOUCH_VIEW_MOVE) {
			il_view_clear_snap_guides(input->server);
		}
		input->touch_mode = IL_TOUCH_IDLE;
		input->touch_grabbed_view = NULL;
		input->active_slider = IL_CTRL_NONE;
		input->edge_swipe_progress = 0.0;
		input->edge_pan_mask = 0;
		il_outputs_damage_all(input->server);
	}
}

void il_touch_on_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_input *input = wl_container_of(listener, input, touch_frame);
	if (input->touch_mode == IL_TOUCH_CLIENT) {
		wlr_seat_touch_notify_frame(input->server->seat);
	}
}
