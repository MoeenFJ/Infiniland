#include "infiniland/view.h"
#include "infiniland/canvas.h"
#include "infiniland/input.h"
#include "infiniland/output.h"
#include "infiniland/server.h"

#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

#include "xdg-shell-protocol.h"

struct wlr_surface *il_view_surface(const struct il_view *view)
{
	if (!view || !view->xdg_toplevel || !view->xdg_toplevel->base) {
		return NULL;
	}
	return view->xdg_toplevel->base->surface;
}

void il_view_get_world_box(const struct il_view *view,
		double *wx, double *wy, double *ww, double *wh)
{
	struct wlr_box geo = view->xdg_toplevel->base->geometry;
	*wx = view->wx + (double)geo.x;
	*wy = view->wy + (double)geo.y;
	*ww = (double)(geo.width > 0 ? geo.width : view->width);
	*wh = (double)(geo.height > 0 ? geo.height : view->height);
}

void il_view_move_world(struct il_view *view, double wx, double wy)
{
	view->wx = wx;
	view->wy = wy;
	il_outputs_damage_all(view->server);
}

void il_view_focus(struct il_view *view)
{
	if (!view || !view->mapped) {
		return;
	}
	struct il_server *server = view->server;
	struct wlr_seat *seat = server->seat;
	struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	struct wlr_surface *surface = il_view_surface(view);

	if (prev_surface == surface) {
		/* Still raise to top of stacking list */
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
		il_outputs_damage_all(server);
		return;
	}

	if (prev_surface) {
		struct wlr_xdg_toplevel *prev_toplevel =
			wlr_xdg_toplevel_try_from_wlr_surface(prev_surface);
		if (prev_toplevel) {
			wlr_xdg_toplevel_set_activated(prev_toplevel, false);
		}
	}

	wl_list_remove(&view->link);
	wl_list_insert(&server->views, &view->link);

	wlr_xdg_toplevel_set_activated(view->xdg_toplevel, true);

	struct wlr_keyboard *kb = wlr_seat_get_keyboard(seat);
	if (kb) {
		wlr_seat_keyboard_notify_enter(seat, surface,
				kb->keycodes, kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(seat, surface, NULL, 0, NULL);
	}

	il_outputs_damage_all(server);
}

struct il_view *il_view_at(struct il_server *server, double wx, double wy,
		struct wlr_surface **out_surface, double *sx, double *sy)
{
	struct il_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!view->mapped) {
			continue;
		}
		double lx = wx - view->wx;
		double ly = wy - view->wy;
		double sub_x = 0.0, sub_y = 0.0;
		struct wlr_surface *found = wlr_xdg_surface_surface_at(
				view->xdg_toplevel->base, lx, ly, &sub_x, &sub_y);
		if (found) {
			if (out_surface) {
				*out_surface = found;
			}
			if (sx) {
				*sx = sub_x;
			}
			if (sy) {
				*sy = sub_y;
			}
			return view;
		}
	}
	return NULL;
}

static void place_new_view(struct il_view *view)
{
	struct il_server *server = view->server;
	double w = (double)(view->width > 0 ? view->width : 640);
	double h = (double)(view->height > 0 ? view->height : 480);

	int count = 0;
	struct il_view *other;
	wl_list_for_each(other, &server->views, link) {
		if (other != view && other->mapped) {
			count++;
		}
	}

	double offset = (double)(count % 6) * 36.0;
	view->wx = server->canvas.cam_x - w * 0.5 + offset;
	view->wy = server->canvas.cam_y - h * 0.5 + offset;
}

static void on_xdg_toplevel_map(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, map);
	struct wlr_box geo = view->xdg_toplevel->base->geometry;
	struct wlr_surface *surface = il_view_surface(view);

	view->width = geo.width > 0 ? geo.width : surface->current.width;
	view->height = geo.height > 0 ? geo.height : surface->current.height;
	view->mapped = true;

	place_new_view(view);
	il_view_focus(view);
}

static void on_xdg_toplevel_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, unmap);
	view->mapped = false;

	if (view->server->input.grabbed_view == view) {
		view->server->input.cursor_mode = IL_CURSOR_PASSTHROUGH;
		view->server->input.grabbed_view = NULL;
	}
	if (view->server->input.touch_grabbed_view == view) {
		view->server->input.touch_grabbed_view = NULL;
		view->server->input.touch_mode = IL_TOUCH_IDLE;
	}

	il_outputs_damage_all(view->server);
}

static void on_xdg_toplevel_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, commit);
	struct wlr_xdg_surface *xdg_surface = view->xdg_toplevel->base;
	struct wlr_surface *surface = xdg_surface->surface;

	if (xdg_surface->initial_commit) {
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, 0, 0);
		if (xdg_surface->client && xdg_surface->client->shell &&
		    xdg_surface->client->shell->version >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
			wlr_xdg_toplevel_set_wm_capabilities(view->xdg_toplevel,
					WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
					WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
		}
		return;
	}

	struct wlr_box geo = xdg_surface->geometry;
	view->width = geo.width > 0 ? geo.width : surface->current.width;
	view->height = geo.height > 0 ? geo.height : surface->current.height;

	if (view->mapped) {
		il_outputs_damage_all(view->server);
	}
}

static void on_xdg_toplevel_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, destroy);

	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->link);

	il_outputs_damage_all(view->server);
	free(view);
}

static void on_xdg_toplevel_request_move(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, request_move);
	struct il_input *input = &view->server->input;
	struct il_output *output = il_output_primary(view->server);
	if (!output || !view->mapped) {
		return;
	}
	int vp_w, vp_h;
	il_output_logical_size(output, &vp_w, &vp_h);

	double cur_wx, cur_wy;
	il_canvas_screen_to_world(&view->server->canvas, vp_w, vp_h,
			input->last_ptr_sx, input->last_ptr_sy, &cur_wx, &cur_wy);

	input->grabbed_view = view;
	input->cursor_mode = IL_CURSOR_MOVE_VIEW;
	input->grab_wx = cur_wx - view->wx;
	input->grab_wy = cur_wy - view->wy;
}

static void on_xdg_toplevel_request_resize(struct wl_listener *listener, void *data)
{
	struct il_view *view = wl_container_of(listener, view, request_resize);
	struct wlr_xdg_toplevel_resize_event *event = data;
	struct il_input *input = &view->server->input;
	struct il_output *output = il_output_primary(view->server);
	if (!output || !view->mapped) {
		return;
	}
	int vp_w, vp_h;
	il_output_logical_size(output, &vp_w, &vp_h);

	double cur_wx, cur_wy;
	il_canvas_screen_to_world(&view->server->canvas, vp_w, vp_h,
			input->last_ptr_sx, input->last_ptr_sy, &cur_wx, &cur_wy);

	input->grabbed_view = view;
	input->cursor_mode = IL_CURSOR_RESIZE_VIEW;
	input->resize_edges = event->edges;
	input->grab_wx = cur_wx;
	input->grab_wy = cur_wy;
	input->grab_geobox.x = (int)llround(view->wx);
	input->grab_geobox.y = (int)llround(view->wy);
	input->grab_geobox.width = view->width;
	input->grab_geobox.height = view->height;
}

static void on_xdg_toplevel_request_maximize(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, request_maximize);
	if (!view->xdg_toplevel->base->initialized) {
		return;
	}
	struct il_output *output = il_output_primary(view->server);
	if (output && view->xdg_toplevel->requested.maximized) {
		int vp_w, vp_h;
		il_output_logical_size(output, &vp_w, &vp_h);
		view->wx = view->server->canvas.cam_x - (double)vp_w * 0.5;
		view->wy = view->server->canvas.cam_y - (double)vp_h * 0.5;
		wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, true);
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, vp_w, vp_h);
	} else {
		wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, false);
		wlr_xdg_surface_schedule_configure(view->xdg_toplevel->base);
	}
}

static void on_xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, request_fullscreen);
	if (!view->xdg_toplevel->base->initialized) {
		return;
	}
	wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel,
			view->xdg_toplevel->requested.fullscreen);
	wlr_xdg_surface_schedule_configure(view->xdg_toplevel->base);
}

static void on_new_xdg_toplevel(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *xdg_toplevel = data;

	struct il_view *view = calloc(1, sizeof(*view));
	view->server = server;
	view->type = IL_VIEW_XDG;
	view->xdg_toplevel = xdg_toplevel;
	view->wx = server->canvas.cam_x - 320.0;
	view->wy = server->canvas.cam_y - 240.0;

	wl_list_insert(&server->views, &view->link);

	struct wlr_surface *surface = xdg_toplevel->base->surface;
	view->map.notify = on_xdg_toplevel_map;
	wl_signal_add(&surface->events.map, &view->map);

	view->unmap.notify = on_xdg_toplevel_unmap;
	wl_signal_add(&surface->events.unmap, &view->unmap);

	view->commit.notify = on_xdg_toplevel_commit;
	wl_signal_add(&surface->events.commit, &view->commit);

	view->destroy.notify = on_xdg_toplevel_destroy;
	wl_signal_add(&xdg_toplevel->events.destroy, &view->destroy);

	view->request_move.notify = on_xdg_toplevel_request_move;
	wl_signal_add(&xdg_toplevel->events.request_move, &view->request_move);

	view->request_resize.notify = on_xdg_toplevel_request_resize;
	wl_signal_add(&xdg_toplevel->events.request_resize, &view->request_resize);

	view->request_maximize.notify = on_xdg_toplevel_request_maximize;
	wl_signal_add(&xdg_toplevel->events.request_maximize, &view->request_maximize);

	view->request_fullscreen.notify = on_xdg_toplevel_request_fullscreen;
	wl_signal_add(&xdg_toplevel->events.request_fullscreen, &view->request_fullscreen);
}

struct il_popup {
	struct wlr_xdg_popup *xdg_popup;
	struct il_server *server;
	struct wl_listener commit;
	struct wl_listener destroy;
};

static void on_popup_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_popup *popup = wl_container_of(listener, popup, commit);
	if (popup->xdg_popup->base->initial_commit) {
		wlr_xdg_surface_schedule_configure(popup->xdg_popup->base);
	} else {
		il_outputs_damage_all(popup->server);
	}
}

static void on_popup_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_popup *popup = wl_container_of(listener, popup, destroy);
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->destroy.link);
	il_outputs_damage_all(popup->server);
	free(popup);
}

static void on_new_xdg_popup(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_xdg_popup);
	struct wlr_xdg_popup *xdg_popup = data;

	struct il_popup *popup = calloc(1, sizeof(*popup));
	popup->xdg_popup = xdg_popup;
	popup->server = server;

	popup->commit.notify = on_popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);

	popup->destroy.notify = on_popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

void il_xdg_shell_init(struct il_server *server)
{
	server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 5);
	wlr_xdg_decoration_manager_v1_create(server->wl_display);

	server->new_xdg_toplevel.notify = on_new_xdg_toplevel;
	wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_xdg_toplevel);

	server->new_xdg_popup.notify = on_new_xdg_popup;
	wl_signal_add(&server->xdg_shell->events.new_popup, &server->new_xdg_popup);
}
