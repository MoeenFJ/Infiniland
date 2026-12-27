#include "infiniland/render.h"
#include "infiniland/background.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/canvas.h"
#include "infiniland/font.h"
#include "infiniland/input.h"
#include "infiniland/launcher.h"
#include "infiniland/layer.h"
#include "infiniland/network_panel.h"
#include "infiniland/notes.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/overview.h"
#include "infiniland/persistence.h"
#include "infiniland/power_panel.h"
#include "infiniland/sensors.h"
#include "infiniland/screencast.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/text_input.h"
#include "infiniland/view.h"

#include <cairo/cairo.h>
#include <libdrm/drm_fourcc.h>
#include <math.h>
#include <pixman.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

#define MINIMAP_W 168
#define MINIMAP_H 112
#define MINIMAP_MARGIN 16

#define HUD_BTN_SIZE 42
#define HUD_BTN_GAP 6
#define HUD_MARGIN 12

static const pixman_region32_t *g_render_clip = NULL;

const pixman_region32_t *il_render_current_clip(void)
{
	return g_render_clip;
}

const pixman_region32_t *il_render_push_clip(struct wlr_output *output,
		pixman_region32_t *storage, double lx, double ly, double lw, double lh)
{
	const pixman_region32_t *prev = g_render_clip;
	struct wlr_box b = il_render_to_buffer_box(output, lx, ly, lw, lh);
	pixman_region32_init_rect(storage, b.x, b.y, b.width, b.height);
	if (prev) {
		pixman_region32_intersect(storage, storage, prev);
	}
	g_render_clip = storage;
	return prev;
}

void il_render_pop_clip(pixman_region32_t *storage, const pixman_region32_t *prev)
{
	g_render_clip = prev;
	pixman_region32_fini(storage);
}

struct wlr_box il_render_to_buffer_box(struct wlr_output *output,
		double lx, double ly, double lw, double lh)
{
	float scale = output->scale;
	int x1 = (int)floor(lx * scale);
	int y1 = (int)floor(ly * scale);
	int x2 = (int)ceil((lx + lw) * scale);
	int y2 = (int)ceil((ly + lh) * scale);

	struct wlr_box box = {
		.x = x1,
		.y = y1,
		.width = (x2 > x1) ? (x2 - x1) : 1,
		.height = (y2 > y1) ? (y2 - y1) : 1,
	};

	int trans_w, trans_h;
	wlr_output_transformed_resolution(output, &trans_w, &trans_h);
	enum wl_output_transform inv = wlr_output_transform_invert(output->transform);

	struct wlr_box out_box;
	wlr_box_transform(&out_box, &box, inv, trans_w, trans_h);
	return out_box;
}

static struct wlr_box buf_box_from_edges(struct wlr_output *output,
		int x1, int y1, int x2, int y2)
{
	struct wlr_box box = {
		.x = x1,
		.y = y1,
		.width = (x2 > x1) ? (x2 - x1) : 1,
		.height = (y2 > y1) ? (y2 - y1) : 1,
	};
	int trans_w, trans_h;
	wlr_output_transformed_resolution(output, &trans_w, &trans_h);
	enum wl_output_transform inv = wlr_output_transform_invert(output->transform);
	struct wlr_box out_box;
	wlr_box_transform(&out_box, &box, inv, trans_w, trans_h);
	return out_box;
}

static inline struct wlr_render_color premul_color(struct wlr_render_color c)
{
	float a = c.a;
	if (a < 0.0f) a = 0.0f;
	if (a > 1.0f) a = 1.0f;
	return (struct wlr_render_color){c.r * a, c.g * a, c.b * a, a};
}

static void add_buf_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		int x1, int y1, int x2, int y2, struct wlr_render_color color)
{
	if (x2 <= x1 || y2 <= y1) {
		return;
	}
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = buf_box_from_edges(output, x1, y1, x2, y2),
		.clip = g_render_clip,
		.color = premul_color(color),
	});
}

void il_render_add_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh,
		struct wlr_render_color color)
{
	if (lw <= 0.0 || lh <= 0.0) {
		return;
	}
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = il_render_to_buffer_box(output, lx, ly, lw, lh),
		.clip = g_render_clip,
		.color = premul_color(color),
	});
}

void il_render_add_outline(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double t,
		struct wlr_render_color color)
{
	if (lw <= 0.0 || lh <= 0.0 || t <= 0.0) {
		return;
	}
	il_render_add_rect(pass, output, lx, ly, lw, t, color);
	il_render_add_rect(pass, output, lx, ly + lh - t, lw, t, color);
	il_render_add_rect(pass, output, lx, ly, t, lh, color);
	il_render_add_rect(pass, output, lx + lw - t, ly, t, lh, color);
}

#define RRECT_CACHE_CAP 48

struct rrect_cache_entry {
	bool used;
	bool hollow;
	int r_px;
	int t_px;
	uint8_t r, g, b, a;
	uint64_t last_use;
	struct wlr_texture *tex;
};

#define SHADOW_CACHE_CAP 6

struct shadow_cache_entry {
	bool used;
	int r_bucket;
	struct wlr_texture *tex;
};

static struct rrect_cache_entry g_rrect_cache[RRECT_CACHE_CAP];
static struct shadow_cache_entry g_shadow_cache[SHADOW_CACHE_CAP];
static uint64_t g_rrect_seq = 0;

void il_render_clear_fx_cache(void)
{
	for (size_t i = 0; i < RRECT_CACHE_CAP; i++) {
		if (g_rrect_cache[i].tex) {
			wlr_texture_destroy(g_rrect_cache[i].tex);
			g_rrect_cache[i].tex = NULL;
		}
		g_rrect_cache[i].used = false;
	}
	for (size_t i = 0; i < SHADOW_CACHE_CAP; i++) {
		if (g_shadow_cache[i].tex) {
			wlr_texture_destroy(g_shadow_cache[i].tex);
			g_shadow_cache[i].tex = NULL;
		}
		g_shadow_cache[i].used = false;
	}
}

static uint8_t col_u8(float v)
{
	if (v < 0.0f) v = 0.0f;
	if (v > 1.0f) v = 1.0f;
	return (uint8_t)lroundf(v * 255.0f);
}

static struct wlr_texture *get_rrect_disc(struct wlr_renderer *renderer,
		int r_px, int t_px, bool hollow, struct wlr_render_color color)
{
	uint8_t r8 = col_u8(color.r);
	uint8_t g8 = col_u8(color.g);
	uint8_t b8 = col_u8(color.b);
	uint8_t a8 = col_u8(color.a);

	size_t free_idx = RRECT_CACHE_CAP;
	size_t lru_idx = 0;
	uint64_t lru_seq = UINT64_MAX;
	for (size_t i = 0; i < RRECT_CACHE_CAP; i++) {
		struct rrect_cache_entry *e = &g_rrect_cache[i];
		if (!e->used) {
			if (free_idx == RRECT_CACHE_CAP) free_idx = i;
			continue;
		}
		if (e->hollow == hollow && e->r_px == r_px && e->t_px == t_px &&
		    e->r == r8 && e->g == g8 && e->b == b8 && e->a == a8) {
			e->last_use = ++g_rrect_seq;
			return e->tex;
		}
		if (e->last_use < lru_seq) {
			lru_seq = e->last_use;
			lru_idx = i;
		}
	}

	int sz = r_px * 2;
	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
	cairo_t *cr = cairo_create(surf);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_source_rgba(cr,
			(double)r8 / 255.0, (double)g8 / 255.0,
			(double)b8 / 255.0, (double)a8 / 255.0);
	if (hollow) {
		double lw = fmax(1.0, (double)t_px);
		double rr = fmax(0.5, (double)r_px - lw * 0.5);
		cairo_set_line_width(cr, lw);
		cairo_arc(cr, (double)r_px, (double)r_px, rr, 0.0, 6.283185307179586);
		cairo_stroke(cr);
	} else {
		cairo_arc(cr, (double)r_px, (double)r_px, (double)r_px, 0.0, 6.283185307179586);
		cairo_fill(cr);
	}
	cairo_surface_flush(surf);

	struct wlr_texture *tex = wlr_texture_from_pixels(
			renderer, DRM_FORMAT_ARGB8888,
			(uint32_t)cairo_image_surface_get_stride(surf),
			(uint32_t)sz, (uint32_t)sz,
			cairo_image_surface_get_data(surf));
	cairo_destroy(cr);
	cairo_surface_destroy(surf);
	if (!tex) {
		return NULL;
	}

	size_t idx = (free_idx < RRECT_CACHE_CAP) ? free_idx : lru_idx;
	struct rrect_cache_entry *slot = &g_rrect_cache[idx];
	if (slot->tex) {
		wlr_texture_destroy(slot->tex);
	}
	slot->used = true;
	slot->hollow = hollow;
	slot->r_px = r_px;
	slot->t_px = t_px;
	slot->r = r8; slot->g = g8; slot->b = b8; slot->a = a8;
	slot->last_use = ++g_rrect_seq;
	slot->tex = tex;
	return tex;
}

/*
 * Pre-bake a rounded-box SDF shadow texture matching a specific corner radius bucket.
 * Texture layout: pad = 16 px soft blur skirt around a (2 * (r + 1)) px rounded core.
 */
static struct wlr_texture *get_shadow_tex(struct wlr_renderer *renderer, int r_bucket,
		int *out_pad, int *out_core)
{
	const int pad = 16;
	int r = r_bucket;
	if (r < 0) r = 0;
	if (r > 20) r = 20;
	int corner = pad + r;
	int sz = corner * 2 + 4;
	*out_pad = pad;
	*out_core = corner;

	for (size_t i = 0; i < SHADOW_CACHE_CAP; i++) {
		if (g_shadow_cache[i].used && g_shadow_cache[i].r_bucket == r) {
			return g_shadow_cache[i].tex;
		}
	}

	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
	unsigned char *px = cairo_image_surface_get_data(surf);
	int stride = cairo_image_surface_get_stride(surf);
	double half_w = (double)sz * 0.5 - (double)pad;
	double half_h = half_w;
	double inner_x = fmax(0.0, half_w - (double)r);
	double inner_y = fmax(0.0, half_h - (double)r);

	for (int y = 0; y < sz; y++) {
		uint32_t *row = (uint32_t *)(px + y * stride);
		double dy = fabs(((double)y + 0.5) - (double)sz * 0.5);
		for (int x = 0; x < sz; x++) {
			double dx = fabs(((double)x + 0.5) - (double)sz * 0.5);
			double qx = fmax(0.0, dx - inner_x);
			double qy = fmax(0.0, dy - inner_y);
			double sdf = hypot(qx, qy) - (double)r;
			double a = 0.0;
			if (sdf <= 0.0) {
				a = 0.44;
			} else if (sdf < (double)pad) {
				double t = 1.0 - sdf / (double)pad;
				a = t * t * t * 0.44;
			}
			unsigned int a8 = (unsigned int)(a * 255.0 + 0.5);
			if (a8 > 255) a8 = 255;
			row[x] = (a8 << 24);
		}
	}
	cairo_surface_mark_dirty(surf);
	cairo_surface_flush(surf);
	struct wlr_texture *tex = wlr_texture_from_pixels(renderer, DRM_FORMAT_ARGB8888,
			(uint32_t)stride, (uint32_t)sz, (uint32_t)sz, px);
	cairo_surface_destroy(surf);
	if (!tex) {
		return NULL;
	}

	for (size_t i = 0; i < SHADOW_CACHE_CAP; i++) {
		if (!g_shadow_cache[i].used) {
			g_shadow_cache[i].used = true;
			g_shadow_cache[i].r_bucket = r;
			g_shadow_cache[i].tex = tex;
			return tex;
		}
	}
	/* Fallback: replace slot 0 */
	if (g_shadow_cache[0].tex) wlr_texture_destroy(g_shadow_cache[0].tex);
	g_shadow_cache[0].r_bucket = r;
	g_shadow_cache[0].tex = tex;
	return tex;
}

void il_render_add_rounded_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double radius,
		struct wlr_render_color color)
{
	if (lw <= 0.0 || lh <= 0.0 || color.a <= 0.002f) {
		return;
	}
	struct il_output *il_out = output->data;
	bool enabled = (il_out && il_out->server)
		? il_out->server->config.polish_rounded_corners
		: true;
	double r = fmin(radius, fmin(lw, lh) * 0.5);
	if (!enabled || r < 2.0 || !il_out || !il_out->server || !il_out->server->renderer) {
		il_render_add_rect(pass, output, lx, ly, lw, lh, color);
		return;
	}

	double scale = fmax(1.0, (double)output->scale);
	int x1 = (int)llround(lx * scale);
	int y1 = (int)llround(ly * scale);
	int x2 = (int)llround((lx + lw) * scale);
	int y2 = (int)llround((ly + lh) * scale);
	int w_px = x2 - x1;
	int h_px = y2 - y1;
	if (w_px <= 0 || h_px <= 0) {
		return;
	}
	int r_px = (int)llround(r * scale);
	int max_r = (w_px < h_px ? w_px : h_px) / 2;
	if (r_px > max_r) r_px = max_r;
	if (r_px > 32) r_px = 32;
	if (r_px < 2) {
		add_buf_rect(pass, output, x1, y1, x2, y2, color);
		return;
	}
	struct wlr_texture *disc = get_rrect_disc(il_out->server->renderer, r_px, 0, false, color);
	if (!disc) {
		add_buf_rect(pass, output, x1, y1, x2, y2, color);
		return;
	}

	/* 3 exact buffer-pixel interior strips (zero seam overlap or gap) */
	add_buf_rect(pass, output, x1 + r_px, y1, x2 - r_px, y2, color);
	add_buf_rect(pass, output, x1, y1 + r_px, x1 + r_px, y2 - r_px, color);
	add_buf_rect(pass, output, x2 - r_px, y1 + r_px, x2, y2 - r_px, color);

	/* 4 anti-aliased quarter-circle corners sampled 1:1 from the cached disc */
	double fr = (double)r_px;
	struct { int dx1, dy1, dx2, dy2; double sx, sy; } q[4] = {
		{ x1,        y1,        x1 + r_px, y1 + r_px, 0.0, 0.0 },
		{ x2 - r_px, y1,        x2,        y1 + r_px, fr,  0.0 },
		{ x1,        y2 - r_px, x1 + r_px, y2,        0.0, fr  },
		{ x2 - r_px, y2 - r_px, x2,        y2,        fr,  fr  },
	};
	for (int i = 0; i < 4; i++) {
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = disc,
			.src_box = { q[i].sx, q[i].sy, fr, fr },
			.dst_box = buf_box_from_edges(output, q[i].dx1, q[i].dy1, q[i].dx2, q[i].dy2),
			.clip = g_render_clip,
			.transform = output->transform,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		});
	}
}

void il_render_add_rounded_outline(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double radius,
		double thickness, struct wlr_render_color color)
{
	if (lw <= 0.0 || lh <= 0.0 || thickness <= 0.0 || color.a <= 0.002f) {
		return;
	}
	struct il_output *il_out = output->data;
	bool enabled = (il_out && il_out->server)
		? il_out->server->config.polish_rounded_corners
		: true;
	double r = fmin(radius, fmin(lw, lh) * 0.5);
	if (!enabled || r < 2.0 || !il_out || !il_out->server || !il_out->server->renderer) {
		il_render_add_outline(pass, output, lx, ly, lw, lh, thickness, color);
		return;
	}

	double scale = fmax(1.0, (double)output->scale);
	int x1 = (int)llround(lx * scale);
	int y1 = (int)llround(ly * scale);
	int x2 = (int)llround((lx + lw) * scale);
	int y2 = (int)llround((ly + lh) * scale);
	int w_px = x2 - x1;
	int h_px = y2 - y1;
	if (w_px <= 0 || h_px <= 0) {
		return;
	}
	int r_px = (int)llround(r * scale);
	int max_r = (w_px < h_px ? w_px : h_px) / 2;
	if (r_px > max_r) r_px = max_r;
	if (r_px > 32) r_px = 32;
	int t_px = (int)llround(thickness * scale);
	if (t_px < 1) t_px = 1;
	if (r_px < 2) {
		add_buf_rect(pass, output, x1, y1, x2, y1 + t_px, color);
		add_buf_rect(pass, output, x1, y2 - t_px, x2, y2, color);
		add_buf_rect(pass, output, x1, y1 + t_px, x1 + t_px, y2 - t_px, color);
		add_buf_rect(pass, output, x2 - t_px, y1 + t_px, x2, y2 - t_px, color);
		return;
	}
	struct wlr_texture *ring = get_rrect_disc(il_out->server->renderer, r_px, t_px, true, color);
	if (!ring) {
		il_render_add_outline(pass, output, lx, ly, lw, lh, thickness, color);
		return;
	}

	/* 4 straight edges aligned to exact buffer-pixel corner tangent points */
	add_buf_rect(pass, output, x1 + r_px, y1, x2 - r_px, y1 + t_px, color);
	add_buf_rect(pass, output, x1 + r_px, y2 - t_px, x2 - r_px, y2, color);
	add_buf_rect(pass, output, x1, y1 + r_px, x1 + t_px, y2 - r_px, color);
	add_buf_rect(pass, output, x2 - t_px, y1 + r_px, x2, y2 - r_px, color);

	/* 4 anti-aliased quarter-circle arc corners sampled 1:1 */
	double fr = (double)r_px;
	struct { int dx1, dy1, dx2, dy2; double sx, sy; } q[4] = {
		{ x1,        y1,        x1 + r_px, y1 + r_px, 0.0, 0.0 },
		{ x2 - r_px, y1,        x2,        y1 + r_px, fr,  0.0 },
		{ x1,        y2 - r_px, x1 + r_px, y2,        0.0, fr  },
		{ x2 - r_px, y2 - r_px, x2,        y2,        fr,  fr  },
	};
	for (int i = 0; i < 4; i++) {
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = ring,
			.src_box = { q[i].sx, q[i].sy, fr, fr },
			.dst_box = buf_box_from_edges(output, q[i].dx1, q[i].dy1, q[i].dx2, q[i].dy2),
			.clip = g_render_clip,
			.transform = output->transform,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		});
	}
}

void il_render_add_shadow(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double radius, float strength)
{
	struct il_output *il_out = output->data;
	if (!il_out || !il_out->server || !il_out->server->config.polish_shadows) {
		return;
	}
	if (lw <= 0.0 || lh <= 0.0 || strength <= 0.01f || !il_out->server->renderer) {
		return;
	}
	bool rounded = il_out->server->config.polish_rounded_corners;
	double eff_r = rounded ? fmin(radius, fmin(lw, lh) * 0.5) : 0.0;
	int r_bucket = (int)llround(eff_r / 4.0) * 4;
	int pad_px = 0, corner_px = 0;
	struct wlr_texture *tex = get_shadow_tex(il_out->server->renderer, r_bucket,
			&pad_px, &corner_px);
	if (!tex) {
		return;
	}

	double pad = (double)pad_px;
	double corner = fmin((double)corner_px, fmin(lw, lh) * 0.5 + pad);
	double oy = 3.0;
	double x = lx - pad;
	double y = ly - pad + oy;
	double w = lw + pad * 2.0;
	double h = lh + pad * 2.0;
	double sc = (double)corner_px;
	double sz = (double)(corner_px * 2 + 4);
	float alpha = fminf(1.0f, strength * (il_out->server->config.theme.is_light ? 0.58f : 0.90f));

	/* 8 exterior rounded-SDF slices + center core matching exact corner radius */
	struct { double dx, dy, dw, dh, sx, sy, sw, sh; } slices[8] = {
		{ x,              y,              corner,            corner,            0.0,     0.0,     sc,  sc  },
		{ x + w - corner, y,              corner,            corner,            sz - sc, 0.0,     sc,  sc  },
		{ x,              y + h - corner, corner,            corner,            0.0,     sz - sc, sc,  sc  },
		{ x + w - corner, y + h - corner, corner,            corner,            sz - sc, sz - sc, sc,  sc  },
		{ x + corner,     y,              w - corner * 2.0,  corner,            sc,      0.0,     4.0, sc  },
		{ x + corner,     y + h - corner, w - corner * 2.0,  corner,            sc,      sz - sc, 4.0, sc  },
		{ x,              y + corner,     corner,            h - corner * 2.0,  0.0,     sc,      sc,  4.0 },
		{ x + w - corner, y + corner,     corner,            h - corner * 2.0,  sz - sc, sc,      sc,  4.0 },
	};
	for (int i = 0; i < 8; i++) {
		if (slices[i].dw <= 0.0 || slices[i].dh <= 0.0) continue;
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = tex,
			.src_box = { slices[i].sx, slices[i].sy, slices[i].sw, slices[i].sh },
			.dst_box = il_render_to_buffer_box(output,
					slices[i].dx, slices[i].dy, slices[i].dw, slices[i].dh),
			.clip = g_render_clip,
			.transform = output->transform,
			.alpha = &alpha,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		});
	}
}

#define to_buffer_box il_render_to_buffer_box
#define add_logical_rect il_render_add_rect

static struct il_server *g_active_hud_server = NULL;

struct wlr_box il_render_minimap_box(int vp_w, int vp_h)
{
	double x = (double)(vp_w - MINIMAP_W - MINIMAP_MARGIN);
	double y = (double)(vp_h - MINIMAP_H - MINIMAP_MARGIN);
	if (g_active_hud_server) {
		il_widgets_get_pos(&g_active_hud_server->widgets, "minimap",
				vp_w, vp_h, MINIMAP_W, MINIMAP_H, &x, &y);
	}
	return (struct wlr_box){
		.x = (int)llround(x),
		.y = (int)llround(y),
		.width = MINIMAP_W,
		.height = MINIMAP_H,
	};
}

static struct wlr_box hud_button_box(int vp_h, int index)
{
	double bx = HUD_MARGIN;
	double by = vp_h - HUD_BTN_SIZE - HUD_MARGIN;
	if (g_active_hud_server) {
		double total_w = 7 * HUD_BTN_SIZE + 6 * HUD_BTN_GAP;
		int vp_w = 1280, tmp_h = vp_h;
		struct il_output *out = il_output_primary(g_active_hud_server);
		if (out) il_output_logical_size(out, &vp_w, &tmp_h);
		il_widgets_get_pos(&g_active_hud_server->widgets, "toolbar",
				vp_w, vp_h, total_w, HUD_BTN_SIZE, &bx, &by);
	}
	return (struct wlr_box){
		.x = (int)llround(bx) + index * (HUD_BTN_SIZE + HUD_BTN_GAP),
		.y = (int)llround(by),
		.width = HUD_BTN_SIZE,
		.height = HUD_BTN_SIZE,
	};
}

struct wlr_box il_render_gesture_pill_box(const struct il_server *server, int vp_w, int vp_h)
{
	double cfg_w = server ? server->config.pill_width : 240.0;
	double cfg_h = server ? server->config.pill_height : 8.0;
	int pw = (int)llround(fmin(cfg_w + 40.0, (double)vp_w * 0.72));
	int ph = (int)llround(fmax(34.0, cfg_h + 24.0));
	return (struct wlr_box){
		.x = (vp_w - pw) / 2,
		.y = vp_h - ph,
		.width = pw,
		.height = ph,
	};
}

static inline struct wlr_render_color hud_fg_col(const struct il_server *server)
{
	return il_wlr_col(server->config.theme.fg);
}

static void draw_hud_pill(struct wlr_render_pass *pass,
		struct wlr_output *wlr_output, double px, double py, double pw, double ph);

static void controls_geometry(int vp_w, int vp_h, struct wlr_box *card,
		double *track_x, double *track_w)
{
	const int pw = 212;
	const int ph = 64;
	double x = (double)(vp_w - pw - 14);
	double y = 44.0;
	if (g_active_hud_server) {
		il_widgets_get_pos(&g_active_hud_server->widgets, "controls",
				vp_w, vp_h, pw, ph, &x, &y);
	}
	card->x = (int)llround(x);
	card->y = (int)llround(y);
	card->width = pw;
	card->height = ph;
	*track_x = (double)card->x + 38.0;
	*track_w = 96.0;
}

static bool controls_visible(const struct il_server *server, int vp_w)
{
	return il_server_hud_visible(server) &&
	       il_widgets_is_enabled(&server->widgets, "controls") &&
	       !server->whiteboard.ink_mode &&
	       !server->launcher.open &&
	       !server->power_panel.open &&
	       !server->network_panel.open &&
	       !server->bluetooth_panel.open &&
	       !server->mixer_panel.open &&
	       vp_w >= 460;
}

enum il_hud_control il_render_controls_hit_test(struct il_server *server,
		int vp_w, int vp_h, double sx, double sy)
{
	if (!controls_visible(server, vp_w)) {
		return IL_CTRL_NONE;
	}
	struct wlr_box card;
	double track_x = 0.0, track_w = 0.0;
	controls_geometry(vp_w, vp_h, &card, &track_x, &track_w);
	if (sx < card.x || sx > card.x + card.width ||
	    sy < card.y || sy > card.y + card.height) {
		return IL_CTRL_NONE;
	}
	bool top_row = (sy < (double)card.y + (double)card.height * 0.5);
	if (top_row) {
		if (sx >= (double)card.x + (double)card.width - 28.0) {
			return IL_CTRL_MIXER;
		}
		if (sx < track_x - 4.0) {
			return IL_CTRL_MUTE;
		}
		return IL_CTRL_VOLUME;
	}
	if (server->system.backlight.available) {
		return IL_CTRL_BRIGHTNESS;
	}
	return IL_CTRL_NONE;
}

void il_render_controls_drag(struct il_server *server, int vp_w, int vp_h,
		enum il_hud_control ctrl, double sx, bool final_commit)
{
	struct wlr_box card;
	double track_x = 0.0, track_w = 0.0;
	controls_geometry(vp_w, vp_h, &card, &track_x, &track_w);
	double frac = (sx - track_x) / track_w;
	if (frac < 0.0) frac = 0.0;
	if (frac > 1.0) frac = 1.0;
	int pct = (int)llround(frac * 100.0);

	if (ctrl == IL_CTRL_VOLUME) {
		il_system_set_volume(server, pct, final_commit);
		il_outputs_damage_box(server, card.x - 4.0, card.y - 4.0,
				card.width + 8.0, card.height + 8.0);
	} else if (ctrl == IL_CTRL_BRIGHTNESS) {
		il_sensors_note_manual_brightness(&server->sensors);
		il_system_set_brightness(server, pct);
		il_outputs_damage_box(server, card.x - 4.0, card.y - 4.0,
				card.width + 8.0, card.height + 8.0);
	}
}

static void render_slider_row(struct wlr_render_pass *pass, struct wlr_output *wlr_output,
		double tx, double ty, double tw, double row_y, int pct,
		struct wlr_render_color fill_col, const char *txt)
{
	struct il_output *il_out = wlr_output->data;
	struct wlr_render_color fg = (il_out && il_out->server)
		? hud_fg_col(il_out->server)
		: (struct wlr_render_color){0.88f, 0.92f, 0.98f, 0.95f};
	const double th = 7.0;
	struct wlr_render_color trk = (il_out && il_out->server)
		? il_wlr_col_a(il_out->server->config.theme.border_strong, 0.55f)
		: (struct wlr_render_color){0.17f, 0.21f, 0.28f, 0.45f};
	il_render_add_rounded_rect(pass, wlr_output, tx, ty, tw, th, th * 0.5, trk);
	double fw = tw * ((double)pct / 100.0);
	if (fw > 0.5) {
		il_render_add_rounded_rect(pass, wlr_output, tx, ty, fw, th, th * 0.5, fill_col);
	}
	double kx = tx + fw - 4.5;
	if (kx < tx - 2.0) kx = tx - 2.0;
	if (kx > tx + tw - 7.0) kx = tx + tw - 7.0;
	il_render_add_rounded_rect(pass, wlr_output, kx, ty - 4.0, 9.0, 15.0, 4.5, fg);
	il_font_draw(pass, wlr_output, txt, tx + tw + 8.0, row_y + 5.0, 1.45, 42.0, fg);
}

static void render_speaker_glyph(struct wlr_render_pass *pass, struct wlr_output *wlr_output,
		double ix, double iy, bool muted, struct wlr_render_color vcol)
{
	struct il_output *il_out = wlr_output->data;
	struct wlr_render_color fg = (il_out && il_out->server)
		? il_wlr_col(il_out->server->config.theme.fg)
		: (struct wlr_render_color){0.82f, 0.88f, 0.96f, 0.95f};
	add_logical_rect(pass, wlr_output, ix, iy + 3.0, 5.0, 6.0, fg);
	add_logical_rect(pass, wlr_output, ix + 5.0, iy + 1.0, 4.0, 10.0, fg);
	if (muted) {
		add_logical_rect(pass, wlr_output, ix + 11.0, iy + 2.0, 6.0, 2.0, vcol);
		add_logical_rect(pass, wlr_output, ix + 11.0, iy + 8.0, 6.0, 2.0, vcol);
		add_logical_rect(pass, wlr_output, ix + 13.0, iy + 4.0, 2.0, 4.0, vcol);
	} else {
		add_logical_rect(pass, wlr_output, ix + 11.0, iy + 3.0, 2.0, 6.0, vcol);
		add_logical_rect(pass, wlr_output, ix + 15.0, iy + 1.0, 2.0, 10.0, vcol);
	}
}

static void render_sun_glyph(struct wlr_render_pass *pass, struct wlr_output *wlr_output,
		double sx, double sy, struct wlr_render_color bcol)
{
	add_logical_rect(pass, wlr_output, sx - 3.0, sy - 3.0, 6.0, 6.0, bcol);
	add_logical_rect(pass, wlr_output, sx - 6.0, sy - 1.0, 2.0, 2.0, bcol);
	add_logical_rect(pass, wlr_output, sx + 4.0, sy - 1.0, 2.0, 2.0, bcol);
	add_logical_rect(pass, wlr_output, sx - 1.0, sy - 6.0, 2.0, 2.0, bcol);
	add_logical_rect(pass, wlr_output, sx - 1.0, sy + 4.0, 2.0, 2.0, bcol);
}

static void render_controls_hud(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	if (!controls_visible(server, vp_w)) {
		return;
	}
	struct wlr_box card;
	double tx = 0.0, tw = 0.0;
	controls_geometry(vp_w, vp_h, &card, &tx, &tw);
	draw_hud_pill(pass, output->wlr_output, card.x, card.y, card.width, card.height);

	const struct il_audio_state *au = &server->system.audio;
	const struct il_backlight_state *bl = &server->system.backlight;

	/* Row 1: Speaker icon + Volume slider */
	double r1y = (double)card.y + 8.0;
	double ix = (double)card.x + 12.0;
	struct wlr_render_color vcol = au->muted
		? il_wlr_col(server->config.theme.danger)
		: il_wlr_col(server->config.theme.accent);
	render_speaker_glyph(pass, output->wlr_output, ix, r1y + 5.0, au->muted, vcol);
	char vtxt[12];
	if (au->muted) {
		snprintf(vtxt, sizeof(vtxt), "MUTE");
	} else {
		snprintf(vtxt, sizeof(vtxt), "%d%%", au->percent);
	}
	render_slider_row(pass, output->wlr_output, tx, r1y + 7.5, tw, r1y,
			au->muted ? 0 : au->percent, vcol, vtxt);

	/* Compact [≡] Volume Mixer button on top-right of controls widget */
	double mx = (double)card.x + (double)card.width - 26.0;
	double my = r1y + 2.0;
	il_render_add_rounded_rect(pass, output->wlr_output, mx, my, 20.0, 18.0, 5.0,
			il_wlr_col(server->config.theme.surface_alt));
	il_render_add_rounded_rect(pass, output->wlr_output, mx + 4.0, my + 4.5, 12.0, 2.0, 1.0,
			il_wlr_col(server->config.theme.accent));
	il_render_add_rounded_rect(pass, output->wlr_output, mx + 4.0, my + 8.5, 12.0, 2.0, 1.0,
			il_wlr_col(server->config.theme.accent));
	il_render_add_rounded_rect(pass, output->wlr_output, mx + 4.0, my + 12.5, 12.0, 2.0, 1.0,
			il_wlr_col(server->config.theme.accent));

	/* Row 2: Sun icon + Brightness slider */
	double r2y = (double)card.y + 36.0;
	struct wlr_render_color bcol = il_wlr_col(server->config.theme.warn);
	render_sun_glyph(pass, output->wlr_output, ix + 6.0, r2y + 8.0, bcol);
	char btxt[12];
	if (bl->available) {
		snprintf(btxt, sizeof(btxt), "%d%%", bl->percent);
	} else {
		snprintf(btxt, sizeof(btxt), "--");
	}
	render_slider_row(pass, output->wlr_output, tx, r2y + 7.5, tw, r2y,
			bl->available ? bl->percent : 0, bcol, btxt);
}

static void render_osd_hud(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	const struct il_system *sys = &output->server->system;
	if (sys->osd_kind == 0 || vp_w < 260) {
		return;
	}
	double pw = 224.0, ph = 34.0;
	double px = ((double)vp_w - pw) * 0.5;
	double py = il_server_hud_visible(output->server) ? 46.0 : 14.0;
	draw_hud_pill(pass, output->wlr_output, px, py, pw, ph);

	if (sys->osd_kind == 1) {
		struct wlr_render_color vcol = sys->audio.muted
			? il_wlr_col(output->server->config.theme.danger)
			: il_wlr_col(output->server->config.theme.accent);
		render_speaker_glyph(pass, output->wlr_output, px + 14.0, py + 11.0,
				sys->audio.muted, vcol);
		char vtxt[12];
		if (sys->audio.muted) {
			snprintf(vtxt, sizeof(vtxt), "MUTE");
		} else {
			snprintf(vtxt, sizeof(vtxt), "%d%%", sys->audio.percent);
		}
		render_slider_row(pass, output->wlr_output, px + 40.0, py + 13.5, 130.0,
				py + 6.0, sys->audio.muted ? 0 : sys->audio.percent, vcol, vtxt);
	} else if (sys->osd_kind == 2) {
		struct wlr_render_color bcol = il_wlr_col(output->server->config.theme.warn);
		render_sun_glyph(pass, output->wlr_output, px + 20.0, py + 17.0, bcol);
		char btxt[12];
		snprintf(btxt, sizeof(btxt), "%d%%", sys->backlight.percent);
		render_slider_row(pass, output->wlr_output, px + 40.0, py + 13.5, 130.0,
				py + 6.0, sys->backlight.percent, bcol, btxt);
	} else if (sys->osd_kind == 3) {
		const struct il_theme *th = &output->server->config.theme;
		static const char *const clbls[5] = {
			"CAFFEINE OFF", "CAFFEINE ON", "CAFFEINE 30M", "CAFFEINE 1H", "CAFFEINE 2H"
		};
		int cm = sys->caffeine_mode;
		if (cm < 0 || cm > 4) cm = 0;
		double tw = il_font_measure_width(clbls[cm], 1.55);
		il_font_draw_bold(pass, output->wlr_output, clbls[cm],
				px + (pw - tw) * 0.5, py + 10.0, 1.55, pw - 16.0,
				cm > 0 ? il_wlr_col(th->accent) : il_wlr_col(th->fg_muted));
	} else if (sys->osd_kind == 4) {
		const struct il_theme *th = &output->server->config.theme;
		bool locked = output->server->config.sensor_rotation_lock;
		const char *lbl = locked ? "ROTATION LOCKED" : "AUTO ROTATE ON";
		double tw = il_font_measure_width(lbl, 1.55);
		il_font_draw_bold(pass, output->wlr_output, lbl,
				px + (pw - tw) * 0.5, py + 10.0, 1.55, pw - 16.0,
				locked ? il_wlr_col(th->accent) : il_wlr_col(th->fg));
	} else if (sys->osd_kind == 5) {
		const struct il_theme *th = &output->server->config.theme;
		bool desktop = output->server->gamepad.desktop_mode;
		const char *lbl = desktop ? "GAMEPAD DESKTOP" : "GAME PASSTHROUGH";
		double tw = il_font_measure_width(lbl, 1.50);
		il_font_draw_bold(pass, output->wlr_output, lbl,
				px + (pw - tw) * 0.5, py + 10.0, 1.50, pw - 16.0,
				desktop ? il_wlr_col(th->fg) : il_wlr_col(th->accent));
	}
}

static void rotate_prompt_rect(const struct il_server *server, int vp_w, int vp_h,
		double *ox, double *oy, double *ow, double *oh)
{
	double sz = 46.0;
	*ow = sz;
	*oh = sz;
	*ox = (double)vp_w - sz - 16.0;
	if (il_server_hud_visible(server) &&
	    il_widgets_is_enabled((struct il_widgets *)&server->widgets, "minimap")) {
		*oy = (double)vp_h - MINIMAP_H - MINIMAP_MARGIN - sz - 12.0;
	} else {
		*oy = (double)vp_h - sz - 16.0;
	}
}

bool il_render_rotate_prompt_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	if (!il_sensors_rotate_prompt_visible(&server->sensors) || server->osk.open) {
		return false;
	}
	double bx, by, bw, bh;
	rotate_prompt_rect(server, vp_w, vp_h, &bx, &by, &bw, &bh);
	if (sx >= bx && sx <= bx + bw && sy >= by && sy <= by + bh) {
		il_sensors_apply_rotate_prompt(&server->sensors);
		return true;
	}
	return false;
}

static void render_rotate_prompt(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	if (!il_sensors_rotate_prompt_visible(&server->sensors) || server->osk.open) {
		return;
	}
	double rem = il_sensors_rotate_prompt_remaining(&server->sensors);
	double bx, by, bw, bh;
	rotate_prompt_rect(server, vp_w, vp_h, &bx, &by, &bw, &bh);

	const struct il_theme *th = &server->config.theme;
	double r = fmin(server->config.corner_radius, 12.0);
	struct wlr_render_color ac = il_wlr_col(th->accent);
	struct wlr_render_color fg = il_wlr_col(th->fg);

	il_render_add_shadow(pass, output->wlr_output, bx, by, bw, bh, r, 0.75f);
	il_render_add_rounded_rect(pass, output->wlr_output, bx, by, bw, bh, r,
			il_wlr_col_a(th->surface, 0.96f));
	il_render_add_rounded_outline(pass, output->wlr_output, bx, by, bw, bh, r, 1.8, ac);

	/* Rotating-screen glyph */
	double cx = bx + bw * 0.5;
	double cy = by + bh * 0.5 - 1.5;
	add_logical_rect(pass, output->wlr_output, cx - 8.5, cy - 8.5, 17.0, 2.0, fg);
	add_logical_rect(pass, output->wlr_output, cx + 6.5, cy - 8.5, 2.0, 14.0, fg);
	add_logical_rect(pass, output->wlr_output, cx - 8.5, cy + 6.5, 12.0, 2.0, fg);
	add_logical_rect(pass, output->wlr_output, cx - 8.5, cy - 2.5, 2.0, 9.0, fg);
	add_logical_rect(pass, output->wlr_output, cx + 3.5, cy - 11.5, 5.5, 3.0, ac);
	add_logical_rect(pass, output->wlr_output, cx - 3.5, cy - 4.0, 7.0, 8.0, ac);

	/* Subtle countdown bar along bottom inside pill */
	double bar_w = (bw - 14.0) * rem;
	if (bar_w > 1.0) {
		il_render_add_rounded_rect(pass, output->wlr_output,
				bx + 7.0, by + bh - 6.0, bar_w, 2.5, 1.25, ac);
	}
}

enum il_hud_action il_render_hud_hit_test(int vp_w, int vp_h, double sx, double sy)
{
	(void)vp_w;
	const enum il_hud_action actions[7] = {
		IL_HUD_LAUNCHER,
		IL_HUD_HOME,
		IL_HUD_LOCK_TOGGLE,
		IL_HUD_ROTATE,
		IL_HUD_OSK,
		IL_HUD_INK,
		IL_HUD_POWER,
	};
	if (g_active_hud_server && !g_active_hud_server->widgets.edit_mode &&
	    !il_widgets_is_enabled(&g_active_hud_server->widgets, "toolbar")) {
		return IL_HUD_NONE;
	}
	for (int i = 0; i < 7; i++) {
		struct wlr_box b = hud_button_box(vp_h, i);
		if (sx >= b.x && sx <= b.x + b.width &&
		    sy >= b.y && sy <= b.y + b.height) {
			return actions[i];
		}
	}
	return IL_HUD_NONE;
}

static void compute_minimap_bounds(struct il_server *server, int vp_w, int vp_h,
		double *out_min_x, double *out_min_y, double *out_scale)
{
	const struct il_canvas *c = &server->canvas;
	double half_w = ((double)vp_w * 0.5) / c->zoom;
	double half_h = ((double)vp_h * 0.5) / c->zoom;

	double min_x = c->cam_x - half_w;
	double max_x = c->cam_x + half_w;
	double min_y = c->cam_y - half_h;
	double max_y = c->cam_y + half_h;

	/* Include origin so users never lose spatial orientation. */
	if (-200.0 < min_x) min_x = -200.0;
	if (200.0 > max_x) max_x = 200.0;
	if (-200.0 < min_y) min_y = -200.0;
	if (200.0 > max_y) max_y = 200.0;

	struct il_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!il_view_is_visible(view)) {
			continue;
		}
		double vx, vy, vw, vh;
		il_view_get_world_box(view, &vx, &vy, &vw, &vh);
		if (vx < min_x) min_x = vx;
		if (vy < min_y) min_y = vy;
		if (vx + vw > max_x) max_x = vx + vw;
		if (vy + vh > max_y) max_y = vy + vh;
	}

	double span_x = (max_x - min_x) * 1.25;
	double span_y = (max_y - min_y) * 1.25;
	double sx = (double)(MINIMAP_W - 12) / span_x;
	double sy = (double)(MINIMAP_H - 16) / span_y;
	double scale = (sx < sy) ? sx : sy;

	double mid_x = (min_x + max_x) * 0.5;
	double mid_y = (min_y + max_y) * 0.5;

	*out_min_x = mid_x - ((double)(MINIMAP_W - 12) * 0.5) / scale;
	*out_min_y = mid_y - ((double)(MINIMAP_H - 16) * 0.5) / scale;
	*out_scale = scale;
}

bool il_render_minimap_to_world(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, double *out_wx, double *out_wy)
{
	if (!il_widgets_is_enabled(&server->widgets, "minimap")) {
		return false;
	}
	struct wlr_box mm = il_render_minimap_box(vp_w, vp_h);
	if (sx < mm.x || sx > mm.x + mm.width || sy < mm.y || sy > mm.y + mm.height) {
		return false;
	}

	double min_x, min_y, scale;
	compute_minimap_bounds(server, vp_w, vp_h, &min_x, &min_y, &scale);

	*out_wx = min_x + (sx - (double)(mm.x + 6)) / scale;
	*out_wy = min_y + (sy - (double)(mm.y + 6)) / scale;
	return true;
}

static void render_infinite_grid(struct wlr_render_pass *pass,
		struct il_output *output, const struct il_canvas *canvas,
		int vp_w, int vp_h)
{
	const struct il_config *cfg = &output->server->config;
	const struct il_theme *th = &cfg->theme;
	if (cfg->bg_show_grid) {
		double step = il_canvas_grid_step(canvas->zoom);
		double major_step = step * 4.0;

		double world_left, world_top, world_right, world_bottom;
		il_canvas_screen_to_world(canvas, vp_w, vp_h, 0.0, 0.0, &world_left, &world_top);
		il_canvas_screen_to_world(canvas, vp_w, vp_h, (double)vp_w, (double)vp_h,
				&world_right, &world_bottom);

		/* Subtle major grid lines */
		const struct wlr_render_color major_col = {th->grid_major.r, th->grid_major.g, th->grid_major.b, 0.42f};
		double start_mx = floor(world_left / major_step) * major_step;
		for (double wx = start_mx; wx <= world_right; wx += major_step) {
			double sx, sy;
			il_canvas_world_to_screen(canvas, vp_w, vp_h, wx, 0.0, &sx, &sy);
			add_logical_rect(pass, output->wlr_output, sx, 0.0, 1.0, (double)vp_h, major_col);
		}
		double start_my = floor(world_top / major_step) * major_step;
		for (double wy = start_my; wy <= world_bottom; wy += major_step) {
			double sx, sy;
			il_canvas_world_to_screen(canvas, vp_w, vp_h, 0.0, wy, &sx, &sy);
			add_logical_rect(pass, output->wlr_output, 0.0, sy, (double)vp_w, 1.0, major_col);
		}

		/* Minor grid dots */
		const struct wlr_render_color dot_col = {th->grid.r, th->grid.g, th->grid.b, 0.72f};
		double start_x = floor(world_left / step) * step;
		double start_y = floor(world_top / step) * step;
		for (double wy = start_y; wy <= world_bottom; wy += step) {
			for (double wx = start_x; wx <= world_right; wx += step) {
				double sx, sy;
				il_canvas_world_to_screen(canvas, vp_w, vp_h, wx, wy, &sx, &sy);
				add_logical_rect(pass, output->wlr_output, sx - 1.0, sy - 1.0,
						2.0, 2.0, dot_col);
			}
		}
	}

	/* Origin (0,0) anchor marker */
	double ox, oy;
	il_canvas_world_to_screen(canvas, vp_w, vp_h, 0.0, 0.0, &ox, &oy);
	if (ox >= -48.0 && ox <= (double)vp_w + 48.0 &&
	    oy >= -48.0 && oy <= (double)vp_h + 48.0) {
		struct wlr_render_color ac = il_wlr_col_a(th->accent, 0.72f);
		if (cfg->polish_refined_origin) {
			/* Figma/Miro-style subtle compass ring + hairline ticks */
			il_render_add_rounded_rect(pass, output->wlr_output,
					ox - 10.0, oy - 10.0, 20.0, 20.0, 10.0,
					il_wlr_col_a(th->accent, 0.14f));
			il_render_add_rect(pass, output->wlr_output, ox - 28.0, oy - 0.5, 16.0, 1.0, ac);
			il_render_add_rect(pass, output->wlr_output, ox + 12.0, oy - 0.5, 16.0, 1.0, ac);
			il_render_add_rect(pass, output->wlr_output, ox - 0.5, oy - 28.0, 1.0, 16.0, ac);
			il_render_add_rect(pass, output->wlr_output, ox - 0.5, oy + 12.0, 1.0, 16.0, ac);
			il_render_add_rounded_rect(pass, output->wlr_output,
					ox - 3.0, oy - 3.0, 6.0, 6.0, 3.0, ac);
		} else {
			add_logical_rect(pass, output->wlr_output, ox - 14.0, oy - 1.0, 28.0, 2.0, ac);
			add_logical_rect(pass, output->wlr_output, ox - 1.0, oy - 14.0, 2.0, 28.0, ac);
		}
	}
}

struct surface_render_ctx {
	struct wlr_render_pass *pass;
	struct wlr_output *output;
	const struct il_canvas *canvas;
	int vp_w, vp_h;
	double base_x, base_y;
	bool is_world_space;
	const pixman_region32_t *clip;
	const struct timespec *now;
};

static void render_surface_cb(struct wlr_surface *surface, int sx, int sy, void *data)
{
	struct surface_render_ctx *ctx = data;
	struct wlr_texture *tex = wlr_surface_get_texture(surface);
	if (!tex) {
		return;
	}

	double lx, ly, lw, lh;
	if (ctx->is_world_space) {
		double wx = ctx->base_x + (double)sx;
		double wy = ctx->base_y + (double)sy;
		il_canvas_world_to_screen(ctx->canvas, ctx->vp_w, ctx->vp_h, wx, wy, &lx, &ly);
		lw = (double)surface->current.width * ctx->canvas->zoom;
		lh = (double)surface->current.height * ctx->canvas->zoom;
	} else {
		lx = ctx->base_x + (double)sx;
		ly = ctx->base_y + (double)sy;
		lw = (double)surface->current.width;
		lh = (double)surface->current.height;
	}

	if (lx + lw < 0.0 || ly + lh < 0.0 || lx > ctx->vp_w || ly > ctx->vp_h) {
		return;
	}

	struct wlr_fbox src_box = {0};
	wlr_surface_get_buffer_source_box(surface, &src_box);

	enum wl_output_transform transform = wlr_output_transform_compose(
			wlr_output_transform_invert(surface->current.transform),
			ctx->output->transform);

	struct wlr_box dst_box = to_buffer_box(ctx->output, lx, ly, lw, lh);
	bool needs_bilinear = (ctx->is_world_space && fabs(ctx->canvas->zoom - 1.0) > 0.001) ||
		fabs(src_box.width - lw * ctx->output->scale) > 0.5 ||
		fabs(src_box.height - lh * ctx->output->scale) > 0.5;
	enum wlr_scale_filter_mode filter = needs_bilinear
		? WLR_SCALE_FILTER_BILINEAR
		: WLR_SCALE_FILTER_NEAREST;

	const pixman_region32_t *eff_clip = ctx->clip;
	pixman_region32_t combined_clip;
	if (g_render_clip) {
		if (ctx->clip) {
			pixman_region32_init(&combined_clip);
			pixman_region32_intersect(&combined_clip, ctx->clip, g_render_clip);
			eff_clip = &combined_clip;
		} else {
			eff_clip = g_render_clip;
		}
	}

	wlr_render_pass_add_texture(ctx->pass, &(struct wlr_render_texture_options){
		.texture = tex,
		.src_box = src_box,
		.dst_box = dst_box,
		.clip = eff_clip,
		.transform = transform,
		.filter_mode = filter,
	});

	if (g_render_clip && ctx->clip) {
		pixman_region32_fini(&combined_clip);
	}

	wlr_surface_send_enter(surface, ctx->output);
	wlr_surface_send_frame_done(surface, ctx->now);
}

static void render_views(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h, const struct timespec *now)
{
	struct il_server *server = output->server;
	const struct il_canvas *canvas = &server->canvas;
	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;

	struct il_view *view;
	wl_list_for_each_reverse(view, &server->views, link) {
		if (!il_view_is_visible(view)) {
			continue;
		}

		double wx, wy, ww, wh;
		il_view_get_world_box(view, &wx, &wy, &ww, &wh);

		double sx, sy;
		il_canvas_world_to_screen(canvas, vp_w, vp_h, wx, wy, &sx, &sy);
		double sw = ww * canvas->zoom;
		double sh = wh * canvas->zoom;

		/* Viewport culling for power efficiency */
		if (sx + sw < -32.0 || sy + sh < -32.0 ||
		    sx > (double)vp_w + 32.0 || sy > (double)vp_h + 32.0) {
			continue;
		}

		const struct il_theme *th = &server->config.theme;
		bool is_active = (focused == il_view_surface(view));
		struct wlr_render_color border_col = is_active
			? il_wlr_col(th->accent_border)
			: il_wlr_col(th->border);
		double bw = is_active ? server->config.border_active_w : server->config.border_idle_w;
		if (bw < 0.5) bw = 0.5;

		bool unfocused = il_canvas_is_unfocused(canvas);
		double tb_h = unfocused
			? fmax(IL_VIEW_TITLEBAR_H * canvas->zoom, 28.0)
			: (IL_VIEW_TITLEBAR_H * canvas->zoom);
		double btn_w = unfocused
			? fmax(IL_VIEW_BTN_W * canvas->zoom, 28.0)
			: (IL_VIEW_BTN_W * canvas->zoom);

		double win_r = server->config.polish_rounded_corners
			? fmin(server->config.corner_radius, fmin(sw, sh + tb_h) * 0.25)
			: 0.0;

		/* Elevation drop shadow + subtle active accent focus halo */
		il_render_add_shadow(pass, output->wlr_output,
				sx - bw, sy - tb_h - bw, sw + 2.0 * bw, sh + tb_h + 2.0 * bw,
				win_r, is_active ? 1.05f : 0.65f);
		if (is_active && server->config.polish_focus_glow) {
			il_render_add_rounded_outline(pass, output->wlr_output,
					sx - bw - 2.5, sy - tb_h - bw - 2.5,
					sw + (bw + 2.5) * 2.0, sh + tb_h + (bw + 2.5) * 2.0,
					win_r + 2.5, 2.5, il_wlr_col_a(th->accent, 0.26f));
		}

		/* Touch-friendly titlebar above window (rounded top corners, flat bottom seam) */
		struct wlr_render_color tb_bg = is_active
			? il_wlr_col_a(th->surface_active, 1.0f)
			: il_wlr_col_a(th->surface, 0.96f);
		if (win_r >= 2.0) {
			pixman_region32_t tb_clip;
			const pixman_region32_t *prev_clip = il_render_push_clip(
					output->wlr_output, &tb_clip, sx, sy - tb_h, sw, tb_h);
			il_render_add_rounded_rect(pass, output->wlr_output,
					sx, sy - tb_h, sw, tb_h + win_r, win_r, tb_bg);
			il_render_pop_clip(&tb_clip, prev_clip);
		} else {
			add_logical_rect(pass, output->wlr_output, sx, sy - tb_h, sw, tb_h, tb_bg);
		}

		double text_pad = 10.0 * canvas->zoom;
		double reserve_btns = (sw >= btn_w * 2.5) ? (btn_w * 2.0) : btn_w;
		if (tb_h >= 12.0 && sw > reserve_btns + text_pad * 2.0) {
			struct wlr_texture *ic = NULL;
			double isz = 0.0;
			double icon_gap = 0.0;
			if (server->config.polish_titlebar_icons && tb_h >= 16.0) {
				ic = il_launcher_find_icon(server, il_view_app_id(view));
				if (ic) {
					isz = fmin(16.0 * canvas->zoom, tb_h - 6.0);
					if (isz >= 10.0) {
						icon_gap = 6.0 * canvas->zoom;
					} else {
						ic = NULL;
						isz = 0.0;
					}
				}
			}
			const char *title = il_view_title(view);
			if (!title || title[0] == '\0') {
				title = il_view_app_id(view);
			}
			if (!title || title[0] == '\0') {
				title = "Window";
			}
			double font_px = fmax(1.0, 2.0 * canvas->zoom);
			double avail_w = fmax(8.0, sw - reserve_btns - text_pad * 2.0);
			double max_txt_w = fmax(8.0, avail_w - (ic ? (isz + icon_gap) : 0.0));
			double tw = fmin(il_font_measure_width(title, font_px), max_txt_w);
			double group_w = (ic ? (isz + icon_gap) : 0.0) + tw;
			double group_x = sx + (sw - group_w) * 0.5;
			double max_group_x = sx + sw - reserve_btns - text_pad - group_w;
			if (group_x > max_group_x) group_x = max_group_x;
			if (group_x < sx + text_pad) group_x = sx + text_pad;

			if (ic) {
				wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
					.texture = ic,
					.src_box = { 0, 0, ic->width, ic->height },
					.dst_box = to_buffer_box(output->wlr_output,
							group_x, sy - (tb_h + isz) * 0.5, isz, isz),
					.clip = g_render_clip,
					.transform = output->wlr_output->transform,
					.filter_mode = WLR_SCALE_FILTER_BILINEAR,
				});
			}
			double lh = il_font_line_height(font_px);
			double text_y = sy - (tb_h + lh) * 0.5 + 1.0;
			il_font_draw(pass, output->wlr_output, title,
					group_x + (ic ? (isz + icon_gap) : 0.0), text_y, font_px,
					max_txt_w,
					is_active ? il_wlr_col(th->fg) : il_wlr_col(th->fg_muted));
		}

		/* Fit/Maximize button [square] */
		if (sw >= btn_w * 2.5) {
			double mx = sx + sw - btn_w * 1.5;
			double my = sy - tb_h * 0.5;
			double r = fmax(3.0, 5.5 * canvas->zoom);
			struct wlr_render_color mcol = view->maximized
				? il_wlr_col(th->accent)
				: il_wlr_col(th->fg_muted);
			il_render_add_rounded_outline(pass, output->wlr_output,
					mx - r, my - r, r * 2.0, r * 2.0, 2.0, 1.5, mcol);
		}

		/* Close button [x] */
		if (sw >= btn_w * 1.2) {
			double cx = sx + sw - btn_w * 0.5;
			double cy = sy - tb_h * 0.5;
			double hr = fmax(2.0, 5.0 * canvas->zoom);
			struct wlr_render_color ccol = il_wlr_col(th->danger);
			for (int k = -3; k <= 3; k++) {
				double off = ((double)k / 3.0) * hr;
				add_logical_rect(pass, output->wlr_output, cx + off - 1.0, cy + off - 1.0, 2.2, 2.2, ccol);
				add_logical_rect(pass, output->wlr_output, cx + off - 1.0, cy - off - 1.0, 2.2, 2.2, ccol);
			}
		}

		/* Border enclosing titlebar + window frame */
		il_render_add_rounded_outline(pass, output->wlr_output,
				sx - bw, sy - tb_h - bw, sw + 2.0 * bw, sh + tb_h + 2.0 * bw,
				win_r, bw, border_col);

		/* Clip client surface + subsurfaces to window geometry so CSD shadows don't bleed */
		struct wlr_box clip_buf = to_buffer_box(output->wlr_output, sx, sy, sw, sh);
		pixman_region32_t clip_reg;
		pixman_region32_init_rect(&clip_reg,
				clip_buf.x, clip_buf.y, clip_buf.width, clip_buf.height);

		struct surface_render_ctx ctx = {
			.pass = pass,
			.output = output->wlr_output,
			.canvas = canvas,
			.vp_w = vp_w,
			.vp_h = vp_h,
			.base_x = view->wx,
			.base_y = view->wy,
			.is_world_space = true,
			.clip = &clip_reg,
			.now = now,
		};
		struct wlr_surface *root_surface = view->mapped ? il_view_surface(view) : NULL;
		if (root_surface) {
			wlr_surface_for_each_surface(root_surface, render_surface_cb, &ctx);
		} else if (view->minimized_on_canvas) {
			add_logical_rect(pass, output->wlr_output, sx, sy, sw, sh, il_wlr_col(th->surface_alt));
			if (sw > 140.0 && sh > 44.0) {
				double fpx = fmax(1.5, fmin(3.0, 2.2 * canvas->zoom));
				const char *hint = "Minimized - tap to resume";
				double tw = il_font_measure_width(hint, fpx);
				double tx = sx + fmax(12.0, (sw - tw) * 0.5);
				double ty = sy + (sh - il_font_line_height(fpx)) * 0.5;
				il_font_draw(pass, output->wlr_output, hint, tx, ty, fpx,
						sw - 24.0, il_wlr_col(th->fg_muted));
			}
		}

		/* Popups (menus/tooltips) render unclipped above the window */
		ctx.clip = NULL;
		if (view->type == IL_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base) {
			wlr_xdg_surface_for_each_popup_surface(view->xdg_toplevel->base,
					render_surface_cb, &ctx);
		}
		pixman_region32_fini(&clip_reg);

		if (unfocused) {
			/* Flush rounded corner resize brackets that fit exact window corners */
			double bx = sx - bw;
			double by = sy - tb_h - bw;
			double bw_tot = sw + 2.0 * bw;
			double bh_tot = sh + tb_h + 2.0 * bw;
			double cs = fmin(server->config.resize_handle_size,
					fmin(bw_tot, bh_tot) * 0.25);
			double grip_t = fmin(5.5, fmax(3.5, cs * 0.26));
			struct wlr_render_color sq_fill = is_active
				? il_wlr_col_a(th->accent, 0.96f)
				: il_wlr_col_a(th->fg_muted, 0.85f);
			struct wlr_render_color sq_edge = is_active
				? il_wlr_col_a(th->bg, 0.72f)
				: il_wlr_col_a(th->border_strong, 0.72f);
			double corners[4][2] = {
				{ bx,                by },
				{ bx + bw_tot - cs,  by },
				{ bx,                by + bh_tot - cs },
				{ bx + bw_tot - cs,  by + bh_tot - cs },
			};
			for (int k = 0; k < 4; k++) {
				pixman_region32_t c_clip;
				const pixman_region32_t *prev = il_render_push_clip(
						output->wlr_output, &c_clip,
						corners[k][0], corners[k][1], cs, cs);
				il_render_add_rounded_outline(pass, output->wlr_output,
						bx, by, bw_tot, bh_tot, win_r, grip_t + 1.5, sq_edge);
				il_render_add_rounded_outline(pass, output->wlr_output,
						bx, by, bw_tot, bh_tot, win_r, grip_t, sq_fill);
				il_render_pop_clip(&c_clip, prev);
			}
		} else {
			/* Subtle bottom-right rounded corner resize grip tucked flush to the frame */
			double bx = sx - bw;
			double by = sy - tb_h - bw;
			double bw_tot = sw + 2.0 * bw;
			double bh_tot = sh + tb_h + 2.0 * bw;
			double cs = fmin(fmax(12.0, server->config.resize_handle_size * 0.85),
					fmin(bw_tot, bh_tot) * 0.35);
			double grip_t = fmax(2.5, bw + 1.5);
			struct wlr_render_color gcol = is_active
				? il_wlr_col(th->accent)
				: il_wlr_col(th->border_strong);
			pixman_region32_t c_clip;
			const pixman_region32_t *prev = il_render_push_clip(
					output->wlr_output, &c_clip,
					bx + bw_tot - cs, by + bh_tot - cs, cs, cs);
			il_render_add_rounded_outline(pass, output->wlr_output,
					bx, by, bw_tot, bh_tot, win_r, grip_t, gcol);
			il_render_pop_clip(&c_clip, prev);
		}
	}
}

static void render_layer_range(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h,
		int min_layer, int max_layer, const struct timespec *now)
{
	for (int l = min_layer; l <= max_layer; l++) {
		struct il_layer_surface *ls;
		wl_list_for_each(ls, &output->layers[l], link) {
			if (!ls->mapped) {
				continue;
			}
			struct surface_render_ctx ctx = {
				.pass = pass,
				.output = output->wlr_output,
				.canvas = &output->server->canvas,
				.vp_w = vp_w,
				.vp_h = vp_h,
				.base_x = (double)ls->geo.x,
				.base_y = (double)ls->geo.y,
				.is_world_space = false,
				.now = now,
			};
			wlr_layer_surface_v1_for_each_surface(ls->layer_surface,
					render_surface_cb, &ctx);
		}
	}
}

static void render_minimap_hud(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	if (vp_w < 320 || vp_h < 240 || !il_widgets_is_enabled(&output->server->widgets, "minimap")) {
		return;
	}
	struct il_server *server = output->server;
	const struct il_canvas *c = &server->canvas;
	if (!il_widgets_is_enabled(&server->widgets, "minimap")) {
		return;
	}
	struct wlr_box mm = il_render_minimap_box(vp_w, vp_h);

	/* Panel backdrop + border */
	const struct il_theme *th = &server->config.theme;
	bool light = th->is_light;
	struct il_color hbg = th->surface;
	struct il_color acc = th->accent;
	struct wlr_render_color mm_border = il_wlr_col(th->border);
	il_render_add_shadow(pass, output->wlr_output,
			mm.x, mm.y, mm.width, mm.height, 8.0, 0.60f);
	il_render_add_rounded_rect(pass, output->wlr_output,
			mm.x, mm.y, mm.width, mm.height, 8.0,
			(struct wlr_render_color){hbg.r, hbg.g, hbg.b, fminf(hbg.a, 0.92f)});
	struct wlr_render_color frame_col = c->locked
		? il_wlr_col(th->warn)
		: mm_border;
	il_render_add_rounded_outline(pass, output->wlr_output, mm.x, mm.y, mm.width, mm.height, 8.0, 1.0, frame_col);

	double min_x, min_y, scale;
	compute_minimap_bounds(server, vp_w, vp_h, &min_x, &min_y, &scale);

	/* Origin dot inside minimap */
	double ox = (double)(mm.x + 6) + (0.0 - min_x) * scale;
	double oy = (double)(mm.y + 6) + (0.0 - min_y) * scale;
	if (ox >= mm.x + 2 && ox <= mm.x + mm.width - 4 &&
	    oy >= mm.y + 2 && oy <= mm.y + mm.height - 8) {
		add_logical_rect(pass, output->wlr_output, ox - 2.0, oy - 2.0, 4.0, 4.0,
				(struct wlr_render_color){acc.r, acc.g, acc.b, 0.90f});
	}

	/* Whiteboard ink strokes & Island markers in minimap */
	const struct il_whiteboard *wb = &server->whiteboard;
	size_t step_s = (wb->stroke_count > 120) ? (wb->stroke_count / 120) : 1;
	for (size_t i = 0; i < wb->stroke_count; i += step_s) {
		const struct il_ink_stroke *st = &wb->strokes[i];
		size_t step_p = (st->count > 8) ? (st->count / 8) : 1;
		for (size_t k = 0; k < st->count; k += step_p) {
			double px = (double)(mm.x + 6) + (st->pts[k].wx - min_x) * scale;
			double py = (double)(mm.y + 6) + (st->pts[k].wy - min_y) * scale;
			if (px >= mm.x + 2 && px <= mm.x + mm.width - 4 &&
			    py >= mm.y + 2 && py <= mm.y + mm.height - 8) {
				add_logical_rect(pass, output->wlr_output, px, py, 2.0, 2.0,
						(struct wlr_render_color){st->r, st->g, st->b, 0.80f});
			}
		}
	}
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		if (!c->bookmarks[i].used) {
			continue;
		}
		double ix = (double)(mm.x + 6) + (c->bookmarks[i].x - min_x) * scale;
		double iy = (double)(mm.y + 6) + (c->bookmarks[i].y - min_y) * scale;
		if (ix >= mm.x + 3 && ix <= mm.x + mm.width - 5 &&
		    iy >= mm.y + 3 && iy <= mm.y + mm.height - 9) {
			add_logical_rect(pass, output->wlr_output, ix - 2.5, iy - 2.5, 5.0, 5.0,
					(struct wlr_render_color){0.96f, 0.72f, 0.24f, 0.95f});
		}
	}

	/* Window footprints */
	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
	struct il_view *view;
	wl_list_for_each_reverse(view, &server->views, link) {
		if (!il_view_is_visible(view)) {
			continue;
		}
		double wx, wy, ww, wh;
		il_view_get_world_box(view, &wx, &wy, &ww, &wh);
		double rx = (double)(mm.x + 6) + (wx - min_x) * scale;
		double ry = (double)(mm.y + 6) + (wy - min_y) * scale;
		double rw = fmax(4.0, ww * scale);
		double rh = fmax(3.0, wh * scale);
		struct wlr_render_color vcol = (focused == il_view_surface(view))
			? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.92f}
			: (light
				? (struct wlr_render_color){0.42f, 0.40f, 0.36f, 0.55f}
				: (struct wlr_render_color){0.48f, 0.54f, 0.66f, 0.75f});
		add_logical_rect(pass, output->wlr_output, rx, ry, rw, rh, vcol);
	}

	/* Active camera viewport outline */
	double vx_w = ((double)vp_w) / c->zoom;
	double vy_h = ((double)vp_h) / c->zoom;
	double vpx = (double)(mm.x + 6) + (c->cam_x - vx_w * 0.5 - min_x) * scale;
	double vpy = (double)(mm.y + 6) + (c->cam_y - vy_h * 0.5 - min_y) * scale;
	double vpw = fmax(6.0, vx_w * scale);
	double vph = fmax(4.0, vy_h * scale);
	struct wlr_render_color cam_col = {acc.r, acc.g, acc.b, 0.92f};
	il_render_add_rounded_outline(pass, output->wlr_output, vpx, vpy, vpw, vph, 3.0, 1.5, cam_col);

	/* Bottom zoom meter bar + percentage inside minimap */
	double z_norm = (log2(c->zoom) - log2(IL_CANVAS_MIN_ZOOM)) /
	                (log2(IL_CANVAS_MAX_ZOOM) - log2(IL_CANVAS_MIN_ZOOM));
	if (z_norm < 0.0) z_norm = 0.0;
	if (z_norm > 1.0) z_norm = 1.0;
	add_logical_rect(pass, output->wlr_output,
			mm.x + 6, mm.y + mm.height - 6, mm.width - 12, 2.0,
			light
				? (struct wlr_render_color){0.55f, 0.52f, 0.46f, 0.50f}
				: (struct wlr_render_color){0.18f, 0.21f, 0.28f, 0.9f});
	add_logical_rect(pass, output->wlr_output,
			mm.x + 6 + z_norm * (double)(mm.width - 18), mm.y + mm.height - 7, 6.0, 4.0,
			(struct wlr_render_color){acc.r, acc.g, acc.b, 1.0f});

	char zlabel[16];
	snprintf(zlabel, sizeof(zlabel), "%d%%", (int)llround(c->zoom * 100.0));
	il_font_draw(pass, output->wlr_output, zlabel,
			mm.x + 8, mm.y + 6, 1.5, 60.0,
			light
				? (struct wlr_render_color){0.24f, 0.22f, 0.20f, 0.90f}
				: (struct wlr_render_color){0.62f, 0.72f, 0.86f, 0.90f});
}

static void render_hud_buttons(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	if (vp_w < 360 || vp_h < 180) {
		return;
	}
	const struct il_canvas *c = &output->server->canvas;
	const bool osk_on = output->server->text_input_relay.osk_visible;
	const bool launcher_on = output->server->launcher.open;
	const bool ink_on = output->server->whiteboard.ink_mode;
	const bool power_on = output->server->power_panel.open;
	const struct il_theme *th = &output->server->config.theme;
	const struct wlr_render_color bg = il_wlr_col(th->surface);
	const struct wlr_render_color border = il_wlr_col(th->border);
	const struct wlr_render_color fg = il_wlr_col(th->fg);
	const struct wlr_render_color ac = il_wlr_col(th->accent);

	if (!il_widgets_is_enabled(&output->server->widgets, "toolbar")) {
		return;
	}
	const bool rot_locked = output->server->config.sensor_rotation_lock;
	for (int i = 0; i < 7; i++) {
		struct wlr_box b = hud_button_box(vp_h, i);
		struct wlr_render_color bc = border;
		if (i == 0 && launcher_on) {
			bc = ac;
		} else if (i == 2 && c->locked) {
			bc = (struct wlr_render_color){0.95f, 0.62f, 0.22f, 0.95f};
		} else if (i == 3 && rot_locked) {
			bc = ac;
		} else if (i == 4 && osk_on) {
			bc = ac;
		} else if (i == 5 && ink_on) {
			bc = (struct wlr_render_color){0.96f, 0.72f, 0.24f, 0.95f};
		} else if (i == 6 && power_on) {
			bc = (struct wlr_render_color){0.94f, 0.42f, 0.46f, 0.95f};
		}

	il_render_add_shadow(pass, output->wlr_output, b.x, b.y, b.width, b.height, 8.0, 0.55f);
		il_render_add_rounded_rect(pass, output->wlr_output, b.x, b.y, b.width, b.height, 8.0, bg);
		il_render_add_rounded_outline(pass, output->wlr_output, b.x, b.y, b.width, b.height, 8.0, 1.5, bc);

		double cx = b.x + b.width * 0.5;
		double cy = b.y + b.height * 0.5;
		if (i == 0) {
			/* "+" icon: toggle app launcher */
			add_logical_rect(pass, output->wlr_output, cx - 9.0, cy - 1.5, 18.0, 3.0, fg);
			add_logical_rect(pass, output->wlr_output, cx - 1.5, cy - 9.0, 3.0, 18.0, fg);
		} else if (i == 1) {
			/* Crosshair / home icon: fly to origin (0,0) */
			add_logical_rect(pass, output->wlr_output, cx - 8.0, cy - 8.0, 16.0, 2.0, fg);
			add_logical_rect(pass, output->wlr_output, cx - 8.0, cy + 6.0, 16.0, 2.0, fg);
			add_logical_rect(pass, output->wlr_output, cx - 8.0, cy - 8.0, 2.0, 16.0, fg);
			add_logical_rect(pass, output->wlr_output, cx + 6.0, cy - 8.0, 2.0, 16.0, fg);
			add_logical_rect(pass, output->wlr_output, cx - 2.0, cy - 2.0, 4.0, 4.0, ac);
		} else if (i == 2) {
			/* Lock icon: toggle canvas pan/zoom lock */
			struct wlr_render_color lc = c->locked
				? (struct wlr_render_color){0.95f, 0.62f, 0.22f, 1.0f}
				: fg;
			add_logical_rect(pass, output->wlr_output, cx - 5.0, cy - 9.0, 10.0, 2.0, lc);
			add_logical_rect(pass, output->wlr_output, cx - 5.0, cy - 9.0, 2.0, 7.0, lc);
			if (c->locked) {
				add_logical_rect(pass, output->wlr_output, cx + 3.0, cy - 9.0, 2.0, 7.0, lc);
			}
			add_logical_rect(pass, output->wlr_output, cx - 7.0, cy - 2.0, 14.0, 10.0, lc);
		} else if (i == 3) {
			/* Rotation lock icon: rotating loop + padlock center when locked */
			struct wlr_render_color rc = rot_locked ? ac : fg;
			add_logical_rect(pass, output->wlr_output, cx - 8.5, cy - 8.5, 17.0, 2.0, rc);
			add_logical_rect(pass, output->wlr_output, cx + 6.5, cy - 8.5, 2.0, 14.0, rc);
			add_logical_rect(pass, output->wlr_output, cx - 8.5, cy + 6.5, 12.0, 2.0, rc);
			add_logical_rect(pass, output->wlr_output, cx - 8.5, cy - 2.5, 2.0, 9.0, rc);
			add_logical_rect(pass, output->wlr_output, cx + 3.5, cy - 11.5, 5.0, 3.0, ac);
			if (rot_locked) {
				add_logical_rect(pass, output->wlr_output, cx - 3.0, cy - 5.0, 6.0, 1.5, rc);
				add_logical_rect(pass, output->wlr_output, cx - 3.0, cy - 5.0, 1.5, 4.0, rc);
				add_logical_rect(pass, output->wlr_output, cx + 1.5, cy - 5.0, 1.5, 4.0, rc);
				add_logical_rect(pass, output->wlr_output, cx - 4.0, cy - 1.5, 8.0, 6.0, rc);
			}
		} else if (i == 4) {
			/* Keyboard icon: toggle OSK */
			struct wlr_render_color kc = osk_on ? ac : fg;
			add_logical_rect(pass, output->wlr_output, cx - 10.0, cy - 6.0, 20.0, 12.0, bg);
			add_logical_rect(pass, output->wlr_output, cx - 10.0, cy - 6.0, 20.0, 1.5, kc);
			add_logical_rect(pass, output->wlr_output, cx - 10.0, cy + 4.5, 20.0, 1.5, kc);
			add_logical_rect(pass, output->wlr_output, cx - 10.0, cy - 6.0, 1.5, 12.0, kc);
			add_logical_rect(pass, output->wlr_output, cx + 8.5, cy - 6.0, 1.5, 12.0, kc);
			for (int k = -2; k <= 2; k++) {
				add_logical_rect(pass, output->wlr_output,
						cx + (double)k * 3.5 - 1.0, cy - 2.5, 2.0, 2.0, kc);
			}
			add_logical_rect(pass, output->wlr_output, cx - 5.0, cy + 1.5, 10.0, 1.5, kc);
		} else if (i == 5) {
			/* Pen/Ink icon: toggle canvas whiteboard ink mode */
			struct wlr_render_color ic = ink_on
				? (struct wlr_render_color){0.96f, 0.72f, 0.24f, 1.0f}
				: fg;
			for (int k = -3; k <= 3; k++) {
				add_logical_rect(pass, output->wlr_output,
						cx + (double)k * 2.0 - 1.5, cy - (double)k * 2.0 - 1.5,
						3.5, 3.5, ic);
			}
			add_logical_rect(pass, output->wlr_output, cx - 8.0, cy + 6.0, 4.0, 3.0, ac);
		} else {
			/* Power icon: open ring + top vertical stem */
			struct wlr_render_color pc = power_on
				? (struct wlr_render_color){0.94f, 0.42f, 0.46f, 1.0f}
				: fg;
			add_logical_rect(pass, output->wlr_output, cx - 7.0, cy + 6.0, 14.0, 2.0, pc);
			add_logical_rect(pass, output->wlr_output, cx - 7.0, cy - 4.0, 2.0, 10.0, pc);
			add_logical_rect(pass, output->wlr_output, cx + 5.0, cy - 4.0, 2.0, 10.0, pc);
			add_logical_rect(pass, output->wlr_output, cx - 7.0, cy - 6.0, 4.0, 2.0, pc);
			add_logical_rect(pass, output->wlr_output, cx + 3.0, cy - 6.0, 4.0, 2.0, pc);
			add_logical_rect(pass, output->wlr_output, cx - 1.0, cy - 9.0, 2.0, 9.0, pc);
		}
	}
}

static void render_snap_guides(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	const struct il_snap_guide *g = &output->server->snap_guide;
	const struct il_canvas *c = &output->server->canvas;
	const struct wlr_render_color col = il_wlr_col_a(output->server->config.theme.accent, 0.80f);
	if (g->has_x) {
		double sx, sy;
		il_canvas_world_to_screen(c, vp_w, vp_h, g->x_world, 0.0, &sx, &sy);
		add_logical_rect(pass, output->wlr_output, sx - 0.75, 0.0, 1.5, (double)vp_h, col);
	}
	if (g->has_y) {
		double sx, sy;
		il_canvas_world_to_screen(c, vp_w, vp_h, 0.0, g->y_world, &sx, &sy);
		add_logical_rect(pass, output->wlr_output, 0.0, sy - 0.75, (double)vp_w, 1.5, col);
	}
}

static void draw_hud_pill(struct wlr_render_pass *pass,
		struct wlr_output *wlr_output, double px, double py, double pw, double ph)
{
	struct il_output *il_out = wlr_output->data;
	struct wlr_render_color bg = {0.06f, 0.08f, 0.12f, 0.82f};
	struct wlr_render_color border = {0.26f, 0.32f, 0.44f, 0.80f};
	double r = 10.0;
	if (il_out && il_out->server) {
		const struct il_config *cfg = &il_out->server->config;
		const struct il_theme *th = &cfg->theme;
		bg = il_wlr_col(th->surface);
		border = il_wlr_col(th->border);
		r = cfg->corner_radius;
	}
	r = fmin(r, ph * 0.45);
	il_render_add_shadow(pass, wlr_output, px, py, pw, ph, r, 0.55f);
	il_render_add_rounded_rect(pass, wlr_output, px, py, pw, ph, r, bg);
	il_render_add_rounded_outline(pass, wlr_output, px, py, pw, ph, r, 1.0, border);
}

static struct wlr_render_color usage_meter_color(struct il_server *server, int pct)
{
	if (server) {
		const struct il_theme *th = &server->config.theme;
		if (pct >= 85) return il_wlr_col(th->danger);
		if (pct >= 60) return il_wlr_col(th->warn);
		return il_wlr_col(th->accent);
	}
	if (pct >= 85) {
		return (struct wlr_render_color){0.94f, 0.34f, 0.38f, 0.95f};
	}
	if (pct >= 60) {
		return (struct wlr_render_color){0.95f, 0.68f, 0.24f, 0.95f};
	}
	return (struct wlr_render_color){0.35f, 0.82f, 0.88f, 0.95f};
}

static double draw_usage_pill(struct wlr_render_pass *pass,
		struct wlr_output *wlr_output, double px, double py,
		const char *label, int pct)
{
	const double ph = 26.0;
	const double bar_w = 22.0;
	const double bar_h = 8.0;
	const double font_px = 1.6;
	double tw = il_font_measure_width(label, font_px);
	double pw = 8.0 + bar_w + 7.0 + tw + 9.0;

	draw_hud_pill(pass, wlr_output, px, py, pw, ph);

	double bx = px + 8.0;
	double by = py + (ph - bar_h) * 0.5;
	struct il_output *il_out = wlr_output->data;
	struct wlr_render_color track_col = (il_out && il_out->server)
		? il_wlr_col(il_out->server->config.theme.surface_alt)
		: (struct wlr_render_color){0.14f, 0.17f, 0.24f, 0.95f};
	il_render_add_rounded_rect(pass, wlr_output, bx, by, bar_w, bar_h, bar_h * 0.5, track_col);
	double fw = (bar_w * (double)pct) / 100.0;
	if (fw > 0.5) {
		il_render_add_rounded_rect(pass, wlr_output, bx, by, fw, bar_h, bar_h * 0.5,
				usage_meter_color(il_out ? il_out->server : NULL, pct));
	}

	il_font_draw(pass, wlr_output, label, bx + bar_w + 7.0, py + 8.0, font_px,
			tw + 2.0, ((struct il_output *)wlr_output->data)->server
				? hud_fg_col(((struct il_output *)wlr_output->data)->server)
				: (struct wlr_render_color){0.92f, 0.95f, 1.0f, 1.0f});
	return pw;
}

static double render_clock_hud(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	const struct il_system_stats *st = &output->server->system.stats;
	if (st->clock_text[0] == '\0' || vp_w < 260 ||
	    !il_widgets_is_enabled(&output->server->widgets, "clock")) {
		return (double)vp_w;
	}
	const double font_px = 1.6;
	const double ph = 26.0;
	double py = 12.0;
	double tw = il_font_measure_width(st->clock_text, font_px);
	double pw = tw + 24.0;
	if (pw > (double)vp_w - 28.0) {
		return (double)vp_w;
	}
	double px = ((double)vp_w - pw) * 0.5;
	int tmp_h = 800;
	il_output_logical_size(output, &vp_w, &tmp_h);
	il_widgets_get_pos(&output->server->widgets, "clock", vp_w, tmp_h, pw, ph, &px, &py);

	draw_hud_pill(pass, output->wlr_output, px, py, pw, ph);
	il_font_draw(pass, output->wlr_output, st->clock_text, px + 12.0, py + 7.5,
			font_px, tw + 2.0, hud_fg_col(output->server));
	return px;
}

static void render_perf_hud(struct wlr_render_pass *pass,
		struct il_output *output, double clock_left_x)
{
	(void)clock_left_x;
	struct il_server *server = output->server;
	const struct il_system_stats *st = &server->system.stats;
	int vp_w = 1280, vp_h = 800;
	il_output_logical_size(output, &vp_w, &vp_h);

	char cpu_txt[20];
	snprintf(cpu_txt, sizeof(cpu_txt), "CPU %d%%", st->cpu_percent);
	double cpu_w = 8.0 + 22.0 + 7.0 + il_font_measure_width(cpu_txt, 1.6) + 9.0;
	double cx = 14.0, cy = 12.0;
	if (il_widgets_get_pos(&server->widgets, "cpu", vp_w, vp_h, cpu_w, 26.0, &cx, &cy)) {
		draw_usage_pill(pass, output->wlr_output, cx, cy, cpu_txt, st->cpu_percent);
	}

	if (!st->ram_available) {
		return;
	}
	char ram_txt[32];
	snprintf(ram_txt, sizeof(ram_txt), "RAM %.1f/%.1fG",
			(double)st->ram_used_mb / 1024.0,
			(double)st->ram_total_mb / 1024.0);
	double ram_w = 8.0 + 22.0 + 7.0 + il_font_measure_width(ram_txt, 1.6) + 9.0;
	double rx = 16.0 + cpu_w + 8.0, ry = 16.0;
	if (il_widgets_get_pos(&server->widgets, "ram", vp_w, vp_h, ram_w, 26.0, &rx, &ry)) {
		draw_usage_pill(pass, output->wlr_output, rx, ry, ram_txt, st->ram_percent);
	}
}

static void caffeine_pill_rect(const struct il_server *server, int vp_w,
		double *px, double *py, double *pw, double *ph)
{
	int vp_h = 800;
	struct il_output *out = il_output_primary((struct il_server *)server);
	if (out) il_output_logical_size(out, &vp_w, &vp_h);
	int cm = server->system.caffeine_mode;
	double w = (cm >= 2) ? 74.0 : 58.0;
	*pw = w;
	*ph = 26.0;
	il_widgets_get_pos((struct il_widgets *)&server->widgets, "caffeine",
			vp_w, vp_h, w, 26.0, px, py);
}

bool il_render_caffeine_hit_test(const struct il_server *server, int vp_w, double sx, double sy)
{
	if (!il_server_hud_visible(server) ||
	    !il_widgets_is_enabled(&server->widgets, "caffeine") || vp_w < 380) {
		return false;
	}
	double px, py, pw, ph;
	caffeine_pill_rect(server, vp_w, &px, &py, &pw, &ph);
	return sx >= px && sx <= px + pw && sy >= py && sy <= py + ph;
}

static void render_caffeine_hud(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	struct il_server *server = output->server;
	if (vp_w < 380 || !il_widgets_is_enabled(&server->widgets, "caffeine")) {
		return;
	}
	double px, py, pw, ph;
	caffeine_pill_rect(server, vp_w, &px, &py, &pw, &ph);
	draw_hud_pill(pass, output->wlr_output, px, py, pw, ph);

	const struct il_theme *th = &server->config.theme;
	bool active = il_system_caffeine_active(&server->system);
	if (active) {
		double r = fmin(server->config.corner_radius, ph * 0.45);
		il_render_add_rounded_outline(pass, output->wlr_output,
				px, py, pw, ph, r, 1.3, il_wlr_col(th->accent_border));
	}
	const char *lbl = "AWAKE";
	int cm = server->system.caffeine_mode;
	if (cm == 1) lbl = "ON";
	else if (cm == 2) lbl = "30M";
	else if (cm == 3) lbl = "1H";
	else if (cm == 4) lbl = "2H";
	else lbl = "ZZZ";
	double tw = il_font_measure_width(lbl, 1.35);
	il_font_draw_bold(pass, output->wlr_output, lbl,
			px + (pw - tw) * 0.5, py + 8.0, 1.35, pw - 10.0,
			active ? il_wlr_col(th->accent) : il_wlr_col(th->fg_muted));
}

static void render_battery_hud(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	const struct il_battery_state *bat = &output->server->system.battery;
	const struct il_pen_state *pen = &output->server->system.pen;
	bool show_pen = pen->available && pen->present;
	if ((!bat->available && !show_pen) || vp_w < 240) {
		return;
	}
	char ptxt[16] = {0};
	if (bat->available && bat->power_available) {
		double aw = fabs(bat->power_watts);
		if (aw < 0.05) {
			snprintf(ptxt, sizeof(ptxt), "0.0W");
		} else {
			snprintf(ptxt, sizeof(ptxt), "%s%.1fW",
					(bat->power_watts >= 0.0) ? "+" : "-", aw);
		}
	}

	double bat_w = bat->available ? (bat->power_available ? 152.0 : 86.0) : 0.0;
	double pen_w = show_pen ? 88.0 : 0.0;
	double pw = bat_w + pen_w;
	double ph = 26.0;
	double px = (double)vp_w - pw - 16.0;
	double py = 16.0;
	int tmp_h = 800;
	il_output_logical_size(output, &vp_w, &tmp_h);
	if (!il_widgets_get_pos(&output->server->widgets, "battery",
			vp_w, tmp_h, pw, ph, &px, &py)) {
		return;
	}

	draw_hud_pill(pass, output->wlr_output, px, py, pw, ph);

	const struct il_theme *th = &output->server->config.theme;
	struct wlr_render_color bcol = il_wlr_col(th->fg_muted);

	if (bat->available) {
		/* Tablet battery icon */
		double bx = px + 8.0, by = py + 7.0, bw = 20.0, bh = 12.0;
		add_logical_rect(pass, output->wlr_output, bx, by, bw, 1.5, bcol);
		add_logical_rect(pass, output->wlr_output, bx, by + bh - 1.5, bw, 1.5, bcol);
		add_logical_rect(pass, output->wlr_output, bx, by, 1.5, bh, bcol);
		add_logical_rect(pass, output->wlr_output, bx + bw - 1.5, by, 1.5, bh, bcol);
		add_logical_rect(pass, output->wlr_output, bx + bw, by + 3.0, 2.5, 6.0, bcol);

		struct wlr_render_color fill_col;
		if (bat->charging) {
			fill_col = il_wlr_col(th->success);
		} else if (bat->capacity <= 15) {
			fill_col = il_wlr_col(th->danger);
		} else if (bat->capacity <= 30) {
			fill_col = il_wlr_col(th->warn);
		} else {
			fill_col = il_wlr_col(th->accent);
		}
		double fw = ((bw - 5.0) * (double)bat->capacity) / 100.0;
		if (fw > 0.5) {
			il_render_add_rounded_rect(pass, output->wlr_output, bx + 2.5, by + 2.5, fw, bh - 5.0,
					fmin(2.0, (bh - 5.0) * 0.5), fill_col);
		}

		char txt[16];
		snprintf(txt, sizeof(txt), bat->charging ? "%d%%+" : "%d%%", bat->capacity);
		il_font_draw(pass, output->wlr_output, txt, px + 34.0, py + 7.5, 1.6, 52.0,
				il_wlr_col(th->fg));

		if (bat->power_available) {
			add_logical_rect(pass, output->wlr_output, px + 84.0, py + 5.0, 1.0, ph - 10.0,
					il_wlr_col(th->border));
			struct wlr_render_color wcol = (bat->power_watts > 0.05)
				? il_wlr_col(th->success)
				: il_wlr_col(th->fg_muted);
			il_font_draw(pass, output->wlr_output, ptxt, px + 91.0, py + 8.0, 1.55, 56.0, wcol);
		}
	}

	if (show_pen) {
		double sx = px + bat_w;
		if (bat->available) {
			add_logical_rect(pass, output->wlr_output, sx, py + 5.0, 1.0, ph - 10.0,
					il_wlr_col(th->border));
		}
		/* Compact vertical stylus battery glyph matching the tablet battery style */
		double ix = sx + 8.0, iy = py + 7.0, iw = 16.0, ih = 12.0;
		add_logical_rect(pass, output->wlr_output, ix, iy, iw, 1.5, bcol);
		add_logical_rect(pass, output->wlr_output, ix, iy + ih - 1.5, iw, 1.5, bcol);
		add_logical_rect(pass, output->wlr_output, ix, iy, 1.5, ih, bcol);
		add_logical_rect(pass, output->wlr_output, ix + iw - 1.5, iy, 1.5, ih, bcol);
		add_logical_rect(pass, output->wlr_output, ix + iw, iy + 3.5, 2.0, 5.0, bcol);

		struct wlr_render_color pfill = il_wlr_col(th->fg_muted);
		if (pen->charging) {
			pfill = il_wlr_col(th->success);
		} else if (pen->present) {
			if (pen->capacity >= 0 && pen->capacity <= 15) pfill = il_wlr_col(th->danger);
			else if (pen->capacity >= 0 && pen->capacity <= 30) pfill = il_wlr_col(th->warn);
			else pfill = il_wlr_col(th->accent);
		}
		if (pen->capacity >= 0) {
			double pfw = ((iw - 5.0) * (double)pen->capacity) / 100.0;
			if (pfw > 0.5) {
				il_render_add_rounded_rect(pass, output->wlr_output, ix + 2.5, iy + 2.5,
						pfw, ih - 5.0, fmin(2.0, (ih - 5.0) * 0.5), pfill);
			}
		} else if (pen->present) {
			il_render_add_rounded_rect(pass, output->wlr_output, ix + 2.5, iy + 2.5,
					iw - 5.0, ih - 5.0, 1.5, pfill);
		}

		/* Tiny "P" label + percentage using exact same font/height as battery pill */
		char pen_txt[16];
		if (pen->capacity >= 0) {
			snprintf(pen_txt, sizeof(pen_txt), pen->charging ? "P%d%%+" : "P%d%%", pen->capacity);
		} else if (pen->present) {
			snprintf(pen_txt, sizeof(pen_txt), pen->charging ? "CHG" : "ON");
		} else {
			snprintf(pen_txt, sizeof(pen_txt), "P--");
		}
		struct wlr_render_color pfg = pen->present
			? (pen->charging ? il_wlr_col(th->success) : il_wlr_col(th->fg))
			: il_wlr_col(th->fg_muted);
		il_font_draw(pass, output->wlr_output, pen_txt, sx + 30.0, py + 7.5, 1.55, 54.0, pfg);
	}
}

static void render_whiteboard_ink(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	const struct il_whiteboard *wb = &output->server->whiteboard;
	const struct il_canvas *c = &output->server->canvas;
	for (size_t i = 0; i < wb->stroke_count; i++) {
		const struct il_ink_stroke *st = &wb->strokes[i];
		if (st->count == 0) {
			continue;
		}
		double min_sx, min_sy, max_sx, max_sy;
		il_canvas_world_to_screen(c, vp_w, vp_h, st->min_x, st->min_y, &min_sx, &min_sy);
		il_canvas_world_to_screen(c, vp_w, vp_h, st->max_x, st->max_y, &max_sx, &max_sy);
		double pad = (double)st->width * 1.6 * c->zoom + 4.0;
		if (max_sx + pad < 0.0 || min_sx - pad > (double)vp_w ||
		    max_sy + pad < 0.0 || min_sy - pad > (double)vp_h) {
			continue;
		}

		struct wlr_render_color col = {st->r, st->g, st->b, 0.95f};
		if (st->count == 1) {
			double sx, sy;
			il_canvas_world_to_screen(c, vp_w, vp_h, st->pts[0].wx, st->pts[0].wy, &sx, &sy);
			double d = fmax(1.8, (double)st->width * st->pts[0].pressure * c->zoom);
			add_logical_rect(pass, output->wlr_output, sx - d * 0.5, sy - d * 0.5, d, d, col);
			continue;
		}

		for (size_t k = 1; k < st->count; k++) {
			double ax, ay, bx, by;
			il_canvas_world_to_screen(c, vp_w, vp_h, st->pts[k - 1].wx, st->pts[k - 1].wy, &ax, &ay);
			il_canvas_world_to_screen(c, vp_w, vp_h, st->pts[k].wx, st->pts[k].wy, &bx, &by);
			if (fmax(ax, bx) + pad < 0.0 || fmin(ax, bx) - pad > (double)vp_w ||
			    fmax(ay, by) + pad < 0.0 || fmin(ay, by) - pad > (double)vp_h) {
				continue;
			}
			double avg_p = (double)(st->pts[k - 1].pressure + st->pts[k].pressure) * 0.5;
			double d = fmax(1.6, (double)st->width * avg_p * c->zoom);
			double seg_len = hypot(bx - ax, by - ay);
			double step_px = fmax(1.5, d * 0.42);
			int steps = (int)ceil(seg_len / step_px);
			if (steps < 1) steps = 1;
			if (steps > 40) steps = 40;
			for (int s = 0; s <= steps; s++) {
				double t = (double)s / (double)steps;
				double px = ax + (bx - ax) * t;
				double py = ay + (by - ay) * t;
				add_logical_rect(pass, output->wlr_output,
						px - d * 0.5, py - d * 0.5, d, d, col);
			}
		}
	}
}

int il_render_world_island_hit_test(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	const struct il_canvas *c = &server->canvas;
	if (!il_canvas_is_unfocused(c)) {
		return -1;
	}
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		const struct il_bookmark *bm = &c->bookmarks[i];
		if (!bm->used) {
			continue;
		}
		double wx, wy;
		il_canvas_world_to_screen(c, vp_w, vp_h, bm->x, bm->y, &wx, &wy);
		double tw = il_font_measure_width(bm->name, 1.5);
		double pw = fmax(72.0, tw + 24.0);
		double px = wx - pw * 0.5;
		double py = wy - 16.0;
		double ph = 28.0;
		if (sx >= px - 8.0 && sx <= px + pw + 8.0 &&
		    sy >= py - 6.0 && sy <= py + ph + 6.0) {
			return (int)i;
		}
	}
	return -1;
}

static void render_world_islands(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	const struct il_canvas *c = &output->server->canvas;
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		const struct il_bookmark *bm = &c->bookmarks[i];
		if (!bm->used) {
			continue;
		}
		double sx, sy;
		il_canvas_world_to_screen(c, vp_w, vp_h, bm->x, bm->y, &sx, &sy);
		if (sx < -160.0 || sx > (double)vp_w + 160.0 ||
		    sy < -60.0 || sy > (double)vp_h + 60.0) {
			continue;
		}
		bool editing = (c->editing_bookmark == (int)i);
		const char *label = editing ? c->edit_buf : bm->name;
		double tw = il_font_measure_width(label, editing ? 1.65 : 1.5);
		double pw = editing ? fmax(160.0, tw + 34.0) : (tw + 20.0);
		double ph = editing ? 30.0 : 24.0;
		double px = sx - pw * 0.5;
		double py = sy - ph * 0.5;
		draw_hud_pill(pass, output->wlr_output, px, py, pw, ph);
		if (editing) {
			struct wlr_render_color ac = il_wlr_col(output->server->config.theme.accent);
			double er = fmin(output->server->config.corner_radius, ph * 0.45);
			il_render_add_rounded_outline(pass, output->wlr_output, px, py, pw, ph, er, 1.8, ac);
			il_font_draw(pass, output->wlr_output, label,
					px + 12.0, py + 7.5, 1.65, pw - 26.0, hud_fg_col(output->server));
			double cur_x = px + 12.0 + tw + 2.0;
			if (cur_x > px + pw - 10.0) cur_x = px + pw - 10.0;
			add_logical_rect(pass, output->wlr_output,
					cur_x, py + 6.0, 2.0, ph - 12.0, ac);
		} else {
			struct wlr_render_color ac = il_wlr_col(output->server->config.theme.accent);
			il_font_draw(pass, output->wlr_output, label,
					sx - tw * 0.5, py + 6.5, 1.5, tw + 4.0,
					(struct wlr_render_color){ac.r, ac.g, ac.b, 0.96f});
		}
	}
}

static double island_chip_width(const char *name)
{
	return il_font_measure_width(name, 1.4) + 34.0;
}

static double islands_bar_total_width(const struct il_server *server, int vp_w)
{
	double total = 88.0; /* "+ ISLAND" chip */
	double max_right = controls_visible(server, vp_w)
		? ((double)vp_w - 236.0)
		: ((double)vp_w - 16.0);
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		if (!server->canvas.bookmarks[i].used) {
			continue;
		}
		double cw = island_chip_width(server->canvas.bookmarks[i].name);
		if (16.0 + total + 6.0 + cw > max_right) {
			break;
		}
		total += 6.0 + cw;
	}
	return total;
}

bool il_render_islands_handle_tap(struct il_server *server, int vp_w, double sx, double sy)
{
	if (!il_server_hud_visible(server) ||
	    !il_widgets_is_enabled(&server->widgets, "islands") ||
	    server->whiteboard.ink_mode ||
	    server->launcher.open || server->power_panel.open ||
	    server->network_panel.open || server->bluetooth_panel.open || vp_w < 320) {
		return false;
	}
	double px = 16.0, py = 48.0;
	const double ph = 24.0;
	int tmp_h = 800;
	struct il_output *out = il_output_primary(server);
	if (out) il_output_logical_size(out, &vp_w, &tmp_h);
	double bar_w = islands_bar_total_width(server, vp_w);
	il_widgets_get_pos(&server->widgets, "islands", vp_w, tmp_h, bar_w, ph, &px, &py);
	if (sy < py || sy > py + ph) {
		return false;
	}

	double x = px;
	const double add_w = 88.0;
	if (sx >= x && sx <= x + add_w) {
		for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
			if (!server->canvas.bookmarks[i].used) {
				il_canvas_save_bookmark(&server->canvas, i, NULL);
				il_persistence_mark_dirty(server);
				il_outputs_damage_all(server);
				return true;
			}
		}
		return true;
	}
	x += add_w + 6.0;

	double max_right = controls_visible(server, vp_w)
		? ((double)vp_w - 236.0)
		: ((double)vp_w - 14.0);
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		if (!server->canvas.bookmarks[i].used) {
			continue;
		}
		double cw = island_chip_width(server->canvas.bookmarks[i].name);
		if (x + cw > max_right) {
			break;
		}
		if (sx >= x && sx <= x + cw) {
			if (sx >= x + cw - 20.0) {
				server->canvas.bookmarks[i].used = false;
			} else {
				il_canvas_jump_bookmark(&server->canvas, i);
			}
			il_persistence_mark_dirty(server);
			il_outputs_damage_all(server);
			return true;
		}
		x += cw + 6.0;
	}
	return false;
}

static void render_islands_bar(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	struct il_server *server = output->server;
	if (server->whiteboard.ink_mode || server->launcher.open ||
	    server->power_panel.open || server->network_panel.open ||
	    server->bluetooth_panel.open || vp_w < 320) {
		return;
	}
	double x = 16.0, py = 48.0;
	const double ph = 24.0;
	int tmp_h = 800;
	il_output_logical_size(output, &vp_w, &tmp_h);
	double bar_w = islands_bar_total_width(server, vp_w);
	if (!il_widgets_get_pos(&server->widgets, "islands", vp_w, tmp_h, bar_w, ph, &x, &py)) {
		return;
	}
	const double add_w = 88.0;
	draw_hud_pill(pass, output->wlr_output, x, py, add_w, ph);
	il_font_draw(pass, output->wlr_output, "+ ISLAND", x + 10.0, py + 7.0, 1.4, add_w - 14.0,
			il_wlr_col(server->config.theme.accent));
	x += add_w + 6.0;

	double max_right = controls_visible(server, vp_w)
		? ((double)vp_w - 236.0)
		: ((double)vp_w - 14.0);
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		if (!server->canvas.bookmarks[i].used) {
			continue;
		}
		const char *nm = server->canvas.bookmarks[i].name;
		double cw = island_chip_width(nm);
		if (x + cw > max_right) {
			break;
		}
		draw_hud_pill(pass, output->wlr_output, x, py, cw, ph);
		il_font_draw(pass, output->wlr_output, nm, x + 8.0, py + 7.0, 1.4, cw - 26.0,
				il_wlr_col(server->config.theme.fg));
		il_font_draw(pass, output->wlr_output, "x", x + cw - 15.0, py + 7.0, 1.4, 12.0,
				il_wlr_col(server->config.theme.danger));
		x += cw + 6.0;
	}
}

static double ink_toolbar_left(int vp_w, double *out_w)
{
	const double pw = 434.0;
	if (out_w) *out_w = pw;
	return ((double)vp_w - pw) * 0.5;
}

bool il_render_ink_toolbar_handle_tap(struct il_server *server, int vp_w, double sx, double sy)
{
	struct il_whiteboard *wb = &server->whiteboard;
	if (!wb->ink_mode) {
		return false;
	}
	double pw = 0.0;
	double px = ink_toolbar_left(vp_w, &pw);
	const double py = 44.0, ph = 30.0;
	if (sx < px || sx > px + pw || sy < py || sy > py + ph) {
		return false;
	}

	double cx = px + 10.0;
	for (int i = 0; i < IL_INK_PALETTE_COUNT; i++) {
		if (sx >= cx && sx <= cx + 22.0) {
			wb->color_idx = i;
			wb->eraser_mode = false;
			il_outputs_damage_all(server);
			return true;
		}
		cx += 26.0;
	}

	/* [ERASE] [UNDO] [CLEAR] [DONE] */
	const struct { double w; int act; } btns[4] = {
		{60.0, 0}, {54.0, 1}, {60.0, 2}, {52.0, 3},
	};
	cx += 6.0;
	for (int i = 0; i < 4; i++) {
		if (sx >= cx && sx <= cx + btns[i].w) {
			if (i == 0) {
				wb->eraser_mode = !wb->eraser_mode;
			} else if (i == 1) {
				il_whiteboard_undo(wb);
				il_persistence_mark_dirty(server);
			} else if (i == 2) {
				il_whiteboard_clear(wb);
				il_persistence_mark_dirty(server);
			} else {
				wb->ink_mode = false;
			}
			il_outputs_damage_all(server);
			return true;
		}
		cx += btns[i].w + 6.0;
	}
	return true;
}

static void render_ink_toolbar(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	const struct il_whiteboard *wb = &output->server->whiteboard;
	if (!wb->ink_mode || vp_w < 430) {
		return;
	}
	double pw = 0.0;
	double px = ink_toolbar_left(vp_w, &pw);
	const double py = 44.0, ph = 30.0;
	draw_hud_pill(pass, output->wlr_output, px, py, pw, ph);

	double cx = px + 10.0;
	for (int i = 0; i < IL_INK_PALETTE_COUNT; i++) {
		float r, g, b;
		il_whiteboard_palette_color(i, &r, &g, &b);
		il_render_add_rounded_rect(pass, output->wlr_output, cx, py + 5.0, 20.0, 20.0, 6.0,
				(struct wlr_render_color){r, g, b, 1.0f});
		if (!wb->eraser_mode && wb->color_idx == i) {
			il_render_add_rounded_outline(pass, output->wlr_output,
					cx - 2.0, py + 3.0, 24.0, 24.0, 7.0, 2.0,
					il_wlr_col(output->server->config.theme.fg));
		}
		cx += 26.0;
	}

	const struct il_theme *th = &output->server->config.theme;
	const struct { const char *lbl; double w; bool active; } btns[4] = {
		{"ERASE", 60.0, wb->eraser_mode},
		{"UNDO",  54.0, false},
		{"CLEAR", 60.0, false},
		{"DONE",  52.0, false},
	};
	cx += 6.0;
	for (int i = 0; i < 4; i++) {
		struct wlr_render_color bcol = btns[i].active
			? il_wlr_col(th->warn)
			: il_wlr_col(th->border);
		il_render_add_rounded_rect(pass, output->wlr_output, cx, py + 4.0, btns[i].w, 22.0, 6.0,
				btns[i].active ? il_wlr_col(th->warn_soft) : il_wlr_col(th->surface_alt));
		il_render_add_rounded_outline(pass, output->wlr_output,
				cx, py + 4.0, btns[i].w, 22.0, 6.0, 1.5, bcol);
		il_font_draw(pass, output->wlr_output, btns[i].lbl,
				cx + 7.0, py + 10.0, 1.4, btns[i].w - 10.0, il_wlr_col(th->fg));
		cx += btns[i].w + 6.0;
	}
}

static void render_gesture_pill(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	if (server->osk.open || server->overview.active || vp_w < 300) {
		return;
	}
	bool unfocused = il_canvas_is_unfocused(&server->canvas);
	bool edge_drag = unfocused && (server->input.touch_mode == IL_TOUCH_BOTTOM_EDGE);
	bool pill_drag = !unfocused && (server->input.touch_mode == IL_TOUCH_GESTURE_PILL);
	struct wlr_render_color ac = il_wlr_col(server->config.theme.accent);

	if (edge_drag) {
		double drag_up = fmax(0.0, -server->input.pill_drag_dy);
		const char *lbl = NULL;
		if (drag_up >= server->config.pill_overview_swipe) {
			lbl = "ALL WINDOWS";
		} else if (drag_up >= server->config.pill_unfocus_swipe) {
			lbl = "LAUNCHER";
		}
		if (lbl) {
			double tw = il_font_measure_width(lbl, 1.45);
			double bw = tw + 24.0;
			double bx = ((double)vp_w - bw) * 0.5;
			double lift = fmin(drag_up * 0.32, 42.0);
			double by = (double)vp_h - 46.0 - lift;
			draw_hud_pill(pass, output->wlr_output, bx, by, bw, 24.0);
			il_render_add_rounded_outline(pass, output->wlr_output, bx, by, bw, 24.0,
					fmin(server->config.corner_radius, 10.8), 1.2, ac);
			il_font_draw_bold(pass, output->wlr_output, lbl,
					bx + 12.0, by + 6.5, 1.45, tw + 4.0, hud_fg_col(server));
		}
		return;
	}
	if (unfocused) {
		return;
	}

	double drag_up = pill_drag ? fmax(0.0, -server->input.pill_drag_dy) : 0.0;
	double pw = fmin(server->config.pill_width, (double)vp_w * 0.65);
	double ph = server->config.pill_height;
	double pr = ph * 0.5;
	double px = ((double)vp_w - pw) * 0.5;
	double lift = pill_drag ? fmin(drag_up * 0.32, 34.0) : 0.0;
	double py = (double)vp_h - ph - 8.0 - lift;
	const struct il_theme *th = &server->config.theme;
	struct wlr_render_color halo = th->is_light
		? (struct wlr_render_color){1.0f, 1.0f, 1.0f, 0.42f}
		: (struct wlr_render_color){0.02f, 0.03f, 0.05f, 0.45f};
	il_render_add_shadow(pass, output->wlr_output, px, py, pw, ph, pr, 0.42f);
	il_render_add_rounded_rect(pass, output->wlr_output, px - 1.5, py - 1.5,
			pw + 3.0, ph + 3.0, (ph + 3.0) * 0.5, halo);
	struct wlr_render_color col = pill_drag
		? ac
		: il_wlr_col_a(th->fg, 0.62f);
	il_render_add_rounded_rect(pass, output->wlr_output, px, py, pw, ph, pr, col);

	if (pill_drag && drag_up >= 16.0) {
		const char *lbl = NULL;
		if (drag_up >= server->config.pill_overview_swipe) {
			lbl = "ALL WINDOWS";
		} else if (drag_up >= server->config.pill_unfocus_swipe) {
			lbl = "UNFOCUS";
		}
		if (lbl) {
			double tw = il_font_measure_width(lbl, 1.45);
			double bw = tw + 24.0;
			double bx = ((double)vp_w - bw) * 0.5;
			double by = py - 32.0;
			draw_hud_pill(pass, output->wlr_output, bx, by, bw, 24.0);
			il_render_add_rounded_outline(pass, output->wlr_output, bx, by, bw, 24.0,
					fmin(server->config.corner_radius, 10.8), 1.2, ac);
			il_font_draw_bold(pass, output->wlr_output, lbl,
					bx + 12.0, by + 6.5, 1.45, tw + 4.0,
					hud_fg_col(server));
		}
	}
}

static void render_edge_feedback(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	const struct il_input *input = &output->server->input;
	const struct il_theme *th = &output->server->config.theme;
	uint8_t mask = input->edge_pan_mask;
	const struct wlr_render_color pan_col = il_wlr_col_a(th->accent, 0.72f);
	if (mask & 1) add_logical_rect(pass, output->wlr_output, 0.0, 0.0, 4.0, (double)vp_h, pan_col);
	if (mask & 2) add_logical_rect(pass, output->wlr_output, (double)vp_w - 4.0, 0.0, 4.0, (double)vp_h, pan_col);
	if (mask & 4) add_logical_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, 4.0, pan_col);
	if (mask & 8) add_logical_rect(pass, output->wlr_output, 0.0, (double)vp_h - 4.0, (double)vp_w, 4.0, pan_col);

	if (input->touch_mode == IL_TOUCH_SIDE_EDGE) {
		double p = input->edge_swipe_progress;
		if (p < 0.0) p = 0.0;
		if (p > 1.0) p = 1.0;
		double bar_h = 96.0 + 48.0 * p;
		double bar_w = 5.0 + 8.0 * p;
		double by = ((double)vp_h - bar_h) * 0.5;
		double bx = (input->side_edge_dir < 0) ? 4.0 : ((double)vp_w - bar_w - 4.0);
		struct wlr_render_color col = (p >= 1.0)
			? il_wlr_col_a(th->accent, 0.95f)
			: il_wlr_col_a(th->fg_muted, 0.65f);
		il_render_add_rounded_rect(pass, output->wlr_output, bx, by, bar_w, bar_h, bar_w * 0.5, col);
	}
}

void il_render_output(struct il_output *output)
{
	struct il_server *server = output->server;
	struct wlr_output *wlr_output = output->wlr_output;
	struct wlr_output_state state;
	wlr_output_state_init(&state);

	struct wlr_render_pass *pass = wlr_output_begin_render_pass(wlr_output, &state, NULL);
	if (!pass) {
		wlr_output_state_finish(&state);
		return;
	}

	pixman_region32_t frame_damage;
	pixman_region32_init(&frame_damage);
	wlr_damage_ring_rotate_buffer(&output->damage_ring, state.buffer, &frame_damage);
	g_render_clip = &frame_damage;

	int vp_w, vp_h;
	il_output_logical_size(output, &vp_w, &vp_h);

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	/* Clear whiteboard background & render active pattern / procedural chunks */
	add_logical_rect(pass, wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			il_wlr_col(server->config.theme.bg));
	server->bg_pending = il_background_render(pass, output, vp_w, vp_h);

	render_infinite_grid(pass, output, &server->canvas, vp_w, vp_h);
	render_whiteboard_ink(pass, output, vp_w, vp_h);
	render_world_islands(pass, output, vp_w, vp_h);
	render_layer_range(pass, output, vp_w, vp_h, 0, 1, &now);
	render_views(pass, output, vp_w, vp_h, &now);
	il_xwayland_render_or(pass, output, vp_w, vp_h, &now);
	render_snap_guides(pass, output, vp_w, vp_h);

	/* Only show HUD controls, minimap, islands, ink bar, dock, and top status pills when HUD visible */
	g_active_hud_server = server;
	if (il_server_hud_visible(server) || server->widgets.edit_mode ||
	    server->widgets.edit_anim > 0.01) {
		render_minimap_hud(pass, output, vp_w, vp_h);
		render_hud_buttons(pass, output, vp_w, vp_h);
		il_launcher_render_dock(pass, output, vp_w, vp_h);
		double clock_x = render_clock_hud(pass, output, vp_w);
		render_perf_hud(pass, output, clock_x);
		render_battery_hud(pass, output, vp_w);
		render_caffeine_hud(pass, output, vp_w);
		render_controls_hud(pass, output, vp_w, vp_h);
		il_network_panel_render_hud_button(pass, output, vp_w);
		il_bluetooth_panel_render_hud_button(pass, output, vp_w);
		render_islands_bar(pass, output, vp_w);
		render_ink_toolbar(pass, output, vp_w);
		il_widgets_render(pass, output, vp_w, vp_h);
		il_widgets_render_edit_overlay(pass, output, vp_w, vp_h);
	}

	il_overview_render(pass, output, vp_w, vp_h, &now);
	il_power_panel_render(pass, output, vp_w, vp_h);
	il_launcher_render(pass, output, vp_w, vp_h);
	il_network_panel_render(pass, output, vp_w, vp_h);
	il_bluetooth_panel_render(pass, output, vp_w, vp_h);
	il_mixer_panel_render(pass, output, vp_w, vp_h);
	if (server->lockscreen.locked) {
		il_lockscreen_render(pass, output, vp_w, vp_h);
		il_osk_render(pass, output, vp_w, vp_h);
	} else {
		il_osk_render(pass, output, vp_w, vp_h);
		render_layer_range(pass, output, vp_w, vp_h, 2, 3, &now);
		render_osd_hud(pass, output, vp_w);
		render_gesture_pill(pass, output, vp_w, vp_h);
		render_rotate_prompt(pass, output, vp_w, vp_h);
		render_edge_feedback(pass, output, vp_w, vp_h);
	}

	/* Render Wayland Drag-and-Drop icon on top at active finger/cursor position */
	struct wlr_drag *drag = output->server->input.active_drag;
	if (drag && drag->icon && drag->icon->surface && drag->icon->surface->mapped) {
		struct surface_render_ctx dctx = {
			.pass = pass,
			.output = wlr_output,
			.canvas = &output->server->canvas,
			.vp_w = vp_w,
			.vp_h = vp_h,
			.base_x = output->server->input.drag_sx,
			.base_y = output->server->input.drag_sy,
			.is_world_space = false,
			.now = &now,
		};
		wlr_surface_for_each_surface(drag->icon->surface, render_surface_cb, &dctx);
	}

	/* Stylus hover / contact reticle */
	if (server->input.stylus_in_proximity) {
		double sx = server->input.stylus_sx;
		double sy = server->input.stylus_sy;
		struct wlr_render_color ac = il_wlr_col(server->config.theme.accent);
		if (server->input.stylus_tip_down) {
			il_render_add_rounded_rect(pass, wlr_output, sx - 2.5, sy - 2.5, 5.0, 5.0, 2.5, ac);
		} else {
			il_render_add_rounded_outline(pass, wlr_output, sx - 5.0, sy - 5.0, 10.0, 10.0, 5.0, 1.5, ac);
			il_render_add_rounded_rect(pass, wlr_output, sx - 1.5, sy - 1.5, 3.0, 3.0, 1.5,
					il_wlr_col(server->config.theme.fg));
		}
	}

	/* Subtle crossfade veil when rotating output (manual or auto-rotate) */
	if (output->rot_fade > 0.005) {
		add_logical_rect(pass, wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
				il_wlr_col_a(server->config.theme.bg, (float)output->rot_fade));
	}

	g_render_clip = NULL;
	if (!server->input.stylus_in_proximity) {
		wlr_output_add_software_cursors_to_render_pass(wlr_output, pass, &frame_damage);
	}
	wlr_render_pass_submit(pass);
	il_screencast_on_output_frame(&server->screencast, output, state.buffer);
	wlr_output_state_set_damage(&state, &output->damage_ring.current);
	wlr_output_commit_state(wlr_output, &state);
	pixman_region32_fini(&frame_damage);
	wlr_output_state_finish(&state);
}
