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
#include "infiniland/widgets.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_tablet_tool.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

enum il_stylus_mode {
	IL_STYLUS_NONE = 0,
	IL_STYLUS_TABLET_V2,  /* Active stroke in native zwp_tablet_v2 surface */
	IL_STYLUS_POINTER,    /* Active pointer-fallback click/drag in client surface */
	IL_STYLUS_UI_SWALLOW, /* Tap consumed by HUD / launcher / power panel / chrome btn */
	IL_STYLUS_OSK,        /* Pen tap on built-in OSK */
	IL_STYLUS_LAUNCHER_SCROLL,
	IL_STYLUS_NET_SCROLL,
	IL_STYLUS_BT_SCROLL,
	IL_STYLUS_MINIMAP,
	IL_STYLUS_SLIDER,
	IL_STYLUS_VIEW_MOVE,
	IL_STYLUS_VIEW_RESIZE,
	IL_STYLUS_PAN_CANVAS,
	IL_STYLUS_INK,
	IL_STYLUS_WIDGET_EDIT,
	IL_STYLUS_MIXER,
};

struct il_tablet {
	struct wl_list link; /* il_input.tablets */
	struct il_server *server;
	struct wlr_tablet *wlr_tablet;
	struct wlr_tablet_v2_tablet *v2_tablet;

	struct wl_listener axis;
	struct wl_listener proximity;
	struct wl_listener tip;
	struct wl_listener button;
	struct wl_listener destroy;
};

struct il_tablet_tool {
	struct il_server *server;
	struct wlr_tablet_tool *wlr_tool;
	struct wlr_tablet_v2_tablet_tool *v2_tool;

	double last_nx, last_ny;
	float last_pressure;
	bool has_coords;
	bool in_proximity;
	bool tip_down;
	uint32_t btn_mask; /* bitmask of held stylus barrel buttons */
	enum il_stylus_mode mode;

	struct il_view *grabbed_view;
	double grab_offset_wx, grab_offset_wy;
	double start_sx, start_sy, prev_sx, prev_sy;
	bool tap_candidate;

	struct wl_listener set_cursor;
	struct wl_listener destroy;
};

static void transform_tilt(struct il_server *server, double raw_tx, double raw_ty,
		double *out_tx, double *out_ty)
{
	struct il_output *output = il_output_primary(server);
	enum wl_output_transform tr = (output && output->wlr_output)
		? output->wlr_output->transform
		: WL_OUTPUT_TRANSFORM_NORMAL;
	switch (tr) {
	case WL_OUTPUT_TRANSFORM_90:
		*out_tx = -raw_ty;
		*out_ty = raw_tx;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		*out_tx = -raw_tx;
		*out_ty = -raw_ty;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		*out_tx = raw_ty;
		*out_ty = -raw_tx;
		break;
	case WL_OUTPUT_TRANSFORM_NORMAL:
	default:
		*out_tx = raw_tx;
		*out_ty = raw_ty;
		break;
	}
}

static uint32_t remap_stylus_button(const struct il_server *server, uint32_t stylus_btn)
{
	if (!server || !server->config.stylus_swap_buttons) {
		return stylus_btn;
	}
	switch (stylus_btn) {
	case BTN_STYLUS:
		return BTN_STYLUS2;
	case BTN_STYLUS2:
		return BTN_STYLUS;
	default:
		return stylus_btn;
	}
}

static uint32_t pointer_button_for_stylus(uint32_t stylus_btn)
{
	switch (stylus_btn) {
	case BTN_STYLUS:
		return BTN_RIGHT;
	case BTN_STYLUS2:
		return BTN_MIDDLE;
	case BTN_STYLUS3:
		return BTN_SIDE;
	default:
		return stylus_btn;
	}
}

static void on_tool_set_cursor(struct wl_listener *listener, void *data)
{
	struct il_tablet_tool *tool = wl_container_of(listener, tool, set_cursor);
	struct wlr_tablet_v2_event_cursor *ev = data;
	struct il_input *input = &tool->server->input;
	if (!tool->v2_tool->focused_surface || !ev->seat_client) {
		return;
	}
	if (wl_resource_get_client(tool->v2_tool->focused_surface->resource) ==
	    ev->seat_client->client) {
		wlr_cursor_set_surface(input->cursor, ev->surface,
				ev->hotspot_x, ev->hotspot_y);
	}
}

static void on_tool_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_tablet_tool *tool = wl_container_of(listener, tool, destroy);
	struct il_input *input = &tool->server->input;
	if (tool->in_proximity) {
		input->stylus_in_proximity = false;
		input->stylus_tip_down = false;
		il_outputs_damage_all(tool->server);
	}
	wl_list_remove(&tool->set_cursor.link);
	wl_list_remove(&tool->destroy.link);
	tool->wlr_tool->data = NULL;
	free(tool);
}

static struct il_tablet_tool *get_or_create_tool(struct il_server *server,
		struct wlr_tablet_tool *wlr_tool)
{
	if (!wlr_tool) {
		return NULL;
	}
	if (wlr_tool->data) {
		return wlr_tool->data;
	}

	struct il_tablet_tool *tool = calloc(1, sizeof(*tool));
	if (!tool) {
		return NULL;
	}
	tool->server = server;
	tool->wlr_tool = wlr_tool;
	tool->v2_tool = wlr_tablet_tool_create(server->tablet_mgr, server->seat, wlr_tool);
	wlr_tool->data = tool;

	tool->set_cursor.notify = on_tool_set_cursor;
	wl_signal_add(&tool->v2_tool->events.set_cursor, &tool->set_cursor);

	tool->destroy.notify = on_tool_destroy;
	wl_signal_add(&wlr_tool->events.destroy, &tool->destroy);
	return tool;
}

static void resolve_surface_coords(struct il_server *server, int vp_w, int vp_h,
		struct wlr_surface *target, double sx, double sy,
		double *sub_x, double *sub_y)
{
	double hx = 0.0, hy = 0.0;
	struct wlr_surface *hit = il_input_hit_test_screen_surface(server, sx, sy, &hx, &hy);
	if (hit == target) {
		*sub_x = hx;
		*sub_y = hy;
		return;
	}

	double wx, wy;
	il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
	struct il_view *owner = il_view_from_wlr_surface(server, target);
	if (owner) {
		*sub_x = wx - owner->wx;
		*sub_y = wy - owner->wy;
		return;
	}
	*sub_x = sx;
	*sub_y = sy;
}

static void update_stylus_cursor(struct il_tablet *tablet, struct il_tablet_tool *tool,
		uint32_t time_msec, double *out_sx, double *out_sy)
{
	struct il_input *input = &tablet->server->input;
	double sx = input->stylus_sx, sy = input->stylus_sy;
	if (tool->has_coords) {
		il_input_norm_to_screen(input, &tablet->wlr_tablet->base,
				tool->last_nx, tool->last_ny, &sx, &sy);
		wlr_cursor_warp_closest(input->cursor, &tablet->wlr_tablet->base, sx, sy);
	}
	input->stylus_sx = sx;
	input->stylus_sy = sy;
	input->stylus_last_active_msec = time_msec;
	if (out_sx) *out_sx = sx;
	if (out_sy) *out_sy = sy;
}

static void route_hover_to_surface(struct il_tablet *tablet, struct il_tablet_tool *tool,
		int vp_w, int vp_h, uint32_t time_msec, double sx, double sy)
{
	struct il_server *server = tablet->server;
	struct il_input *input = &server->input;
	double sub_x = 0.0, sub_y = 0.0;
	struct wlr_surface *surface = il_input_hit_test_screen_surface(
			server, sx, sy, &sub_x, &sub_y);

	/* Keep implicit tablet-v2 grab locked on active drawing surface during hover/stroke. */
	if (wlr_tablet_tool_v2_has_implicit_grab(tool->v2_tool) &&
	    tool->v2_tool->focused_surface) {
		resolve_surface_coords(server, vp_w, vp_h, tool->v2_tool->focused_surface,
				sx, sy, &sub_x, &sub_y);
		wlr_send_tablet_v2_tablet_tool_motion(tool->v2_tool, sub_x, sub_y);
		return;
	}

	if (surface && wlr_surface_accepts_tablet_v2(surface, tablet->v2_tablet)) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_send_tablet_v2_tablet_tool_proximity_in(
				tool->v2_tool, tablet->v2_tablet, surface);
		wlr_send_tablet_v2_tablet_tool_motion(tool->v2_tool, sub_x, sub_y);
		return;
	}

	if (tool->v2_tool->focused_surface) {
		wlr_send_tablet_v2_tablet_tool_proximity_out(tool->v2_tool);
	}

	if (surface) {
		wlr_seat_pointer_notify_enter(server->seat, surface, sub_x, sub_y);
		wlr_seat_pointer_notify_motion(server->seat, time_msec, sub_x, sub_y);
		wlr_seat_pointer_notify_frame(server->seat);
	} else {
		wlr_cursor_unset_image(input->cursor);
		wlr_seat_pointer_clear_focus(server->seat);
	}
}

static void finish_tip_down_state(struct il_tablet *tablet, struct il_tablet_tool *tool,
		uint32_t time_msec)
{
	struct il_server *server = tablet->server;
	struct il_input *input = &server->input;

	if (!tool->tip_down && tool->mode == IL_STYLUS_NONE) {
		return;
	}

	switch (tool->mode) {
	case IL_STYLUS_TABLET_V2:
		wlr_send_tablet_v2_tablet_tool_up(tool->v2_tool);
		break;
	case IL_STYLUS_POINTER:
		wlr_seat_pointer_notify_button(server->seat, time_msec,
				BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
		wlr_seat_pointer_notify_frame(server->seat);
		break;
	case IL_STYLUS_OSK:
		il_osk_handle_touch_up(server, time_msec);
		break;
	case IL_STYLUS_LAUNCHER_SCROLL:
		if (tool->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_launcher_handle_tap(server, vp_w, vp_h, input->stylus_sx, input->stylus_sy);
		}
		break;
	case IL_STYLUS_NET_SCROLL:
		if (tool->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_network_panel_handle_tap(server, vp_w, vp_h,
					input->stylus_sx, input->stylus_sy);
		}
		break;
	case IL_STYLUS_BT_SCROLL:
		if (tool->tap_candidate) {
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_bluetooth_panel_handle_tap(server, vp_w, vp_h,
					input->stylus_sx, input->stylus_sy);
		}
		break;
	case IL_STYLUS_SLIDER: {
		int vp_w = 1280, vp_h = 800;
		il_input_primary_viewport(server, &vp_w, &vp_h);
		il_render_controls_drag(server, vp_w, vp_h,
				(enum il_hud_control)input->active_slider,
				input->stylus_sx, true);
		input->active_slider = IL_CTRL_NONE;
		break;
	}
	case IL_STYLUS_VIEW_MOVE:
		il_view_clear_snap_guides(server);
		il_xwayland_sync_geometry(input->stylus_grabbed_view);
		input->stylus_grabbed_view = NULL;
		input->edge_pan_mask = 0;
		il_persistence_mark_dirty(server);
		break;
	case IL_STYLUS_VIEW_RESIZE:
		il_input_end_view_resize(tool->grabbed_view);
		il_persistence_mark_dirty(server);
		break;
	case IL_STYLUS_PAN_CANVAS:
		il_view_snap_magnetic(server);
		il_persistence_mark_dirty(server);
		break;
	case IL_STYLUS_INK:
		il_whiteboard_end_stroke(&server->whiteboard);
		il_persistence_mark_dirty(server);
		break;
	case IL_STYLUS_WIDGET_EDIT: {
		int vp_w = 1280, vp_h = 800;
		il_input_primary_viewport(server, &vp_w, &vp_h);
		il_widgets_handle_up(server, vp_w, vp_h, input->stylus_sx, input->stylus_sy);
		break;
	}
	case IL_STYLUS_MIXER: {
		int vp_w = 1280, vp_h = 800;
		il_input_primary_viewport(server, &vp_w, &vp_h);
		il_mixer_panel_handle_up(server, vp_w, vp_h, input->stylus_sx, input->stylus_sy);
		break;
	}
	default:
		break;
	}

	tool->tip_down = false;
	tool->mode = IL_STYLUS_NONE;
	tool->grabbed_view = NULL;
	input->stylus_tip_down = false;
	il_outputs_damage_all(server);
}

static void on_tablet_proximity(struct wl_listener *listener, void *data)
{
	struct il_tablet *tablet = wl_container_of(listener, tablet, proximity);
	struct il_server *server = tablet->server;
	struct il_input *input = &server->input;
	struct wlr_tablet_tool_proximity_event *ev = data;

	struct il_tablet_tool *tool = get_or_create_tool(server, ev->tool);
	if (!tool) {
		return;
	}

	if (ev->state == WLR_TABLET_TOOL_PROXIMITY_IN) {
		tool->last_nx = ev->x;
		tool->last_ny = ev->y;
		tool->has_coords = true;
		tool->in_proximity = true;
		input->stylus_in_proximity = true;
		il_touch_reject_palm(input, ev->time_msec);

		double sx, sy;
		update_stylus_cursor(tablet, tool, ev->time_msec, &sx, &sy);
		int vp_w = 1280, vp_h = 800;
		il_input_primary_viewport(server, &vp_w, &vp_h);
		route_hover_to_surface(tablet, tool, vp_w, vp_h, ev->time_msec, sx, sy);
	} else {
		finish_tip_down_state(tablet, tool, ev->time_msec);
		if (tool->v2_tool->focused_surface) {
			wlr_send_tablet_v2_tablet_tool_proximity_out(tool->v2_tool);
		}
		tool->in_proximity = false;
		tool->btn_mask = 0;
		input->stylus_in_proximity = false;
		input->stylus_tip_down = false;
		input->stylus_last_active_msec = ev->time_msec;
		wlr_seat_pointer_clear_focus(server->seat);
	}
	il_outputs_damage_all(server);
}

static void on_tablet_axis(struct wl_listener *listener, void *data)
{
	struct il_tablet *tablet = wl_container_of(listener, tablet, axis);
	struct il_server *server = tablet->server;
	struct il_input *input = &server->input;
	struct wlr_tablet_tool_axis_event *ev = data;

	struct il_tablet_tool *tool = get_or_create_tool(server, ev->tool);
	if (!tool) {
		return;
	}

	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_X) {
		tool->last_nx = ev->x;
		tool->has_coords = true;
	}
	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_Y) {
		tool->last_ny = ev->y;
		tool->has_coords = true;
	}
	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE) {
		tool->last_pressure = (float)ev->pressure;
	}
	tool->in_proximity = true;
	input->stylus_in_proximity = true;

	double old_sx = input->stylus_sx, old_sy = input->stylus_sy;
	double sx, sy;
	il_system_notify_activity(server, false);
	update_stylus_cursor(tablet, tool, ev->time_msec, &sx, &sy);

	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);
	bool full_damage = false;

	switch (tool->mode) {
	case IL_STYLUS_LAUNCHER_SCROLL:
		if (hypot(sx - tool->start_sx, sy - tool->start_sy) > 10.0) {
			tool->tap_candidate = false;
		}
		il_launcher_scroll(server, sy - tool->prev_sy);
		full_damage = true;
		break;
	case IL_STYLUS_NET_SCROLL:
		if (hypot(sx - tool->start_sx, sy - tool->start_sy) > 10.0) {
			tool->tap_candidate = false;
		}
		il_network_panel_scroll(server, vp_w, vp_h, sx, sy, sy - tool->prev_sy);
		full_damage = true;
		break;
	case IL_STYLUS_BT_SCROLL:
		if (hypot(sx - tool->start_sx, sy - tool->start_sy) > 10.0) {
			tool->tap_candidate = false;
		}
		il_bluetooth_panel_scroll(server, sy - tool->prev_sy);
		full_damage = true;
		break;
	case IL_STYLUS_MIXER:
		il_mixer_panel_handle_motion(server, vp_w, vp_h, sx, sy);
		break;
	case IL_STYLUS_SLIDER:
		il_render_controls_drag(server, vp_w, vp_h,
				(enum il_hud_control)input->active_slider, sx, false);
		break;
	case IL_STYLUS_MINIMAP: {
		double jump_wx, jump_wy;
		if (il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
			server->canvas.cam_x = jump_wx;
			server->canvas.cam_y = jump_wy;
			server->canvas.animating = false;
			full_damage = true;
		}
		break;
	}
	case IL_STYLUS_PAN_CANVAS:
		il_canvas_pan_screen(&server->canvas, sx - tool->prev_sx, sy - tool->prev_sy);
		full_damage = true;
		break;
	case IL_STYLUS_INK: {
		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
		bool erasing = server->whiteboard.eraser_mode || (tool->btn_mask != 0);
		if (erasing) {
			if (il_whiteboard_erase_at(&server->whiteboard, wx, wy,
					20.0 / server->canvas.zoom)) {
				full_damage = true;
			}
		} else if (il_whiteboard_extend_stroke(&server->whiteboard, wx, wy,
				(tool->last_pressure > 0.05f) ? tool->last_pressure : 0.75f)) {
			double pad = 28.0;
			il_outputs_damage_box(server,
					fmin(old_sx, sx) - pad, fmin(old_sy, sy) - pad,
					fabs(sx - old_sx) + pad * 2.0,
					fabs(sy - old_sy) + pad * 2.0);
		}
		break;
	}
	case IL_STYLUS_VIEW_MOVE:
		if (tool->grabbed_view) {
			double wx, wy;
			il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
			il_view_move_snapped(tool->grabbed_view,
					wx + tool->grab_offset_wx,
					wy + tool->grab_offset_wy);
		}
		break;
	case IL_STYLUS_VIEW_RESIZE:
		if (tool->grabbed_view) {
			double wx, wy;
			il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
			il_input_apply_view_resize(input, tool->grabbed_view, wx, wy);
		}
		break;
	case IL_STYLUS_POINTER:
		if (server->seat->pointer_state.focused_surface) {
			double sub_x = 0.0, sub_y = 0.0;
			resolve_surface_coords(server, vp_w, vp_h,
					server->seat->pointer_state.focused_surface,
					sx, sy, &sub_x, &sub_y);
			wlr_seat_pointer_notify_motion(server->seat, ev->time_msec, sub_x, sub_y);
			wlr_seat_pointer_notify_frame(server->seat);
		}
		break;
	case IL_STYLUS_TABLET_V2:
	case IL_STYLUS_NONE:
		route_hover_to_surface(tablet, tool, vp_w, vp_h, ev->time_msec, sx, sy);
		if (tool->v2_tool->focused_surface) {
			if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE) {
				wlr_send_tablet_v2_tablet_tool_pressure(tool->v2_tool, ev->pressure);
			}
			if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_DISTANCE) {
				wlr_send_tablet_v2_tablet_tool_distance(tool->v2_tool, ev->distance);
			}
			if (ev->updated_axes & (WLR_TABLET_TOOL_AXIS_TILT_X | WLR_TABLET_TOOL_AXIS_TILT_Y)) {
				double tx, ty;
				transform_tilt(server, ev->tilt_x, ev->tilt_y, &tx, &ty);
				wlr_send_tablet_v2_tablet_tool_tilt(tool->v2_tool, tx, ty);
			}
			if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_ROTATION) {
				wlr_send_tablet_v2_tablet_tool_rotation(tool->v2_tool, ev->rotation);
			}
			if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_SLIDER) {
				wlr_send_tablet_v2_tablet_tool_slider(tool->v2_tool, ev->slider);
			}
			if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_WHEEL) {
				wlr_send_tablet_v2_tablet_tool_wheel(tool->v2_tool, ev->wheel_delta, 0);
			}
		}
		break;
	case IL_STYLUS_OSK:
		il_osk_handle_touch_motion(server, vp_w, vp_h, sx, sy);
		full_damage = true;
		break;
	case IL_STYLUS_WIDGET_EDIT:
		il_widgets_handle_motion(server, vp_w, vp_h, sx, sy);
		full_damage = true;
		break;
	case IL_STYLUS_UI_SWALLOW:
	default:
		break;
	}

	tool->prev_sx = sx;
	tool->prev_sy = sy;
	if (full_damage) {
		il_outputs_damage_all(server);
	} else {
		il_outputs_damage_box(server, old_sx - 12.0, old_sy - 12.0, 24.0, 24.0);
		il_outputs_damage_box(server, sx - 12.0, sy - 12.0, 24.0, 24.0);
	}
}

static void handle_tip_down(struct il_tablet *tablet, struct il_tablet_tool *tool,
		uint32_t time_msec, double sx, double sy)
{
	struct il_server *server = tablet->server;
	struct il_input *input = &server->input;
	int vp_w = 1280, vp_h = 800;
	il_input_primary_viewport(server, &vp_w, &vp_h);

	tool->tip_down = true;
	tool->start_sx = tool->prev_sx = sx;
	tool->start_sy = tool->prev_sy = sy;
	input->stylus_tip_down = true;
	il_touch_reject_palm(input, time_msec);

	if (il_system_notify_activity(server, true)) {
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	server->osk.hw_kb_active = false;
	if (server->lockscreen.locked) {
		if (server->osk.open &&
		    il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, time_msec)) {
			tool->mode = IL_STYLUS_OSK;
			return;
		}
		il_lockscreen_handle_touch_down(server, vp_w, vp_h, sx, sy);
		il_lockscreen_handle_touch_up(server, vp_w, vp_h, sx, sy);
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_render_rotate_prompt_handle_tap(server, vp_w, vp_h, sx, sy)) {
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (server->widgets.edit_mode) {
		il_widgets_handle_down(server, vp_w, vp_h, sx, sy);
		tool->mode = IL_STYLUS_WIDGET_EDIT;
		return;
	}
	if (server->osk.open &&
	    il_osk_handle_touch_down(server, vp_w, vp_h, sx, sy, time_msec)) {
		tool->mode = IL_STYLUS_OSK;
		return;
	}
	if (server->overview.active) {
		il_overview_handle_tap(server, vp_w, vp_h, sx, sy);
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	/* Modal overlays capture stylus taps strictly before HUD/dock/widgets behind the scrim */
	if (server->network_panel.open) {
		tool->mode = IL_STYLUS_NET_SCROLL;
		tool->tap_candidate = true;
		return;
	}
	if (server->bluetooth_panel.open) {
		tool->mode = IL_STYLUS_BT_SCROLL;
		tool->tap_candidate = true;
		return;
	}
	if (server->launcher.open) {
		tool->mode = IL_STYLUS_LAUNCHER_SCROLL;
		tool->tap_candidate = true;
		return;
	}
	if (server->mixer_panel.open) {
		il_mixer_panel_handle_down(server, vp_w, vp_h, sx, sy);
		tool->mode = IL_STYLUS_MIXER;
		return;
	}
	if (server->power_panel.open) {
		il_power_panel_handle_tap(server, vp_w, vp_h, sx, sy);
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_server_hud_visible(server) &&
	    il_input_trigger_hud_action(server, il_render_hud_hit_test(vp_w, vp_h, sx, sy))) {
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_server_hud_visible(server) &&
	    (il_render_ink_toolbar_handle_tap(server, vp_w, sx, sy) ||
	     il_render_islands_handle_tap(server, vp_w, sx, sy))) {
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	{
		enum il_hud_control ctrl = il_render_controls_hit_test(server, vp_w, vp_h, sx, sy);
		if (ctrl == IL_CTRL_MIXER) {
			il_mixer_panel_toggle(server);
			tool->mode = IL_STYLUS_UI_SWALLOW;
			return;
		}
		if (ctrl == IL_CTRL_MUTE) {
			il_system_toggle_mute(server);
			tool->mode = IL_STYLUS_UI_SWALLOW;
			il_outputs_damage_all(server);
			return;
		}
		if (ctrl == IL_CTRL_VOLUME || ctrl == IL_CTRL_BRIGHTNESS) {
			tool->mode = IL_STYLUS_SLIDER;
			input->active_slider = (int)ctrl;
			il_render_controls_drag(server, vp_w, vp_h, ctrl, sx, false);
			return;
		}
	}
	if (il_launcher_dock_handle_tap(server, vp_w, vp_h, sx, sy)) {
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_widgets_handle_down(server, vp_w, vp_h, sx, sy)) {
		tool->mode = (server->widgets.active_drag_idx >= 0)
			? IL_STYLUS_WIDGET_EDIT : IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_render_caffeine_hit_test(server, vp_w, sx, sy)) {
		il_system_cycle_caffeine(server);
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_network_panel_button_hit_test(server, vp_w, sx, sy)) {
		il_launcher_close(server);
		il_power_panel_close(server);
		il_bluetooth_panel_close(server);
		il_network_panel_toggle(server);
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	if (il_bluetooth_panel_button_hit_test(server, vp_w, sx, sy)) {
		il_launcher_close(server);
		il_power_panel_close(server);
		il_network_panel_close(server);
		il_bluetooth_panel_toggle(server);
		tool->mode = IL_STYLUS_UI_SWALLOW;
		return;
	}
	double jump_wx, jump_wy;
	if (il_server_hud_visible(server) &&
	    il_render_minimap_to_world(server, vp_w, vp_h, sx, sy, &jump_wx, &jump_wy)) {
		tool->mode = IL_STYLUS_MINIMAP;
		il_canvas_fly_to(&server->canvas, jump_wx, jump_wy, server->canvas.zoom);
		return;
	}
	if (server->whiteboard.ink_mode) {
		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
		tool->mode = IL_STYLUS_INK;
		if (server->whiteboard.eraser_mode || (tool->btn_mask != 0)) {
			il_whiteboard_erase_at(&server->whiteboard, wx, wy,
					20.0 / server->canvas.zoom);
		} else {
			il_whiteboard_begin_stroke(&server->whiteboard, wx, wy,
					(tool->last_pressure > 0.05f) ? tool->last_pressure : 0.75f);
		}
		il_outputs_damage_all(server);
		return;
	}

	struct il_output *output = il_output_primary(server);
	struct wlr_surface *surface = NULL;
	double sub_x = 0.0, sub_y = 0.0;
	if (output) {
		surface = il_layer_surface_at(output, sx, sy, &sub_x, &sub_y, true);
	}
	if (!surface) {
		double wx, wy;
		il_canvas_screen_to_world(&server->canvas, vp_w, vp_h, sx, sy, &wx, &wy);
		enum il_chrome_hit hit = IL_CHROME_NONE;
		struct il_view *view = il_view_hit_test(server, wx, wy, &hit, &surface, &sub_x, &sub_y);
		if (view) {
			il_view_focus(view);
			if (hit == IL_CHROME_CLOSE) {
				il_view_send_close(view);
				tool->mode = IL_STYLUS_UI_SWALLOW;
				return;
			}
			if (hit == IL_CHROME_MAXIMIZE) {
				il_view_toggle_maximize(view);
				tool->mode = IL_STYLUS_UI_SWALLOW;
				return;
			}
			if (hit == IL_CHROME_DRAG) {
				tool->mode = IL_STYLUS_VIEW_MOVE;
				tool->grabbed_view = view;
				tool->grab_offset_wx = view->wx - wx;
				tool->grab_offset_wy = view->wy - wy;
				input->stylus_grabbed_view = view;
				input->stylus_view_offset_wx = tool->grab_offset_wx;
				input->stylus_view_offset_wy = tool->grab_offset_wy;
				return;
			}
			if (il_input_is_resize_hit(hit)) {
				tool->mode = IL_STYLUS_VIEW_RESIZE;
				tool->grabbed_view = view;
				il_input_begin_view_resize(input, view, hit, wx, wy);
				return;
			}
		}
	}
	if (!surface && output) {
		surface = il_layer_surface_at(output, sx, sy, &sub_x, &sub_y, false);
	}

	if (surface) {
		if (wlr_surface_accepts_tablet_v2(surface, tablet->v2_tablet)) {
			tool->mode = IL_STYLUS_TABLET_V2;
			wlr_send_tablet_v2_tablet_tool_proximity_in(
					tool->v2_tool, tablet->v2_tablet, surface);
			wlr_send_tablet_v2_tablet_tool_motion(tool->v2_tool, sub_x, sub_y);
			wlr_send_tablet_v2_tablet_tool_down(tool->v2_tool);
		} else {
			if (tool->v2_tool->focused_surface) {
				wlr_send_tablet_v2_tablet_tool_proximity_out(tool->v2_tool);
			}
			tool->mode = IL_STYLUS_POINTER;
			wlr_seat_pointer_notify_enter(server->seat, surface, sub_x, sub_y);
			wlr_seat_pointer_notify_motion(server->seat, time_msec, sub_x, sub_y);
			wlr_seat_pointer_notify_button(server->seat, time_msec,
					BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
			wlr_seat_pointer_notify_frame(server->seat);
		}
		return;
	}

	/* Empty canvas: pan infinite whiteboard smoothly with pen drag */
	il_canvas_stop_motion(&server->canvas);
	tool->mode = IL_STYLUS_PAN_CANVAS;
}

static void on_tablet_tip(struct wl_listener *listener, void *data)
{
	struct il_tablet *tablet = wl_container_of(listener, tablet, tip);
	struct il_server *server = tablet->server;
	struct wlr_tablet_tool_tip_event *ev = data;

	struct il_tablet_tool *tool = get_or_create_tool(server, ev->tool);
	if (!tool) {
		return;
	}

	tool->last_nx = ev->x;
	tool->last_ny = ev->y;
	tool->has_coords = true;
	tool->in_proximity = true;
	server->input.stylus_in_proximity = true;

	double sx, sy;
	update_stylus_cursor(tablet, tool, ev->time_msec, &sx, &sy);

	if (ev->state == WLR_TABLET_TOOL_TIP_DOWN) {
		handle_tip_down(tablet, tool, ev->time_msec, sx, sy);
	} else {
		finish_tip_down_state(tablet, tool, ev->time_msec);
	}
	il_outputs_damage_all(server);
}

static void on_tablet_button(struct wl_listener *listener, void *data)
{
	struct il_tablet *tablet = wl_container_of(listener, tablet, button);
	struct il_server *server = tablet->server;
	struct wlr_tablet_tool_button_event *ev = data;

	struct il_tablet_tool *tool = get_or_create_tool(server, ev->tool);
	if (!tool) {
		return;
	}
	server->input.stylus_last_active_msec = ev->time_msec;

	/* Track held barrel buttons so holding any button while drawing erases */
	uint32_t bit = 1u << (ev->button & 31u);
	bool was_held = (tool->btn_mask != 0);
	if (ev->state == WLR_BUTTON_PRESSED) {
		tool->btn_mask |= bit;
	} else {
		tool->btn_mask &= ~bit;
	}
	bool now_held = (tool->btn_mask != 0);
	if (server->whiteboard.ink_mode) {
		if (!was_held && now_held && tool->mode == IL_STYLUS_INK && tool->tip_down) {
			il_whiteboard_end_stroke(&server->whiteboard);
			il_persistence_mark_dirty(server);
		} else if (was_held && !now_held && tool->mode == IL_STYLUS_INK && tool->tip_down &&
		           !server->whiteboard.eraser_mode) {
			double wx, wy;
			int vp_w = 1280, vp_h = 800;
			il_input_primary_viewport(server, &vp_w, &vp_h);
			il_canvas_screen_to_world(&server->canvas, vp_w, vp_h,
					server->input.stylus_sx, server->input.stylus_sy, &wx, &wy);
			il_whiteboard_begin_stroke(&server->whiteboard, wx, wy,
					(tool->last_pressure > 0.05f) ? tool->last_pressure : 0.75f);
		}
		il_outputs_damage_all(server);
		return;
	}

	uint32_t mapped_btn = remap_stylus_button(server, ev->button);

	if (tool->v2_tool->focused_surface) {
		enum zwp_tablet_pad_v2_button_state st =
			(ev->state == WLR_BUTTON_PRESSED)
			? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED
			: ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED;
		wlr_send_tablet_v2_tablet_tool_button(tool->v2_tool, mapped_btn, st);
		return;
	}

	if (server->seat->pointer_state.focused_surface) {
		wlr_seat_pointer_notify_button(server->seat, ev->time_msec,
				pointer_button_for_stylus(mapped_btn),
				(enum wl_pointer_button_state)ev->state);
		wlr_seat_pointer_notify_frame(server->seat);
	}
}

static void on_tablet_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_tablet *tablet = wl_container_of(listener, tablet, destroy);
	wl_list_remove(&tablet->axis.link);
	wl_list_remove(&tablet->proximity.link);
	wl_list_remove(&tablet->tip.link);
	wl_list_remove(&tablet->button.link);
	wl_list_remove(&tablet->destroy.link);
	wl_list_remove(&tablet->link);
	free(tablet);
}

void il_tablet_attach(struct il_server *server, struct wlr_input_device *device)
{
	struct wlr_tablet *wlr_tablet = wlr_tablet_from_input_device(device);
	struct il_tablet *tablet = calloc(1, sizeof(*tablet));
	if (!tablet) {
		return;
	}

	tablet->server = server;
	tablet->wlr_tablet = wlr_tablet;
	tablet->v2_tablet = wlr_tablet_create(server->tablet_mgr, server->seat, device);
	wl_list_insert(&server->input.tablets, &tablet->link);

	tablet->axis.notify = on_tablet_axis;
	wl_signal_add(&wlr_tablet->events.axis, &tablet->axis);

	tablet->proximity.notify = on_tablet_proximity;
	wl_signal_add(&wlr_tablet->events.proximity, &tablet->proximity);

	tablet->tip.notify = on_tablet_tip;
	wl_signal_add(&wlr_tablet->events.tip, &tablet->tip);

	tablet->button.notify = on_tablet_button;
	wl_signal_add(&wlr_tablet->events.button, &tablet->button);

	tablet->destroy.notify = on_tablet_destroy;
	wl_signal_add(&device->events.destroy, &tablet->destroy);

	wlr_log(WLR_INFO, "Attached tablet/stylus device (tablet-v2 + passthrough): %s",
			device->name);
}
