#include "infiniland/view.h"
#include "infiniland/canvas.h"
#include "infiniland/input.h"
#include "infiniland/output.h"
#include "infiniland/persistence.h"
#include "infiniland/render.h"
#include "infiniland/server.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/xwayland.h>

struct il_xwayland_or {
	struct wl_list link; /* il_server.xwayland_or_views */
	struct il_server *server;
	struct wlr_xwayland_surface *xs;
	bool associated;
	bool mapped;

	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
};

void il_xwayland_sync_geometry(struct il_view *view)
{
	if (!view || view->type != IL_VIEW_XWAYLAND || !view->xwayland_surface) {
		return;
	}
	int w = view->width > 0 ? view->width : 640;
	int h = view->height > 0 ? view->height : 480;
	/*
	 * Keep X11 root coordinates at (0, 0) so all pixels stay inside XWayland's
	 * root Screen bounds even when the canvas camera or view is at negative coords.
	 */
	wlr_xwayland_surface_configure(view->xwayland_surface,
			0, 0, (uint16_t)w, (uint16_t)h);
}

static void activate_xwayland_now(struct il_view *view)
{
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	if (!xs) {
		return;
	}
	enum wlr_xwayland_icccm_input_model im =
		wlr_xwayland_surface_icccm_input_model(xs);
	wlr_log(WLR_INFO, "XWayland activate=1 win=0x%x title=%s or=%d fs=%d im=%d mapped=%d min=%d",
			xs->window_id, xs->title ? xs->title : "(null)",
			xs->override_redirect ? 1 : 0, xs->fullscreen ? 1 : 0, (int)im,
			view->mapped ? 1 : 0, xs->minimized ? 1 : 0);

	xcb_connection_t *conn = view->server->xwayland
		? wlr_xwayland_get_xwm_connection(view->server->xwayland)
		: NULL;

	if (!xs->override_redirect) {
		/*
		 * Do not pre-call wlr_xwayland_surface_offer_focus() before
		 * wlr_xwayland_surface_activate(): wlroots sets xwm->offered_focus
		 * and then skips xwm_set_focused_window() inside activate().
		 * wlroots already sends WM_TAKE_FOCUS for GLOBAL input-model clients
		 * without violating ICCCM by calling XSetInputFocus itself.
		 */
		wlr_xwayland_surface_activate(xs, true);
		if (view->mapped) {
			wlr_xwayland_surface_restack(xs, NULL, XCB_STACK_MODE_ABOVE);
			if (conn && xs->window_id != XCB_WINDOW_NONE) {
				uint32_t stack_mode = XCB_STACK_MODE_ABOVE;
				xcb_configure_window(conn, xs->window_id,
						XCB_CONFIG_WINDOW_STACK_MODE, &stack_mode);
				xcb_flush(conn);
			}
		}
		return;
	}

	if (!conn || xs->window_id == XCB_WINDOW_NONE || !view->mapped) {
		return;
	}
	uint32_t stack_mode = XCB_STACK_MODE_ABOVE;
	xcb_configure_window(conn, xs->window_id,
			XCB_CONFIG_WINDOW_STACK_MODE, &stack_mode);
	xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT,
			xs->window_id, XCB_CURRENT_TIME);
	xcb_flush(conn);
}

static int restore_activate_timer_cb(void *data)
{
	struct il_view *view = data;
	if (view->restore_activate_timer) {
		wl_event_source_remove(view->restore_activate_timer);
		view->restore_activate_timer = NULL;
	}
	if (!il_view_is_visible(view) || !view->xwayland_surface ||
	    view->server->views.next != &view->link) {
		return 0;
	}
	activate_xwayland_now(view);
	return 0;
}

void il_xwayland_set_activated(struct il_view *view, bool activated)
{
	if (!view || view->type != IL_VIEW_XWAYLAND || !view->xwayland_surface) {
		return;
	}
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	if (!activated) {
		if (view->restore_activate_timer) {
			wl_event_source_remove(view->restore_activate_timer);
			view->restore_activate_timer = NULL;
		}
		enum wlr_xwayland_icccm_input_model im =
			wlr_xwayland_surface_icccm_input_model(xs);
		wlr_log(WLR_INFO, "XWayland activate=0 win=0x%x title=%s or=%d fs=%d im=%d mapped=%d min=%d",
				xs->window_id, xs->title ? xs->title : "(null)",
				xs->override_redirect ? 1 : 0, xs->fullscreen ? 1 : 0, (int)im,
				view->mapped ? 1 : 0, xs->minimized ? 1 : 0);
		wlr_xwayland_surface_activate(xs, false);
		if (xs->override_redirect) {
			xcb_connection_t *conn = view->server->xwayland
				? wlr_xwayland_get_xwm_connection(view->server->xwayland)
				: NULL;
			if (conn && xs->window_id != XCB_WINDOW_NONE) {
				xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT,
						XCB_INPUT_FOCUS_NONE, XCB_CURRENT_TIME);
				xcb_flush(conn);
			}
		}
		return;
	}

	if (view->restore_activate_timer) {
		return;
	}

	if (xs->minimized) {
		/*
		 * Unminimize first and defer activation briefly so Wine processes
		 * NormalState / SC_RESTORE and clears WS_MINIMIZE before receiving
		 * WM_TAKE_FOCUS + WM_ACTIVATEAPP(TRUE).
		 */
		wlr_log(WLR_INFO, "XWayland unminimize win=0x%x title=%s (deferring activate)",
				xs->window_id, xs->title ? xs->title : "(null)");
		wlr_xwayland_surface_set_minimized(xs, false);
		view->minimized_on_canvas = false;
		if (!view->restore_activate_timer) {
			view->restore_activate_timer = wl_event_loop_add_timer(
					view->server->wl_event_loop,
					restore_activate_timer_cb, view);
		}
		if (view->restore_activate_timer) {
			wl_event_source_timer_update(view->restore_activate_timer, 80);
			return;
		}
	}

	activate_xwayland_now(view);
}

/* ---------------- Override-redirect popups / menus / tooltips ---------------- */

static struct il_view *manage_xwayland_surface(struct il_server *server,
		struct wlr_xwayland_surface *xs, bool map_immediately);

static bool is_popup_or_type(const struct wlr_xwayland_surface *xs)
{
	static const enum wlr_xwayland_net_wm_window_type popup_types[] = {
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_MENU,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DND,
	};
	for (size_t i = 0; i < sizeof(popup_types) / sizeof(popup_types[0]); i++) {
		if (wlr_xwayland_surface_has_window_type(xs, popup_types[i])) {
			return true;
		}
	}
	return false;
}

static bool should_promote_or_to_view(const struct wlr_xwayland_surface *xs, int w, int h)
{
	if (!xs || !xs->surface || xs->parent != NULL || is_popup_or_type(xs)) {
		return false;
	}
	if (xs->fullscreen ||
	    wlr_xwayland_surface_has_window_type(xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL)) {
		return true;
	}
	return (w >= 600 && h >= 400);
}

static void on_or_dissociate(struct wl_listener *listener, void *data);

static void destroy_or_wrapper(struct il_xwayland_or *orv)
{
	if (orv->associated) {
		on_or_dissociate(&orv->dissociate, NULL);
	}
	wl_list_remove(&orv->associate.link);
	wl_list_remove(&orv->dissociate.link);
	wl_list_remove(&orv->destroy.link);
	wl_list_remove(&orv->link);
	il_outputs_damage_all(orv->server);
	free(orv);
}

static void on_or_map(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xwayland_or *orv = wl_container_of(listener, orv, map);
	struct wlr_xwayland_surface *xs = orv->xs;
	struct wlr_surface *surface = xs ? xs->surface : NULL;
	int w = xs->width > 0 ? xs->width : (surface ? surface->current.width : 0);
	int h = xs->height > 0 ? xs->height : (surface ? surface->current.height : 0);

	if (should_promote_or_to_view(xs, w, h)) {
		struct il_server *server = orv->server;
		destroy_or_wrapper(orv);
		manage_xwayland_surface(server, xs, true);
		return;
	}

	orv->mapped = true;
	wl_list_remove(&orv->link);
	wl_list_insert(&orv->server->xwayland_or_views, &orv->link);

	struct il_output *primary = il_output_primary(orv->server);
	if (primary && surface) {
		wlr_surface_send_enter(surface, primary->wlr_output);
	}
	il_outputs_damage_all(orv->server);
}

static void on_or_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xwayland_or *orv = wl_container_of(listener, orv, unmap);
	orv->mapped = false;
	il_outputs_damage_all(orv->server);
}

static void on_or_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xwayland_or *orv = wl_container_of(listener, orv, commit);
	if (orv->mapped) {
		il_outputs_damage_all(orv->server);
	}
}

static void on_or_associate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xwayland_or *orv = wl_container_of(listener, orv, associate);
	if (orv->associated || !orv->xs->surface) {
		return;
	}
	orv->associated = true;
	orv->map.notify = on_or_map;
	wl_signal_add(&orv->xs->surface->events.map, &orv->map);
	orv->unmap.notify = on_or_unmap;
	wl_signal_add(&orv->xs->surface->events.unmap, &orv->unmap);
	orv->commit.notify = on_or_commit;
	wl_signal_add(&orv->xs->surface->events.commit, &orv->commit);
}

static void on_or_dissociate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xwayland_or *orv = wl_container_of(listener, orv, dissociate);
	orv->mapped = false;
	if (!orv->associated) {
		return;
	}
	orv->associated = false;
	wl_list_remove(&orv->map.link);
	wl_list_remove(&orv->unmap.link);
	wl_list_remove(&orv->commit.link);
	il_outputs_damage_all(orv->server);
}

static void on_or_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xwayland_or *orv = wl_container_of(listener, orv, destroy);
	destroy_or_wrapper(orv);
}

static struct il_view *find_or_owner(struct il_server *server,
		const struct wlr_xwayland_surface *or_xs)
{
	if (!or_xs) {
		return NULL;
	}
	struct il_view *v;
	if (or_xs->parent) {
		wl_list_for_each(v, &server->views, link) {
			if (v->type == IL_VIEW_XWAYLAND && v->mapped &&
			    v->xwayland_surface == or_xs->parent) {
				return v;
			}
		}
	}
	if (or_xs->pid > 0) {
		wl_list_for_each(v, &server->views, link) {
			if (v->type == IL_VIEW_XWAYLAND && v->mapped &&
			    v->xwayland_surface && v->xwayland_surface->pid == or_xs->pid) {
				return v;
			}
		}
	}
	return NULL;
}

static void or_world_origin(struct il_server *server,
		const struct il_xwayland_or *orv, double *out_wx, double *out_wy)
{
	struct il_view *owner = find_or_owner(server, orv->xs);
	if (owner && owner->xwayland_surface) {
		*out_wx = owner->wx + (double)(orv->xs->x - owner->xwayland_surface->x);
		*out_wy = owner->wy + (double)(orv->xs->y - owner->xwayland_surface->y);
	} else {
		int vp_w = 1280, vp_h = 800;
		struct il_output *primary = il_output_primary(server);
		if (primary) {
			il_output_logical_size(primary, &vp_w, &vp_h);
		}
		*out_wx = server->canvas.cam_x - (double)vp_w * 0.5 + (double)orv->xs->x;
		*out_wy = server->canvas.cam_y - (double)vp_h * 0.5 + (double)orv->xs->y;
	}
}

struct il_view *il_xwayland_or_at(struct il_server *server,
		double wx, double wy, struct wlr_surface **out_surface,
		double *out_sx, double *out_sy)
{
	struct il_xwayland_or *orv;
	wl_list_for_each(orv, &server->xwayland_or_views, link) {
		if (!orv->mapped || !orv->xs || !orv->xs->surface) {
			continue;
		}
		double base_wx = 0.0, base_wy = 0.0;
		or_world_origin(server, orv, &base_wx, &base_wy);
		double sub_x = 0.0, sub_y = 0.0;
		struct wlr_surface *found = wlr_surface_surface_at(orv->xs->surface,
				wx - base_wx, wy - base_wy, &sub_x, &sub_y);
		if (found) {
			if (out_surface) *out_surface = found;
			if (out_sx) *out_sx = sub_x;
			if (out_sy) *out_sy = sub_y;
			return find_or_owner(server, orv->xs);
		}
	}
	return NULL;
}

struct xw_or_render_ctx {
	struct wlr_render_pass *pass;
	struct wlr_output *output;
	const struct il_canvas *canvas;
	int vp_w, vp_h;
	double base_x, base_y;
	const struct timespec *now;
};

static void render_or_surface_cb(struct wlr_surface *surface, int sx, int sy, void *data)
{
	struct xw_or_render_ctx *ctx = data;
	struct wlr_texture *tex = wlr_surface_get_texture(surface);
	if (!tex) {
		return;
	}
	double wx = ctx->base_x + (double)sx;
	double wy = ctx->base_y + (double)sy;
	double px, py;
	il_canvas_world_to_screen(ctx->canvas, ctx->vp_w, ctx->vp_h, wx, wy, &px, &py);
	double pw = (double)surface->current.width * ctx->canvas->zoom;
	double ph = (double)surface->current.height * ctx->canvas->zoom;
	if (pw <= 0.5 || ph <= 0.5) {
		return;
	}
	struct wlr_fbox src_box = {0};
	wlr_surface_get_buffer_source_box(surface, &src_box);
	wlr_render_pass_add_texture(ctx->pass, &(struct wlr_render_texture_options){
		.texture = tex,
		.src_box = src_box,
		.dst_box = il_render_to_buffer_box(ctx->output, px, py, pw, ph),
		.clip = il_render_current_clip(),
		.transform = ctx->output->transform,
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
	});
	wlr_surface_send_frame_done(surface, ctx->now);
}

void il_xwayland_render_or(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h, const struct timespec *now)
{
	struct il_server *server = output->server;
	struct il_xwayland_or *orv;
	wl_list_for_each_reverse(orv, &server->xwayland_or_views, link) {
		if (!orv->mapped || !orv->xs || !orv->xs->surface) {
			continue;
		}
		double base_wx = 0.0, base_wy = 0.0;
		or_world_origin(server, orv, &base_wx, &base_wy);
		struct xw_or_render_ctx ctx = {
			.pass = pass,
			.output = output->wlr_output,
			.canvas = &server->canvas,
			.vp_w = vp_w,
			.vp_h = vp_h,
			.base_x = base_wx,
			.base_y = base_wy,
			.now = now,
		};
		wlr_surface_for_each_surface(orv->xs->surface, render_or_surface_cb, &ctx);
	}
}

/* ---------------- Managed XWayland toplevel views ---------------- */

static void apply_initial_xwayland_size(struct il_view *view)
{
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	if (!xs || xs->parent != NULL || xs->modal || xs->override_redirect || xs->fullscreen) {
		return;
	}
	if (xs->size_hints) {
		int min_w = xs->size_hints->min_width;
		int max_w = xs->size_hints->max_width;
		int min_h = xs->size_hints->min_height;
		int max_h = xs->size_hints->max_height;
		if ((min_w > 0 && max_w > 0 && min_w == max_w) ||
		    (min_h > 0 && max_h > 0 && min_h == max_h)) {
			return;
		}
	}

	struct il_output *primary = il_output_primary(view->server);
	if (!primary) {
		return;
	}
	int vp_w = 0, vp_h = 0;
	il_output_logical_size(primary, &vp_w, &vp_h);
	if (vp_w <= 120 || vp_h <= 120) {
		return;
	}

	int tw = (int)llround((double)vp_w * 0.82);
	int th = (int)llround((double)vp_h * 0.82);
	if (tw >= 160 && th >= 120) {
		view->width = tw;
		view->height = th;
		il_xwayland_sync_geometry(view);
	}
}

static void on_xs_map(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, map);
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	struct wlr_surface *surface = il_view_surface(view);
	bool restored_minimized = view->minimized_on_canvas;

	view->minimized_on_canvas = false;
	view->width = xs->width > 0 ? xs->width : (surface ? surface->current.width : 640);
	view->height = xs->height > 0 ? xs->height : (surface ? surface->current.height : 480);
	if (view->width <= 0) view->width = 640;
	if (view->height <= 0) view->height = 480;
	view->mapped = true;
	wlr_log(WLR_INFO, "XWayland map win=0x%x title=%s %dx%d or=%d fs=%d restored=%d",
			xs->window_id, xs->title ? xs->title : "(null)",
			view->width, view->height,
			xs->override_redirect ? 1 : 0, xs->fullscreen ? 1 : 0,
			restored_minimized ? 1 : 0);

	if (restored_minimized) {
		/* Preserve the window's infinite-canvas position across minimize/restore. */
		struct il_output *primary = il_output_primary(view->server);
		if (primary && surface) {
			wlr_surface_send_enter(surface, primary->wlr_output);
			wlr_fractional_scale_v1_notify_scale(surface, primary->wlr_output->scale);
		}
		il_xwayland_sync_geometry(view);
		if (xs->fullscreen) {
			wlr_xwayland_surface_set_fullscreen(xs, true);
		}
		il_view_focus(view);
		return;
	}

	apply_initial_xwayland_size(view);
	il_view_place_initial(view);
	if (xs->fullscreen) {
		wlr_xwayland_surface_set_fullscreen(xs, true);
	}
}

static void on_xs_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, unmap);
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	view->mapped = false;
	view->minimized_on_canvas = (xs && xs->minimized);
	il_view_clear_focus_refs(view);
}

static void on_xs_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, commit);
	struct wlr_surface *surface = il_view_surface(view);
	if (!surface) {
		return;
	}
	int new_w = surface->current.width > 0 ? surface->current.width : view->width;
	int new_h = surface->current.height > 0 ? surface->current.height : view->height;
	il_view_apply_resize_commit(view, new_w, new_h, 0, 0);
}

static void on_xs_associate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, associate);
	struct wlr_surface *surface = il_view_surface(view);
	if (!surface || view->map.notify) {
		return;
	}
	view->map.notify = on_xs_map;
	wl_signal_add(&surface->events.map, &view->map);
	view->unmap.notify = on_xs_unmap;
	wl_signal_add(&surface->events.unmap, &view->unmap);
	view->commit.notify = on_xs_commit;
	wl_signal_add(&surface->events.commit, &view->commit);
}

static void on_xs_dissociate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, dissociate);
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	if (view->mapped) {
		view->mapped = false;
		il_view_clear_focus_refs(view);
	}
	view->minimized_on_canvas = (xs && xs->minimized);
	if (view->map.notify) {
		wl_list_remove(&view->map.link);
		wl_list_remove(&view->unmap.link);
		wl_list_remove(&view->commit.link);
		view->map.notify = NULL;
		view->unmap.notify = NULL;
		view->commit.notify = NULL;
	}
}

static void on_xs_request_configure(struct wl_listener *listener, void *data)
{
	struct il_view *view = wl_container_of(listener, view, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (!view->xwayland_surface) {
		return;
	}
	if (ev->width > 0) view->width = ev->width;
	if (ev->height > 0) view->height = ev->height;
	il_xwayland_sync_geometry(view);
}

static void on_xs_request_move(struct wl_listener *listener, void *data)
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

static void on_xs_request_resize(struct wl_listener *listener, void *data)
{
	struct il_view *view = wl_container_of(listener, view, request_resize);
	struct wlr_xwayland_resize_event *ev = data;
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
	input->resize_edges = ev->edges;
	input->resize_corner = IL_CHROME_NONE;
	input->grab_aspect = 0.0;
	view->pin_right = (ev->edges & WLR_EDGE_LEFT) != 0;
	view->pin_bottom = (ev->edges & WLR_EDGE_TOP) != 0;
	view->pinned_right_wx = view->wx + (double)view->width;
	view->pinned_bottom_wy = view->wy + (double)view->height;
	input->grab_wx = cur_wx;
	input->grab_wy = cur_wy;
	input->grab_geobox.x = (int)llround(view->wx);
	input->grab_geobox.y = (int)llround(view->wy);
	input->grab_geobox.width = view->width;
	input->grab_geobox.height = view->height;
}

static void on_xs_request_maximize(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, request_maximize);
	if (view->mapped) {
		il_view_toggle_maximize(view);
	}
}

static void on_xs_request_fullscreen(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, request_fullscreen);
	if (view->xwayland_surface) {
		wlr_xwayland_surface_set_fullscreen(view->xwayland_surface,
				view->xwayland_surface->fullscreen);
	}
}

static void on_xs_request_minimize(struct wl_listener *listener, void *data)
{
	struct il_view *view = wl_container_of(listener, view, request_minimize);
	const struct wlr_xwayland_minimize_event *ev = data;
	struct wlr_xwayland_surface *xs = view->xwayland_surface;
	if (!xs) {
		return;
	}
	wlr_log(WLR_INFO, "XWayland request_minimize=%d win=0x%x",
			ev->minimize ? 1 : 0, xs->window_id);
	/*
	 * Honor WM_CHANGE_STATE / _NET_WM_STATE_HIDDEN so Wine finishes its
	 * WM_STATE transition instead of ping-ponging focus, while preserving a
	 * clickable canvas placeholder card to unminimize on refocus.
	 */
	wlr_xwayland_surface_set_minimized(xs, ev->minimize);
	if (ev->minimize) {
		view->minimized_on_canvas = true;
		il_outputs_damage_all(view->server);
	} else if (il_view_is_visible(view)) {
		il_view_focus(view);
	}
}

static void on_xs_request_activate(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, request_activate);
	if (il_view_is_visible(view)) {
		il_view_focus(view);
	}
}

static void on_xs_meta_changed(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, set_title);
	if (il_view_is_visible(view)) {
		il_outputs_damage_all(view->server);
	}
}

static void on_xs_class_changed(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, set_class);
	if (view->mapped) {
		il_outputs_damage_all(view->server);
	}
}

static void on_xs_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, destroy);
	if (view->restore_activate_timer) {
		wl_event_source_remove(view->restore_activate_timer);
		view->restore_activate_timer = NULL;
	}
	on_xs_dissociate(&view->dissociate, NULL);

	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->request_minimize.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_class.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->link);

	il_outputs_damage_all(view->server);
	free(view);
}

static struct il_view *manage_xwayland_surface(struct il_server *server,
		struct wlr_xwayland_surface *xs, bool map_immediately)
{
	struct il_view *view = calloc(1, sizeof(*view));
	if (!view) {
		return NULL;
	}
	view->server = server;
	view->type = IL_VIEW_XWAYLAND;
	view->xwayland_surface = xs;
	view->wx = server->canvas.cam_x - 320.0;
	view->wy = server->canvas.cam_y - 240.0;
	wl_list_insert(&server->views, &view->link);

	view->associate.notify = on_xs_associate;
	wl_signal_add(&xs->events.associate, &view->associate);
	view->dissociate.notify = on_xs_dissociate;
	wl_signal_add(&xs->events.dissociate, &view->dissociate);
	view->request_configure.notify = on_xs_request_configure;
	wl_signal_add(&xs->events.request_configure, &view->request_configure);
	view->request_move.notify = on_xs_request_move;
	wl_signal_add(&xs->events.request_move, &view->request_move);
	view->request_resize.notify = on_xs_request_resize;
	wl_signal_add(&xs->events.request_resize, &view->request_resize);
	view->request_maximize.notify = on_xs_request_maximize;
	wl_signal_add(&xs->events.request_maximize, &view->request_maximize);
	view->request_fullscreen.notify = on_xs_request_fullscreen;
	wl_signal_add(&xs->events.request_fullscreen, &view->request_fullscreen);
	view->request_minimize.notify = on_xs_request_minimize;
	wl_signal_add(&xs->events.request_minimize, &view->request_minimize);
	view->request_activate.notify = on_xs_request_activate;
	wl_signal_add(&xs->events.request_activate, &view->request_activate);
	view->set_title.notify = on_xs_meta_changed;
	wl_signal_add(&xs->events.set_title, &view->set_title);
	view->set_class.notify = on_xs_class_changed;
	wl_signal_add(&xs->events.set_class, &view->set_class);
	view->destroy.notify = on_xs_destroy;
	wl_signal_add(&xs->events.destroy, &view->destroy);

	if (xs->surface) {
		on_xs_associate(&view->associate, NULL);
		if (map_immediately) {
			on_xs_map(&view->map, NULL);
		}
	}
	return view;
}

static void on_xwayland_new_surface(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, xwayland_new_surface);
	struct wlr_xwayland_surface *xs = data;

	if (xs->override_redirect) {
		struct il_xwayland_or *orv = calloc(1, sizeof(*orv));
		if (!orv) {
			return;
		}
		orv->server = server;
		orv->xs = xs;
		wl_list_insert(&server->xwayland_or_views, &orv->link);

		orv->associate.notify = on_or_associate;
		wl_signal_add(&xs->events.associate, &orv->associate);
		orv->dissociate.notify = on_or_dissociate;
		wl_signal_add(&xs->events.dissociate, &orv->dissociate);
		orv->destroy.notify = on_or_destroy;
		wl_signal_add(&xs->events.destroy, &orv->destroy);
		if (xs->surface) {
			on_or_associate(&orv->associate, NULL);
		}
		return;
	}

	manage_xwayland_surface(server, xs, false);
}

static void on_xwayland_ready(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_server *server = wl_container_of(listener, server, xwayland_ready);
	wlr_xwayland_set_seat(server->xwayland, server->seat);

	struct il_output *primary = il_output_primary(server);
	if (primary) {
		int vp_w = 0, vp_h = 0;
		il_output_logical_size(primary, &vp_w, &vp_h);
		if (vp_w > 0 && vp_h > 0) {
			struct wlr_box wa = { .x = 0, .y = 0, .width = vp_w, .height = vp_h };
			wlr_xwayland_set_workareas(server->xwayland, &wa, 1);
		}
	}

	if (server->input.cursor_mgr) {
		struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(
				server->input.cursor_mgr, "default", 1);
		if (xc && xc->image_count > 0) {
			struct wlr_xcursor_image *img = xc->images[0];
			wlr_xwayland_set_cursor(server->xwayland,
					wlr_xcursor_image_get_buffer(img),
					(int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
		}
	}
	wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s",
			server->xwayland->display_name ? server->xwayland->display_name : "(unset)");
}

void il_xwayland_init(struct il_server *server)
{
	wl_list_init(&server->xwayland_or_views);
	server->xwayland = wlr_xwayland_create(server->wl_display, server->compositor, true);
	if (!server->xwayland) {
		wlr_log(WLR_ERROR, "Failed to initialize XWayland (X11 apps unavailable)");
		return;
	}

	server->xwayland_ready.notify = on_xwayland_ready;
	wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);

	server->xwayland_new_surface.notify = on_xwayland_new_surface;
	wl_signal_add(&server->xwayland->events.new_surface, &server->xwayland_new_surface);

	if (server->xwayland->display_name && server->xwayland->display_name[0] != '\0') {
		setenv("DISPLAY", server->xwayland->display_name, true);
		wlr_log(WLR_INFO, "XWayland listening lazily on DISPLAY=%s",
				server->xwayland->display_name);
	}
}

void il_xwayland_fini(struct il_server *server)
{
	if (!server->xwayland) {
		return;
	}
	wl_list_remove(&server->xwayland_ready.link);
	wl_list_remove(&server->xwayland_new_surface.link);
	wlr_xwayland_destroy(server->xwayland);
	server->xwayland = NULL;
}
