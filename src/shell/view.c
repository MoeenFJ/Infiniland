#include "infiniland/view.h"
#include "infiniland/canvas.h"
#include "infiniland/input.h"
#include "infiniland/output.h"
#include "infiniland/overview.h"
#include "infiniland/persistence.h"
#include "infiniland/server.h"
#include "infiniland/text_input.h"

#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/xwayland.h>
#include <xcb/xproto.h>

#include "xdg-shell-protocol.h"

struct wlr_surface *il_view_surface(const struct il_view *view)
{
	if (!view) {
		return NULL;
	}
	if (view->type == IL_VIEW_XWAYLAND) {
		return view->xwayland_surface ? view->xwayland_surface->surface : NULL;
	}
	if (!view->xdg_toplevel || !view->xdg_toplevel->base) {
		return NULL;
	}
	return view->xdg_toplevel->base->surface;
}

struct il_view *il_view_parent(const struct il_view *view)
{
	if (!view || !view->server) {
		return NULL;
	}
	if (view->type == IL_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->parent &&
	    view->xdg_toplevel->parent->base) {
		return view->xdg_toplevel->parent->base->data;
	}
	if (view->type == IL_VIEW_XWAYLAND && view->xwayland_surface &&
	    view->xwayland_surface->parent) {
		struct il_view *v;
		wl_list_for_each(v, &view->server->views, link) {
			if (v->type == IL_VIEW_XWAYLAND &&
			    v->xwayland_surface == view->xwayland_surface->parent) {
				return v;
			}
		}
	}
	return NULL;
}

const char *il_view_title(const struct il_view *view)
{
	if (!view) {
		return NULL;
	}
	if (view->type == IL_VIEW_XWAYLAND) {
		return view->xwayland_surface ? view->xwayland_surface->title : NULL;
	}
	return view->xdg_toplevel ? view->xdg_toplevel->title : NULL;
}

const char *il_view_app_id(const struct il_view *view)
{
	if (!view) {
		return NULL;
	}
	if (view->type == IL_VIEW_XWAYLAND) {
		if (!view->xwayland_surface) {
			return NULL;
		}
		if (view->xwayland_surface->class && view->xwayland_surface->class[0]) {
			return view->xwayland_surface->class;
		}
		return view->xwayland_surface->instance;
	}
	return view->xdg_toplevel ? view->xdg_toplevel->app_id : NULL;
}

struct il_view *il_view_from_wlr_surface(struct il_server *server,
		struct wlr_surface *surface)
{
	if (!server || !surface) {
		return NULL;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	if (!root) {
		root = surface;
	}
	struct il_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (il_view_surface(view) == root) {
			return view;
		}
	}
	return NULL;
}

void il_view_send_close(struct il_view *view)
{
	if (!view) {
		return;
	}
	if (view->type == IL_VIEW_XWAYLAND) {
		if (view->xwayland_surface) {
			wlr_xwayland_surface_close(view->xwayland_surface);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_send_close(view->xdg_toplevel);
	}
}

void il_view_set_size(struct il_view *view, int width, int height)
{
	if (!view) {
		return;
	}
	if (view->type == IL_VIEW_XWAYLAND) {
		if (view->xwayland_surface) {
			view->width = width;
			view->height = height;
			il_xwayland_sync_geometry(view);
		}
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, width, height);
	}
}

void il_view_set_activated(struct il_view *view, bool activated)
{
	if (!view) {
		return;
	}
	if (view->type == IL_VIEW_XWAYLAND) {
		il_xwayland_set_activated(view, activated);
	} else if (view->xdg_toplevel) {
		wlr_xdg_toplevel_set_activated(view->xdg_toplevel, activated);
	}
}

void il_view_get_world_box(const struct il_view *view,
		double *wx, double *wy, double *ww, double *wh)
{
	if (view->type == IL_VIEW_XWAYLAND) {
		*wx = view->wx;
		*wy = view->wy;
		*ww = (double)(view->width > 0 ? view->width : 640);
		*wh = (double)(view->height > 0 ? view->height : 480);
		return;
	}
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

void il_view_clear_snap_guides(struct il_server *server)
{
	if (server->snap_guide.has_x || server->snap_guide.has_y) {
		server->snap_guide.has_x = false;
		server->snap_guide.has_y = false;
		il_outputs_damage_all(server);
	}
}

void il_view_move_snapped(struct il_view *view, double cand_wx, double cand_wy)
{
	struct il_server *server = view->server;
	int geo_x = 0, geo_y = 0;
	double vw = (double)(view->width > 0 ? view->width : 640);
	double vh = (double)(view->height > 0 ? view->height : 480);
	if (view->type == IL_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base) {
		struct wlr_box geo = view->xdg_toplevel->base->geometry;
		geo_x = geo.x;
		geo_y = geo.y;
		if (geo.width > 0) vw = (double)geo.width;
		if (geo.height > 0) vh = (double)geo.height;
	}
	double vx = cand_wx + (double)geo_x;
	double vy = cand_wy + (double)geo_y;

	double thresh = (server->config.window_snap_px > 0.0)
		? (server->config.window_snap_px / server->canvas.zoom)
		: 0.0;
	double best_dx = thresh + 1.0;
	double best_dy = thresh + 1.0;
	double snap_dx = 0.0, snap_dy = 0.0;
	double guide_x = 0.0, guide_y = 0.0;
	bool has_x = false, has_y = false;

	const double gap_x = 6.0;
	const double gap_y_stack = IL_VIEW_TITLEBAR_H + 6.0;

	if (thresh > 0.0) {
		struct il_view *other;
		wl_list_for_each(other, &server->views, link) {
		if (other == view || !il_view_is_visible(other)) {
			continue;
		}
		double ox, oy, ow, oh;
		il_view_get_world_box(other, &ox, &oy, &ow, &oh);

		/* Vertical overlap check for horizontal side-by-side snapping */
		bool y_overlap = (vy + vh > oy - thresh) && (vy < oy + oh + thresh);
		/* Horizontal overlap check for vertical stacking snapping */
		bool x_overlap = (vx + vw > ox - thresh) && (vx < ox + ow + thresh);

		struct { double diff; double guide; bool ok; } x_cands[4] = {
			{ (ox + ow + gap_x) - vx,        ox + ow + gap_x * 0.5, y_overlap }, /* left -> other right */
			{ (ox - gap_x) - (vx + vw),      ox - gap_x * 0.5,      y_overlap }, /* right -> other left */
			{ ox - vx,                       ox,                    true },      /* align lefts */
			{ (ox + ow) - (vx + vw),         ox + ow,               true },      /* align rights */
		};
		for (int i = 0; i < 4; i++) {
			if (!x_cands[i].ok) continue;
			double ad = fabs(x_cands[i].diff);
			if (ad < thresh && ad < best_dx) {
				best_dx = ad;
				snap_dx = x_cands[i].diff;
				guide_x = x_cands[i].guide;
				has_x = true;
			}
		}

		struct { double diff; double guide; bool ok; } y_cands[4] = {
			{ (oy + oh + gap_y_stack) - vy,        oy + oh + 3.0, x_overlap }, /* top -> below other */
			{ (oy - gap_y_stack) - (vy + vh),      oy - 3.0,      x_overlap }, /* bottom -> above other */
			{ oy - vy,                             oy,            true },      /* align tops */
			{ (oy + oh) - (vy + vh),               oy + oh,       true },      /* align bottoms */
		};
		for (int i = 0; i < 4; i++) {
			if (!y_cands[i].ok) continue;
			double ad = fabs(y_cands[i].diff);
			if (ad < thresh && ad < best_dy) {
				best_dy = ad;
				snap_dy = y_cands[i].diff;
				guide_y = y_cands[i].guide;
				has_y = true;
			}
		}
		}
	}

	server->snap_guide.has_x = has_x;
	server->snap_guide.x_world = guide_x;
	server->snap_guide.has_y = has_y;
	server->snap_guide.y_world = guide_y;

	il_view_move_world(view,
			cand_wx + (has_x ? snap_dx : 0.0),
			cand_wy + (has_y ? snap_dy : 0.0));
}

void il_view_focus(struct il_view *view)
{
	if (!il_view_is_visible(view)) {
		return;
	}
	struct il_server *server = view->server;
	struct wlr_seat *seat = server->seat;
	struct wlr_surface *prev_surface = seat->keyboard_state.focused_surface;
	struct wlr_surface *surface = il_view_surface(view);

	if (view->mapped && surface && prev_surface == surface) {
		/* Still raise to top of stacking list and re-assert activation/X11 focus */
		wl_list_remove(&view->link);
		wl_list_insert(&server->views, &view->link);
		il_view_set_activated(view, true);
		il_outputs_damage_all(server);
		return;
	}

	if (prev_surface) {
		struct il_view *prev_view = il_view_from_wlr_surface(server, prev_surface);
		if (prev_view && prev_view != view) {
			/*
			 * Fullscreen XWayland clients (such as Wine/Proton DirectDraw
			 * games) reset their virtual display mode on X11 FocusOut and
			 * fail DDERR_WRONGMODE on refocus. Moving Wayland seat focus to
			 * a native Wayland view already routes all compositor input to
			 * the new view without deactivating X11 _NET_ACTIVE_WINDOW.
			 */
			bool keep_xw_fullscreen_active =
				prev_view->type == IL_VIEW_XWAYLAND &&
				prev_view->xwayland_surface &&
				prev_view->xwayland_surface->fullscreen &&
				view->type != IL_VIEW_XWAYLAND;
			if (!keep_xw_fullscreen_active) {
				il_view_set_activated(prev_view, false);
			}
		}
	}

	wl_list_remove(&view->link);
	wl_list_insert(&server->views, &view->link);

	il_view_set_activated(view, true);

	if (view->mapped && surface) {
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(seat);
		if (kb) {
			wlr_seat_keyboard_notify_enter(seat, surface,
					kb->keycodes, kb->num_keycodes, &kb->modifiers);
		} else {
			wlr_seat_keyboard_notify_enter(seat, surface, NULL, 0, NULL);
		}
		il_text_input_focus_surface(server, surface);
	} else {
		wlr_seat_keyboard_notify_clear_focus(seat);
	}
	il_outputs_damage_all(server);
}

void il_view_toggle_maximize(struct il_view *view)
{
	if (!view || !view->mapped) {
		return;
	}
	il_view_fit_and_focus(view);
}

static bool compute_view_fit(const struct il_view *view, int vp_w, int vp_h,
		double *out_cx, double *out_cy, double *out_zoom)
{
	if (!il_view_is_visible(view) || vp_w <= 0 || vp_h <= 0) {
		return false;
	}
	double wx, wy, ww, wh;
	il_view_get_world_box(view, &wx, &wy, &ww, &wh);
	if (ww <= 16.0 || wh <= 16.0) {
		return false;
	}
	double z = fmin((double)vp_w / ww, (double)vp_h / wh);
	if (z < IL_CANVAS_MIN_ZOOM) z = IL_CANVAS_MIN_ZOOM;
	if (z > IL_CANVAS_MAX_ZOOM) z = IL_CANVAS_MAX_ZOOM;
	*out_cx = wx + ww * 0.5;
	*out_cy = wy + wh * 0.5;
	*out_zoom = z;
	return true;
}

bool il_view_focus_frame(struct il_view *view)
{
	if (!il_view_is_visible(view)) {
		return false;
	}
	struct il_server *server = view->server;
	struct il_output *output = il_output_primary(server);
	if (!output) {
		return false;
	}
	int vp_w = 0, vp_h = 0;
	il_output_logical_size(output, &vp_w, &vp_h);

	double cx = 0.0, cy = 0.0, fit_zoom = 1.0;
	if (!compute_view_fit(view, vp_w, vp_h, &cx, &cy, &fit_zoom)) {
		return false;
	}

	il_view_focus(view);
	il_canvas_fly_to(&server->canvas, cx, cy, fit_zoom);
	server->canvas.snap_focused = true;
	il_outputs_damage_all(server);
	return true;
}

bool il_view_fit_and_focus(struct il_view *view)
{
	if (!il_view_is_visible(view)) {
		return false;
	}
	struct il_server *server = view->server;
	struct il_output *output = il_output_primary(server);
	if (!output) {
		return false;
	}
	int vp_w = 0, vp_h = 0;
	il_output_logical_size(output, &vp_w, &vp_h);
	if (vp_w <= 0 || vp_h <= 0) {
		return false;
	}

	double wx, wy, ww, wh;
	il_view_get_world_box(view, &wx, &wy, &ww, &wh);
	if (ww <= 16.0 || wh <= 16.0) {
		return false;
	}

	double cx = wx + ww * 0.5;
	double cy = wy + wh * 0.5;
	double screen_ar = (double)vp_w / (double)vp_h;
	double cur_ar = ww / wh;

	int target_w = (int)llround(ww);
	int target_h = (int)llround(wh);
	bool need_resize = (fabs(cur_ar - screen_ar) > 0.02);
	if (need_resize) {
		if (cur_ar < screen_ar) {
			/* Narrower/taller than screen: expand width just enough to match aspect ratio */
			target_h = (int)llround(wh);
			target_w = (int)llround(wh * screen_ar);
		} else {
			/* Wider/shorter than screen: expand height just enough to match aspect ratio */
			target_w = (int)llround(ww);
			target_h = (int)llround(ww / screen_ar);
		}
		if (target_w < 240) target_w = 240;
		if (target_h < 180) target_h = 180;

		int geo_x = 0, geo_y = 0;
		if (view->type == IL_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base) {
			struct wlr_box geo = view->xdg_toplevel->base->geometry;
			geo_x = geo.x;
			geo_y = geo.y;
		}
		view->pin_right = false;
		view->pin_bottom = false;
		view->wx = cx - ((double)target_w * 0.5) - (double)geo_x;
		view->wy = cy - ((double)target_h * 0.5) - (double)geo_y;
		il_view_set_size(view, target_w, target_h);
	}

	double fit_zoom = fmin((double)vp_w / (double)target_w, (double)vp_h / (double)target_h);
	if (fit_zoom < IL_CANVAS_MIN_ZOOM) fit_zoom = IL_CANVAS_MIN_ZOOM;
	if (fit_zoom > IL_CANVAS_MAX_ZOOM) fit_zoom = IL_CANVAS_MAX_ZOOM;

	il_view_focus(view);
	il_canvas_fly_to(&server->canvas, cx, cy, fit_zoom);
	server->canvas.snap_focused = true;
	il_outputs_damage_all(server);
	return true;
}

bool il_view_snap_magnetic(struct il_server *server)
{
	if (!server || !server->config.magnetic_focus_snap || server->canvas.locked ||
	    server->lockscreen.locked || server->overview.active ||
	    server->widgets.edit_mode || server->osk.open ||
	    server->launcher.open || server->power_panel.open ||
	    server->network_panel.open || server->bluetooth_panel.open) {
		return false;
	}
	struct il_output *output = il_output_primary(server);
	if (!output) {
		return false;
	}

	int vp_w = 0, vp_h = 0;
	il_output_logical_size(output, &vp_w, &vp_h);
	if (vp_w <= 0 || vp_h <= 0) {
		return false;
	}

	const struct il_canvas *c = &server->canvas;
	struct il_view *best_view = NULL;
	double best_score = 1e9;
	double best_cx = 0.0, best_cy = 0.0, best_zoom = 1.0;

	struct il_view *view;
	wl_list_for_each(view, &server->views, link) {
		double cx = 0.0, cy = 0.0, fit_zoom = 1.0;
		if (!compute_view_fit(view, vp_w, vp_h, &cx, &cy, &fit_zoom)) {
			continue;
		}
		double wx, wy, ww, wh;
		il_view_get_world_box(view, &wx, &wy, &ww, &wh);

		double zoom_ratio = c->zoom / fit_zoom;
		if (zoom_ratio < 0.72 || zoom_ratio > 1.22) {
			continue;
		}

		double dx_px = fabs(cx - c->cam_x) * c->zoom;
		double dy_px = fabs(cy - c->cam_y) * c->zoom;
		if (dx_px > (double)vp_w * 0.22 || dy_px > (double)vp_h * 0.22) {
			continue;
		}

		/* Ensure the window actually covers a substantial part of the viewport */
		double sx, sy;
		il_canvas_world_to_screen(c, vp_w, vp_h, wx, wy, &sx, &sy);
		double sw = ww * c->zoom;
		double sh = wh * c->zoom;
		double ix1 = fmax(0.0, sx);
		double iy1 = fmax(0.0, sy);
		double ix2 = fmin((double)vp_w, sx + sw);
		double iy2 = fmin((double)vp_h, sy + sh);
		if (ix2 <= ix1 || iy2 <= iy1) {
			continue;
		}
		double vis_cov_w = (ix2 - ix1) / (double)vp_w;
		double vis_cov_h = (iy2 - iy1) / (double)vp_h;
		if (fmax(vis_cov_w, vis_cov_h) < 0.68 || fmin(vis_cov_w, vis_cov_h) < 0.40) {
			continue;
		}

		/* Already snapped cleanly; focus it and preserve focus mode without redundant fly */
		if (dx_px < 1.5 && dy_px < 1.5 && fabs(c->zoom - fit_zoom) < 0.004) {
			il_view_focus(view);
			server->canvas.snap_focused = true;
			return true;
		}

		double score = (dx_px / (double)vp_w) + (dy_px / (double)vp_h) +
		               fabs(zoom_ratio - 1.0);
		if (score < best_score) {
			best_score = score;
			best_view = view;
			best_cx = cx;
			best_cy = cy;
			best_zoom = fit_zoom;
		}
	}

	if (!best_view) {
		return false;
	}

	il_view_focus(best_view);
	il_canvas_fly_to(&server->canvas, best_cx, best_cy, best_zoom);
	server->canvas.snap_focused = true;
	il_outputs_damage_all(server);
	return true;
}

enum il_chrome_hit il_view_chrome_hit_test(const struct il_view *view,
		double wx, double wy)
{
	if (!il_view_is_visible(view)) {
		return IL_CHROME_NONE;
	}
	double vx, vy, vw, vh;
	il_view_get_world_box(view, &vx, &vy, &vw, &vh);
	double zoom = view->server->canvas.zoom;
	bool unfocused = il_canvas_is_unfocused(&view->server->canvas);

	double tb_h = unfocused ? fmax(IL_VIEW_TITLEBAR_H, 28.0 / zoom) : IL_VIEW_TITLEBAR_H;
	double btn_w = unfocused ? fmax(IL_VIEW_BTN_W, 28.0 / zoom) : IL_VIEW_BTN_W;

	/* Always check titlebar close/maximize buttons before corner resize brackets
	 * so zoomed-out resize grips never block closing a window. */
	if (wx >= vx && wx <= vx + vw &&
	    wy >= vy - tb_h && wy <= vy) {
		if (wx >= vx + vw - btn_w) {
			return IL_CHROME_CLOSE;
		}
		if (vw >= btn_w * 2.5 &&
		    wx >= vx + vw - btn_w * 2.0) {
			return IL_CHROME_MAXIMIZE;
		}
	}

	if (unfocused) {
		/* Flush inside-corner resize brackets matching visual grips */
		double hsz = view->server->config.resize_handle_size;
		double max_cs_px = fmin(vw * zoom, vh * zoom) * 0.25;
		double cs_px = fmin(fmax(hsz, 16.0), fmax(12.0, max_cs_px));
		double cs = cs_px / zoom;
		double pad = 6.0 / zoom;
		double top_y = vy - tb_h;
		if (wx >= vx - pad && wx <= vx + cs &&
		    wy >= top_y - pad && wy <= top_y + cs) {
			return IL_CHROME_RESIZE_TL;
		}
		if (wx >= vx + vw - cs && wx <= vx + vw + pad &&
		    wy >= top_y - pad && wy <= top_y + cs) {
			return IL_CHROME_RESIZE_TR;
		}
		if (wx >= vx - pad && wx <= vx + cs &&
		    wy >= vy + vh - cs && wy <= vy + vh + pad) {
			return IL_CHROME_RESIZE_BL;
		}
		if (wx >= vx + vw - cs && wx <= vx + vw + pad &&
		    wy >= vy + vh - cs && wy <= vy + vh + pad) {
			return IL_CHROME_RESIZE_BR;
		}
	} else {
		/* Corner resize grip (bottom-right) */
		if (wx >= vx + vw - IL_VIEW_RESIZE_GRIP && wx <= vx + vw + 10.0 &&
		    wy >= vy + vh - IL_VIEW_RESIZE_GRIP && wy <= vy + vh + 10.0) {
			return IL_CHROME_RESIZE_BR;
		}
	}

	/* Remaining titlebar area drags the window */
	if (wx >= vx && wx <= vx + vw &&
	    wy >= vy - tb_h && wy <= vy) {
		return IL_CHROME_DRAG;
	}

	return IL_CHROME_NONE;
}

struct il_view *il_view_hit_test(struct il_server *server, double wx, double wy,
		enum il_chrome_hit *out_hit, struct wlr_surface **out_surface,
		double *sx, double *sy)
{
	bool unfocused = il_canvas_is_unfocused(&server->canvas);
	if (!unfocused) {
		struct wlr_surface *or_surf = NULL;
		double or_sx = 0.0, or_sy = 0.0;
		struct il_view *owner = il_xwayland_or_at(server, wx, wy, &or_surf, &or_sx, &or_sy);
		if (or_surf) {
			if (out_hit) *out_hit = IL_CHROME_SURFACE;
			if (out_surface) *out_surface = or_surf;
			if (sx) *sx = or_sx;
			if (sy) *sy = or_sy;
			return owner;
		}
	}

	struct il_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!il_view_is_visible(view)) {
			continue;
		}
		enum il_chrome_hit chrome = il_view_chrome_hit_test(view, wx, wy);
		if (chrome != IL_CHROME_NONE) {
			if (out_hit) *out_hit = chrome;
			if (out_surface) *out_surface = NULL;
			return view;
		}

		if (unfocused || !view->mapped) {
			double vx, vy, vw, vh;
			il_view_get_world_box(view, &vx, &vy, &vw, &vh);
			if (wx >= vx && wx <= vx + vw && wy >= vy && wy <= vy + vh) {
				if (out_hit) *out_hit = IL_CHROME_DRAG;
				if (out_surface) *out_surface = NULL;
				return view;
			}
		}

		double lx = wx - view->wx;
		double ly = wy - view->wy;
		double sub_x = 0.0, sub_y = 0.0;
		struct wlr_surface *found = NULL;
		if (view->type == IL_VIEW_XDG && view->xdg_toplevel) {
			found = wlr_xdg_surface_surface_at(
					view->xdg_toplevel->base, lx, ly, &sub_x, &sub_y);
		} else if (view->type == IL_VIEW_XWAYLAND && il_view_surface(view)) {
			found = wlr_surface_surface_at(il_view_surface(view), lx, ly, &sub_x, &sub_y);
		}
		if (found) {
			if (out_hit) *out_hit = IL_CHROME_SURFACE;
			if (out_surface) *out_surface = found;
			if (sx) *sx = sub_x;
			if (sy) *sy = sub_y;
			return view;
		}
	}
	if (out_hit) *out_hit = IL_CHROME_NONE;
	return NULL;
}

struct il_view *il_view_at(struct il_server *server, double wx, double wy,
		struct wlr_surface **out_surface, double *sx, double *sy)
{
	enum il_chrome_hit hit = IL_CHROME_NONE;
	struct il_view *v = il_view_hit_test(server, wx, wy, &hit, out_surface, sx, sy);
	return (hit == IL_CHROME_SURFACE) ? v : NULL;
}

static void place_new_view(struct il_view *view)
{
	struct il_server *server = view->server;
	double vw = (double)(view->width > 0 ? view->width : 640);
	double vh = (double)(view->height > 0 ? view->height : 480);
	int vgeo_x = 0, vgeo_y = 0;
	if (view->type == IL_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base) {
		struct wlr_box geo = view->xdg_toplevel->base->geometry;
		vgeo_x = geo.x;
		vgeo_y = geo.y;
		if (geo.width > 0) vw = (double)geo.width;
		if (geo.height > 0) vh = (double)geo.height;
	}

	int count = 0;
	if (il_view_parent(view) == NULL) {
		struct il_view *other;
		wl_list_for_each(other, &server->views, link) {
			if (other != view && il_view_is_visible(other)) {
				count++;
			}
		}
	}

	double offset = (double)(count % 6) * 36.0;
	view->wx = server->canvas.cam_x - vw * 0.5 - (double)vgeo_x + offset;
	view->wy = server->canvas.cam_y - vh * 0.5 - (double)vgeo_y + offset;
}

void il_view_place_initial(struct il_view *view)
{
	struct il_output *primary = il_output_primary(view->server);
	struct wlr_surface *surface = il_view_surface(view);
	bool preserve_size = (view->type == IL_VIEW_XWAYLAND && view->xwayland_surface &&
		(view->xwayland_surface->fullscreen || view->xwayland_surface->override_redirect));
	bool frame_fit = false;

	if (primary && surface) {
		wlr_surface_send_enter(surface, primary->wlr_output);
		wlr_fractional_scale_v1_notify_scale(surface, primary->wlr_output->scale);

		int vp_w, vp_h;
		il_output_logical_size(primary, &vp_w, &vp_h);
		int max_w = (vp_w > 120) ? (vp_w - 48) : vp_w;
		int max_h = (vp_h > 140) ? (vp_h - 96) : vp_h;
		if ((view->width > max_w || view->height > max_h) &&
		    view->width > 0 && view->height > 0) {
			if (preserve_size) {
				frame_fit = true;
			} else {
				double scale_fit = fmin((double)max_w / (double)view->width,
						(double)max_h / (double)view->height);
				int cw = (int)fmax(160.0, floor((double)view->width * scale_fit));
				int ch = (int)fmax(120.0, floor((double)view->height * scale_fit));
				il_view_set_size(view, cw, ch);
			}
		}
	}

	place_new_view(view);
	if (view->type == IL_VIEW_XWAYLAND) {
		il_xwayland_sync_geometry(view);
	}
	if (frame_fit) {
		il_view_focus_frame(view);
	} else {
		il_view_focus(view);
	}
}

void il_view_clear_focus_refs(struct il_view *view)
{
	struct il_server *server = view->server;
	il_overview_remove_view(server, view);
	if (server->input.grabbed_view == view) {
		server->input.cursor_mode = IL_CURSOR_PASSTHROUGH;
		server->input.grabbed_view = NULL;
	}
	if (server->input.touch_grabbed_view == view) {
		server->input.touch_grabbed_view = NULL;
		server->input.touch_mode = IL_TOUCH_IDLE;
	}
	if (server->input.stylus_grabbed_view == view) {
		server->input.stylus_grabbed_view = NULL;
	}
	if (server->seat->keyboard_state.focused_surface == il_view_surface(view)) {
		server->canvas.snap_focused = false;
		il_text_input_focus_surface(server, NULL);
	}
	il_persistence_mark_dirty(server);
	il_outputs_damage_all(server);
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

	il_view_place_initial(view);
}

static void on_xdg_toplevel_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, unmap);
	view->mapped = false;
	il_view_clear_focus_refs(view);
}

static void compute_initial_toplevel_size(const struct il_view *view,
		int *out_w, int *out_h)
{
	*out_w = 0;
	*out_h = 0;

	struct wlr_xdg_toplevel *tl = view->xdg_toplevel;
	const struct wlr_xdg_toplevel_state *cur = &tl->current;

	/* Respect apps that force fixed dimensions, tight limits, or transient dialogs. */
	bool fixed_w = (cur->min_width > 0 && cur->max_width > 0 && cur->min_width == cur->max_width);
	bool fixed_h = (cur->min_height > 0 && cur->max_height > 0 && cur->min_height == cur->max_height);
	if (fixed_w || fixed_h || tl->parent != NULL) {
		return;
	}
	if ((cur->max_width > 0 && cur->max_width < 200) ||
	    (cur->max_height > 0 && cur->max_height < 160)) {
		return;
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

	double aspect = (double)vp_w / (double)vp_h;
	int tw = (int)llround((double)vp_w * 0.82);
	int th = (int)llround((double)vp_h * 0.82);

	/* Keep exact screen aspect ratio within app min/max bounds; abort if forced incompatible. */
	if (cur->max_width > 0 && tw > cur->max_width) {
		tw = cur->max_width;
		th = (int)llround((double)tw / aspect);
	}
	if (cur->max_height > 0 && th > cur->max_height) {
		th = cur->max_height;
		tw = (int)llround((double)th * aspect);
	}
	if (cur->min_width > 0 && tw < cur->min_width) {
		tw = cur->min_width;
		th = (int)llround((double)tw / aspect);
	}
	if (cur->min_height > 0 && th < cur->min_height) {
		th = cur->min_height;
		tw = (int)llround((double)th * aspect);
	}

	bool invalid_min = (cur->min_width > 0 && tw < cur->min_width) ||
	                   (cur->min_height > 0 && th < cur->min_height);
	bool invalid_max = (cur->max_width > 0 && tw > cur->max_width) ||
	                   (cur->max_height > 0 && th > cur->max_height);
	if (invalid_min || invalid_max || tw < 160 || th < 120) {
		return;
	}

	*out_w = tw;
	*out_h = th;
}

void il_view_apply_resize_commit(struct il_view *view,
		int new_w, int new_h, int geo_x, int geo_y)
{
	view->width = new_w;
	view->height = new_h;

	if (view->pin_right) {
		view->wx = view->pinned_right_wx - (double)new_w - (double)geo_x;
	}
	if (view->pin_bottom) {
		view->wy = view->pinned_bottom_wy - (double)new_h - (double)geo_y;
	}

	if (view->mapped) {
		il_outputs_damage_all(view->server);
	}
}

static void on_xdg_toplevel_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, commit);
	struct wlr_xdg_surface *xdg_surface = view->xdg_toplevel->base;
	struct wlr_surface *surface = xdg_surface->surface;

	if (xdg_surface->initial_commit) {
		struct il_output *primary = il_output_primary(view->server);
		if (primary && primary->wlr_output) {
			wlr_surface_send_enter(surface, primary->wlr_output);
			wlr_fractional_scale_v1_notify_scale(surface, primary->wlr_output->scale);
		}
		int init_w = 0, init_h = 0;
		compute_initial_toplevel_size(view, &init_w, &init_h);
		wlr_xdg_toplevel_set_size(view->xdg_toplevel, init_w, init_h);
		if (view->decoration) {
			wlr_xdg_toplevel_decoration_v1_set_mode(view->decoration,
					WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
		}
		if (xdg_surface->client && xdg_surface->client->shell &&
		    xdg_surface->client->shell->version >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
			wlr_xdg_toplevel_set_wm_capabilities(view->xdg_toplevel,
					WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
					WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
		}
		if (view->server->config.tweak_force_fullscreen_state &&
		    view->xdg_toplevel->parent == NULL) {
			wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, true);
		}
		return;
	}

	struct wlr_box geo = xdg_surface->geometry;
	int new_w = geo.width > 0 ? geo.width : surface->current.width;
	int new_h = geo.height > 0 ? geo.height : surface->current.height;
	il_view_apply_resize_commit(view, new_w, new_h, geo.x, geo.y);
}

static void on_xdg_toplevel_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_view *view = wl_container_of(listener, view, destroy);
	il_view_clear_focus_refs(view);
	il_overview_remove_view(view->server, view);

	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->link);

	if (view->xdg_toplevel && view->xdg_toplevel->base) {
		view->xdg_toplevel->base->data = NULL;
	}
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
	input->resize_corner = IL_CHROME_NONE;
	input->grab_aspect = 0.0;
	view->pin_right = (event->edges & WLR_EDGE_LEFT) != 0;
	view->pin_bottom = (event->edges & WLR_EDGE_TOP) != 0;
	view->pinned_right_wx = view->wx + (double)view->width;
	view->pinned_bottom_wy = view->wy + (double)view->height;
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
	view->client_fullscreen = view->xdg_toplevel->requested.fullscreen;
	bool force_fs = view->server->config.tweak_force_fullscreen_state &&
	                view->xdg_toplevel->parent == NULL;
	wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel,
			view->client_fullscreen || force_fs);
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
	xdg_toplevel->base->data = view;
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
		struct wlr_xdg_surface *root = popup->xdg_popup->base;
		while (root && root->role == WLR_XDG_SURFACE_ROLE_POPUP && root->popup) {
			struct wlr_surface *p = root->popup->parent;
			root = p ? wlr_xdg_surface_try_from_wlr_surface(p) : NULL;
		}
		struct il_view *owner = (root && root->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL)
			? root->data
			: NULL;
		struct il_output *primary = il_output_primary(popup->server);
		if (owner && primary) {
			int vp_w = 0, vp_h = 0;
			il_output_logical_size(primary, &vp_w, &vp_h);
			double x0, y0, x1, y1;
			il_canvas_screen_to_world(&popup->server->canvas, vp_w, vp_h,
					0.0, 0.0, &x0, &y0);
			il_canvas_screen_to_world(&popup->server->canvas, vp_w, vp_h,
					(double)vp_w, (double)vp_h, &x1, &y1);
			struct wlr_box toplevel_box = {
				.x = (int)floor(x0 - owner->wx),
				.y = (int)floor(y0 - owner->wy),
				.width = (int)ceil(x1 - x0),
				.height = (int)ceil(y1 - y0),
			};
			wlr_xdg_popup_unconstrain_from_box(popup->xdg_popup, &toplevel_box);
		}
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

struct il_xdg_decoration {
	struct wlr_xdg_toplevel_decoration_v1 *wlr_decoration;
	struct wl_listener request_mode;
	struct wl_listener destroy;
};

static void on_xdg_decoration_request_mode(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xdg_decoration *dec = wl_container_of(listener, dec, request_mode);
	if (dec->wlr_decoration->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(dec->wlr_decoration,
				WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void on_xdg_decoration_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_xdg_decoration *dec = wl_container_of(listener, dec, destroy);
	if (dec->wlr_decoration->toplevel &&
	    dec->wlr_decoration->toplevel->base &&
	    dec->wlr_decoration->toplevel->base->data) {
		struct il_view *view = dec->wlr_decoration->toplevel->base->data;
		if (view->decoration == dec->wlr_decoration) {
			view->decoration = NULL;
		}
	}
	wl_list_remove(&dec->request_mode.link);
	wl_list_remove(&dec->destroy.link);
	free(dec);
}

static void on_new_xdg_toplevel_decoration(struct wl_listener *listener, void *data)
{
	(void)listener;
	struct wlr_xdg_toplevel_decoration_v1 *wlr_dec = data;
	struct il_xdg_decoration *dec = calloc(1, sizeof(*dec));
	if (!dec) {
		return;
	}
	dec->wlr_decoration = wlr_dec;

	if (wlr_dec->toplevel && wlr_dec->toplevel->base && wlr_dec->toplevel->base->data) {
		struct il_view *view = wlr_dec->toplevel->base->data;
		view->decoration = wlr_dec;
	}

	dec->request_mode.notify = on_xdg_decoration_request_mode;
	wl_signal_add(&wlr_dec->events.request_mode, &dec->request_mode);

	dec->destroy.notify = on_xdg_decoration_destroy;
	wl_signal_add(&wlr_dec->events.destroy, &dec->destroy);

	if (wlr_dec->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(wlr_dec,
				WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

void il_xdg_shell_init(struct il_server *server)
{
	server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 5);
	server->xdg_decoration_mgr = wlr_xdg_decoration_manager_v1_create(server->wl_display);

	server->new_xdg_toplevel.notify = on_new_xdg_toplevel;
	wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_xdg_toplevel);

	server->new_xdg_popup.notify = on_new_xdg_popup;
	wl_signal_add(&server->xdg_shell->events.new_popup, &server->new_xdg_popup);

	server->new_xdg_toplevel_decoration.notify = on_new_xdg_toplevel_decoration;
	wl_signal_add(&server->xdg_decoration_mgr->events.new_toplevel_decoration,
			&server->new_xdg_toplevel_decoration);
}
