#include "infiniland/overview.h"
#include "infiniland/canvas.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/view.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

struct ov_box {
	double cx, cy;
	double w, h;
};

void il_overview_init(struct il_overview *ov)
{
	memset(ov, 0, sizeof(*ov));
	ov->hovered_idx = -1;
}

static void compute_layout(struct il_server *server, int vp_w, int vp_h)
{
	struct il_overview *ov = &server->overview;
	const struct il_canvas *c = &server->canvas;

	struct ov_box work[IL_OVERVIEW_MAX_ITEMS];
	size_t n = 0;

	struct il_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (!il_view_is_visible(v) || n >= IL_OVERVIEW_MAX_ITEMS) {
			continue;
		}
		double wx, wy, ww, wh;
		il_view_get_world_box(v, &wx, &wy, &ww, &wh);
		if (ww < 40.0) ww = 40.0;
		if (wh < 40.0) wh = 40.0;

		double sx, sy;
		il_canvas_world_to_screen(c, vp_w, vp_h, wx, wy, &sx, &sy);
		ov->items[n] = (struct il_overview_item){
			.view = v,
			.src_x = sx,
			.src_y = sy,
			.src_w = ww * c->zoom,
			.src_h = wh * c->zoom,
		};
		work[n] = (struct ov_box){
			.cx = wx + ww * 0.5,
			.cy = wy + wh * 0.5,
			.w = ww,
			.h = wh,
		};
		n++;
	}
	ov->count = n;
	if (n == 0) {
		return;
	}

	/* Compute centroid and average window dimension for gentle relative compaction. */
	double gcx = 0.0, gcy = 0.0, avg_dim = 0.0;
	for (size_t i = 0; i < n; i++) {
		gcx += work[i].cx;
		gcy += work[i].cy;
		avg_dim += fmax(work[i].w, work[i].h);
	}
	gcx /= (double)n;
	gcy /= (double)n;
	avg_dim /= (double)n;

	if (n > 1) {
		/* Sublinear radial compression collapses huge empty canvas gaps while preserving compass order. */
		for (size_t i = 0; i < n; i++) {
			double dx = work[i].cx - gcx;
			double dy = work[i].cy - gcy;
			double dist = hypot(dx, dy);
			if (dist > avg_dim * 0.5) {
				double norm = dist / avg_dim;
				double new_dist = pow(norm, 0.62) * avg_dim;
				double s = new_dist / dist;
				work[i].cx = gcx + dx * s;
				work[i].cy = gcy + dy * s;
			}
		}

		/* Pull closer & resolve overlaps iteratively so cards sit snugly with clean margins. */
		const double pad = 48.0;
		for (int iter = 0; iter < 56; iter++) {
			bool any_overlap = false;
			for (size_t i = 0; i < n; i++) {
				for (size_t j = i + 1; j < n; j++) {
					double req_x = (work[i].w + work[j].w) * 0.5 + pad;
					double req_y = (work[i].h + work[j].h) * 0.5 + pad + 26.0;
					double dx = work[j].cx - work[i].cx;
					double dy = work[j].cy - work[i].cy;
					if (fabs(dx) < req_x && fabs(dy) < req_y) {
						any_overlap = true;
						double pen_x = req_x - fabs(dx);
						double pen_y = req_y - fabs(dy);
						if (pen_x < pen_y) {
							double sgn = (dx >= 0.0) ? 1.0 : -1.0;
							if (fabs(dx) < 1.0) sgn = (i < j) ? 1.0 : -1.0;
							work[i].cx -= sgn * pen_x * 0.52;
							work[j].cx += sgn * pen_x * 0.52;
						} else {
							double sgn = (dy >= 0.0) ? 1.0 : -1.0;
							if (fabs(dy) < 1.0) sgn = (i < j) ? 1.0 : -1.0;
							work[i].cy -= sgn * pen_y * 0.52;
							work[j].cy += sgn * pen_y * 0.52;
						}
					}
				}
			}
			if (!any_overlap && iter > 6) {
				break;
			}
		}
	}

	double min_x = 1e18, min_y = 1e18, max_x = -1e18, max_y = -1e18;
	for (size_t i = 0; i < n; i++) {
		double l = work[i].cx - work[i].w * 0.5;
		double r = work[i].cx + work[i].w * 0.5;
		double t = work[i].cy - work[i].h * 0.5 - 32.0;
		double b = work[i].cy + work[i].h * 0.5;
		if (l < min_x) min_x = l;
		if (r > max_x) max_x = r;
		if (t < min_y) min_y = t;
		if (b > max_y) max_y = b;
	}

	double bw = fmax(max_x - min_x, 1.0);
	double bh = fmax(max_y - min_y, 1.0);
	double avail_w = fmax((double)vp_w - 110.0, 120.0);
	double avail_h = fmax((double)vp_h - 150.0, 120.0);
	double fit_z = fmin(avail_w / bw, avail_h / bh);
	if (fit_z > 0.85) fit_z = 0.85;
	if (fit_z < 0.08) fit_z = 0.08;

	double b_cx = (min_x + max_x) * 0.5;
	double b_cy = (min_y + max_y) * 0.5;
	double screen_cx = (double)vp_w * 0.5;
	double screen_cy = (double)vp_h * 0.5 + 18.0;

	for (size_t i = 0; i < n; i++) {
		double dw = work[i].w * fit_z;
		double dh = work[i].h * fit_z;
		double dcx = screen_cx + (work[i].cx - b_cx) * fit_z;
		double dcy = screen_cy + (work[i].cy - b_cy) * fit_z;
		ov->items[i].dst_x = dcx - dw * 0.5;
		ov->items[i].dst_y = dcy - dh * 0.5;
		ov->items[i].dst_w = dw;
		ov->items[i].dst_h = dh;
	}
}

void il_overview_open(struct il_server *server)
{
	struct il_overview *ov = &server->overview;
	int vp_w = 1280, vp_h = 800;
	struct il_output *primary = il_output_primary(server);
	if (primary) {
		il_output_logical_size(primary, &vp_w, &vp_h);
	}

	if (!ov->active) {
		ov->saved_cam_x = server->canvas.cam_x;
		ov->saved_cam_y = server->canvas.cam_y;
		ov->saved_zoom = server->canvas.zoom;
		ov->saved_snap_focused = server->canvas.snap_focused;
	}
	il_canvas_stop_motion(&server->canvas);
	compute_layout(server, vp_w, vp_h);
	if (ov->count == 0) {
		/* Nothing open — gently unfocus canvas instead. */
		server->canvas.snap_focused = false;
		il_canvas_fly_to(&server->canvas,
				server->canvas.cam_x, server->canvas.cam_y, 0.48);
		il_outputs_damage_all(server);
		return;
	}
	ov->active = true;
	ov->anim_t = 0.0;
	ov->hovered_idx = -1;
	il_outputs_damage_all(server);
}

void il_overview_close_restore(struct il_server *server)
{
	struct il_overview *ov = &server->overview;
	if (!ov->active) {
		return;
	}
	ov->active = false;
	ov->count = 0;
	ov->hovered_idx = -1;
	server->canvas.cam_x = ov->saved_cam_x;
	server->canvas.cam_y = ov->saved_cam_y;
	server->canvas.zoom = ov->saved_zoom;
	server->canvas.snap_focused = ov->saved_snap_focused;
	il_outputs_damage_all(server);
}

void il_overview_focus_view(struct il_server *server, struct il_view *view)
{
	struct il_overview *ov = &server->overview;
	ov->active = false;
	ov->count = 0;
	ov->hovered_idx = -1;
	if (view) {
		il_view_focus_frame(view);
	}
	il_outputs_damage_all(server);
}

void il_overview_remove_view(struct il_server *server, struct il_view *view)
{
	struct il_overview *ov = &server->overview;
	if (!ov->active) {
		return;
	}
	int vp_w = 1280, vp_h = 800;
	struct il_output *primary = il_output_primary(server);
	if (primary) {
		il_output_logical_size(primary, &vp_w, &vp_h);
	}
	bool had = false;
	for (size_t i = 0; i < ov->count; i++) {
		if (ov->items[i].view == view) {
			had = true;
			break;
		}
	}
	if (had) {
		compute_layout(server, vp_w, vp_h);
		if (ov->count == 0) {
			il_overview_close_restore(server);
		}
	}
}

bool il_overview_tick(struct il_server *server, double dt)
{
	struct il_overview *ov = &server->overview;
	if (!ov->active || ov->anim_t >= 0.999) {
		return false;
	}
	ov->anim_t += (1.0 - ov->anim_t) * (1.0 - exp(-14.0 * dt));
	if (ov->anim_t > 0.995) {
		ov->anim_t = 1.0;
	}
	return true;
}

static void item_rect(const struct il_overview_item *it, double t,
		double *x, double *y, double *w, double *h)
{
	*x = it->src_x + (it->dst_x - it->src_x) * t;
	*y = it->src_y + (it->dst_y - it->src_y) * t;
	*w = it->src_w + (it->dst_w - it->src_w) * t;
	*h = it->src_h + (it->dst_h - it->src_h) * t;
}

bool il_overview_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	(void)vp_w;
	(void)vp_h;
	struct il_overview *ov = &server->overview;
	if (!ov->active) {
		return false;
	}

	for (size_t i = 0; i < ov->count; i++) {
		struct il_overview_item *it = &ov->items[i];
		if (!it->view || !il_view_is_visible(it->view)) {
			continue;
		}
		double x, y, w, h;
		item_rect(it, ov->anim_t, &x, &y, &w, &h);
		double tb_h = 26.0;
		if (sx >= x && sx <= x + w && sy >= y - tb_h && sy <= y + h) {
			/* Top-right close badge */
			if (sy <= y && sx >= x + w - 28.0) {
				il_view_send_close(it->view);
				il_overview_remove_view(server, it->view);
				il_outputs_damage_all(server);
				return true;
			}
			il_overview_focus_view(server, it->view);
			return true;
		}
	}

	/* Tap on empty space returns right where the user came from. */
	il_overview_close_restore(server);
	return true;
}

void il_overview_handle_motion(struct il_server *server, double sx, double sy)
{
	struct il_overview *ov = &server->overview;
	if (!ov->active) {
		return;
	}
	int hit = -1;
	for (size_t i = 0; i < ov->count; i++) {
		double x, y, w, h;
		item_rect(&ov->items[i], ov->anim_t, &x, &y, &w, &h);
		if (sx >= x && sx <= x + w && sy >= y - 26.0 && sy <= y + h) {
			hit = (int)i;
			break;
		}
	}
	if (hit != ov->hovered_idx) {
		ov->hovered_idx = hit;
		il_outputs_damage_all(server);
	}
}

struct ov_surf_ctx {
	struct wlr_render_pass *pass;
	struct wlr_output *output;
	double x, y;
	double scale_x, scale_y;
	const pixman_region32_t *clip;
	const struct timespec *now;
};

static void render_ov_surface_cb(struct wlr_surface *surface, int sx, int sy, void *data)
{
	struct ov_surf_ctx *ctx = data;
	struct wlr_texture *tex = wlr_surface_get_texture(surface);
	if (!tex) {
		return;
	}
	double lx = ctx->x + (double)sx * ctx->scale_x;
	double ly = ctx->y + (double)sy * ctx->scale_y;
	double lw = (double)surface->current.width * ctx->scale_x;
	double lh = (double)surface->current.height * ctx->scale_y;
	if (lw <= 0.5 || lh <= 0.5) {
		return;
	}
	struct wlr_fbox src_box = {0};
	wlr_surface_get_buffer_source_box(surface, &src_box);
	enum wl_output_transform transform = wlr_output_transform_compose(
			wlr_output_transform_invert(surface->current.transform),
			ctx->output->transform);
	wlr_render_pass_add_texture(ctx->pass, &(struct wlr_render_texture_options){
		.texture = tex,
		.src_box = src_box,
		.dst_box = il_render_to_buffer_box(ctx->output, lx, ly, lw, lh),
		.clip = ctx->clip,
		.transform = transform,
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
	});
	wlr_surface_send_frame_done(surface, ctx->now);
}

void il_overview_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h, const struct timespec *now)
{
	struct il_server *server = output->server;
	struct il_overview *ov = &server->overview;
	if (!ov->active) {
		return;
	}

	const struct il_theme *th = &server->config.theme;
	double t = ov->anim_t;
	float dim = (float)(0.82 * t);
	il_render_add_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			(struct wlr_render_color){th->bg.r, th->bg.g, th->bg.b, dim});

	char hdr[64];
	snprintf(hdr, sizeof(hdr), "ALL WINDOWS (%zu)", ov->count);
	double hw = il_font_measure_width(hdr, 2.0);
	il_font_draw_bold(pass, output->wlr_output, hdr,
			((double)vp_w - hw) * 0.5, 22.0, 2.0, (double)vp_w - 40.0,
			il_wlr_col_a(th->fg, (float)t));

	const char *hint = "Tap window to focus  ·  Tap empty space to return";
	double htw = il_font_measure_width(hint, 1.35);
	il_font_draw(pass, output->wlr_output, hint,
			((double)vp_w - htw) * 0.5, (double)vp_h - 30.0, 1.35, (double)vp_w - 40.0,
			il_wlr_col_a(th->fg_muted, (float)(0.95 * t)));

	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;

	for (size_t i = ov->count; i-- > 0;) {
		const struct il_overview_item *it = &ov->items[i];
		struct il_view *v = it->view;
		if (!v || !il_view_is_visible(v)) {
			continue;
		}
		double x, y, w, h;
		item_rect(it, t, &x, &y, &w, &h);
		double tb_h = 26.0;

		bool is_focus = (focused && focused == il_view_surface(v));
		bool is_hov = ((int)i == ov->hovered_idx);
		struct wlr_render_color bcol = (is_hov || is_focus)
			? il_wlr_col(th->accent_border)
			: il_wlr_col(th->border_strong);
		double bw = (is_hov || is_focus) ? 2.5 : 1.5;

		double ov_r = server->config.polish_rounded_corners
			? fmin(server->config.corner_radius, fmin(w, h + tb_h) * 0.25)
			: 0.0;
		il_render_add_shadow(pass, output->wlr_output, x - bw, y - tb_h - bw,
				w + bw * 2.0, h + tb_h + bw * 2.0, ov_r,
				(is_hov || is_focus) ? 1.15f : 0.72f);
		struct wlr_render_color tb_bg = (is_hov || is_focus)
			? il_wlr_col(th->surface_active)
			: il_wlr_col(th->surface);
		if (ov_r >= 2.0) {
			pixman_region32_t tb_clip;
			const pixman_region32_t *prev_clip = il_render_push_clip(
					output->wlr_output, &tb_clip, x, y - tb_h, w, tb_h);
			il_render_add_rounded_rect(pass, output->wlr_output,
					x, y - tb_h, w, tb_h + ov_r, ov_r, tb_bg);
			il_render_pop_clip(&tb_clip, prev_clip);
		} else {
			il_render_add_rect(pass, output->wlr_output, x, y - tb_h, w, tb_h, tb_bg);
		}

		struct wlr_texture *ic = NULL;
		double isz = 16.0, icon_gap = 0.0;
		if (server->config.polish_titlebar_icons) {
			ic = il_launcher_find_icon(server, il_view_app_id(v));
			if (ic) {
				icon_gap = 6.0;
			}
		}
		const char *title = il_view_title(v);
		if (!title || !title[0]) title = il_view_app_id(v);
		if (!title || !title[0]) title = "Window";
		double max_tw = fmax(16.0, w - 38.0 - (ic ? (isz + icon_gap) : 0.0));
		double tw = fmin(il_font_measure_width(title, 1.45), max_tw);
		double group_w = (ic ? (isz + icon_gap) : 0.0) + tw;
		double group_x = x + (w - group_w) * 0.5;
		double max_gx = x + w - 28.0 - group_w;
		if (group_x > max_gx) group_x = max_gx;
		if (group_x < x + 7.0) group_x = x + 7.0;
		if (ic) {
			wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
				.texture = ic,
				.src_box = { 0, 0, ic->width, ic->height },
				.dst_box = il_render_to_buffer_box(output->wlr_output,
						group_x, y - (tb_h + isz) * 0.5, isz, isz),
				.clip = il_render_current_clip(),
				.transform = output->wlr_output->transform,
				.filter_mode = WLR_SCALE_FILTER_BILINEAR,
			});
		}
		il_font_draw(pass, output->wlr_output, title,
				group_x + (ic ? (isz + icon_gap) : 0.0), y - tb_h + 7.0, 1.45, max_tw,
				il_wlr_col(th->fg));
		il_font_draw(pass, output->wlr_output, "×",
				x + w - 20.0, y - tb_h + 6.0, 1.6, 18.0,
				il_wlr_col(th->danger));

		double ww, wh, wx, wy;
		il_view_get_world_box(v, &wx, &wy, &ww, &wh);
		double sx_scale = (ww > 1.0) ? (w / ww) : 1.0;
		double sy_scale = (wh > 1.0) ? (h / wh) : 1.0;

		struct wlr_box clip_buf = il_render_to_buffer_box(output->wlr_output, x, y, w, h);
		pixman_region32_t clip_reg;
		pixman_region32_init_rect(&clip_reg, clip_buf.x, clip_buf.y, clip_buf.width, clip_buf.height);

		struct wlr_surface *root = v->mapped ? il_view_surface(v) : NULL;
		if (root) {
			struct ov_surf_ctx ctx = {
				.pass = pass,
				.output = output->wlr_output,
				.x = x, .y = y,
				.scale_x = sx_scale, .scale_y = sy_scale,
				.clip = &clip_reg,
				.now = now,
			};
			wlr_surface_for_each_surface(root, render_ov_surface_cb, &ctx);
		} else {
			il_render_add_rect(pass, output->wlr_output, x, y, w, h,
					il_wlr_col(th->surface_alt));
			const char *mtxt = "Minimized";
			double mw = il_font_measure_width(mtxt, 1.5);
			il_font_draw(pass, output->wlr_output, mtxt,
					x + (w - mw) * 0.5, y + h * 0.5 - 8.0, 1.5, w - 12.0,
					il_wlr_col(th->fg_muted));
		}
		pixman_region32_fini(&clip_reg);

		il_render_add_rounded_outline(pass, output->wlr_output,
				x - bw, y - tb_h - bw, w + bw * 2.0, h + tb_h + bw * 2.0, ov_r, bw, bcol);
	}
}
