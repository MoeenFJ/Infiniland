#include "infiniland/font.h"
#include "infiniland/render.h"

#include <cairo/cairo.h>
#include <libdrm/drm_fourcc.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

#define FONT_CACHE_CAP 256
#define FONT_DEFAULT_FAMILY "Sans"
#define FONT_PX_FACTOR 8.2

struct font_cache_entry {
	bool used;
	char *text;
	int size_q;      /* px_size * 4 */
	int max_w_q;     /* quantized max_width (0 = unlimited) */
	int scale_q;     /* output scale * 4 */
	bool bold;
	uint8_t r, g, b, a;
	int buf_w, buf_h;
	double log_w, log_h;
	uint64_t last_use;
	struct wlr_texture *tex;
};

static struct wlr_renderer *g_renderer = NULL;
static char g_font_family[128] = FONT_DEFAULT_FAMILY;
static double g_font_scale = 1.0;
static struct font_cache_entry g_cache[FONT_CACHE_CAP];
static uint64_t g_use_seq = 0;

/* Scratch context for measuring without allocating a real surface each time. */
static cairo_surface_t *g_measure_surf = NULL;
static cairo_t *g_measure_cr = NULL;

static void ensure_measure_ctx(void)
{
	if (!g_measure_surf) {
		g_measure_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
		g_measure_cr = cairo_create(g_measure_surf);
	}
}

void il_font_clear_cache(void)
{
	for (size_t i = 0; i < FONT_CACHE_CAP; i++) {
		if (g_cache[i].tex) {
			wlr_texture_destroy(g_cache[i].tex);
			g_cache[i].tex = NULL;
		}
		free(g_cache[i].text);
		g_cache[i].text = NULL;
		g_cache[i].used = false;
	}
}

void il_font_init(struct wlr_renderer *renderer)
{
	g_renderer = renderer;
	ensure_measure_ctx();
}

void il_font_fini(void)
{
	il_font_clear_cache();
	if (g_measure_cr) {
		cairo_destroy(g_measure_cr);
		g_measure_cr = NULL;
	}
	if (g_measure_surf) {
		cairo_surface_destroy(g_measure_surf);
		g_measure_surf = NULL;
	}
	g_renderer = NULL;
}

void il_font_set_family(const char *family)
{
	const char *f = (family && family[0]) ? family : FONT_DEFAULT_FAMILY;
	if (strcmp(g_font_family, f) != 0) {
		snprintf(g_font_family, sizeof(g_font_family), "%s", f);
		il_font_clear_cache();
	}
}

const char *il_font_get_family(void)
{
	return g_font_family;
}

void il_font_set_size_scale(double scale)
{
	if (scale < 0.6) scale = 0.6;
	if (scale > 2.2) scale = 2.2;
	if (fabs(g_font_scale - scale) > 0.01) {
		g_font_scale = scale;
		il_font_clear_cache();
	}
}

double il_font_get_size_scale(void)
{
	return g_font_scale;
}

static PangoFontDescription *make_font_desc(double px_size, bool bold)
{
	double target_px = px_size * FONT_PX_FACTOR * g_font_scale;
	if (target_px < 4.0) target_px = 4.0;
	if (target_px > 96.0) target_px = 96.0;

	PangoFontDescription *desc = pango_font_description_new();
	pango_font_description_set_family(desc, g_font_family);
	pango_font_description_set_weight(desc, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
	pango_font_description_set_absolute_size(desc, target_px * PANGO_SCALE);
	return desc;
}

static double measure_width_impl(const char *text, double px_size, bool bold)
{
	if (!text || text[0] == '\0' || px_size <= 0.2) {
		return 0.0;
	}
	ensure_measure_ctx();
	if (!g_measure_cr) {
		return (double)strlen(text) * 6.0 * px_size;
	}

	int size_q = (int)llround(px_size * 4.0);
	if (size_q < 2) size_q = 2;
	double q_px_size = (double)size_q * 0.25;

	PangoLayout *layout = pango_cairo_create_layout(g_measure_cr);
	PangoFontDescription *desc = make_font_desc(q_px_size, bold);
	pango_layout_set_font_description(layout, desc);
	pango_layout_set_auto_dir(layout, TRUE);
	pango_layout_set_single_paragraph_mode(layout, TRUE);
	pango_layout_set_text(layout, text, -1);

	int w = 0, h = 0;
	pango_layout_get_pixel_size(layout, &w, &h);
	pango_font_description_free(desc);
	g_object_unref(layout);
	return (double)w;
}

double il_font_measure_width(const char *text, double px_size)
{
	return measure_width_impl(text, px_size, false);
}

double il_font_measure_width_bold(const char *text, double px_size)
{
	return measure_width_impl(text, px_size, true);
}

double il_font_line_height(double px_size)
{
	if (px_size <= 0.2) {
		return 0.0;
	}
	return px_size * FONT_PX_FACTOR * g_font_scale * 1.25;
}

static uint8_t f_to_u8(float v)
{
	if (v < 0.0f) v = 0.0f;
	if (v > 1.0f) v = 1.0f;
	return (uint8_t)lroundf(v * 255.0f);
}

static struct font_cache_entry *find_or_evict(const char *text, int size_q,
		int max_w_q, int scale_q, bool bold,
		uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool *out_hit)
{
	size_t free_idx = FONT_CACHE_CAP;
	size_t lru_idx = 0;
	uint64_t lru_seq = UINT64_MAX;

	for (size_t i = 0; i < FONT_CACHE_CAP; i++) {
		struct font_cache_entry *e = &g_cache[i];
		if (!e->used) {
			if (free_idx == FONT_CACHE_CAP) {
				free_idx = i;
			}
			continue;
		}
		if (e->size_q == size_q && e->max_w_q == max_w_q &&
		    e->scale_q == scale_q && e->bold == bold &&
		    e->r == r && e->g == g && e->b == b && e->a == a &&
		    e->text && strcmp(e->text, text) == 0) {
			e->last_use = ++g_use_seq;
			*out_hit = true;
			return e;
		}
		if (e->last_use < lru_seq) {
			lru_seq = e->last_use;
			lru_idx = i;
		}
	}

	*out_hit = false;
	size_t idx = (free_idx < FONT_CACHE_CAP) ? free_idx : lru_idx;
	struct font_cache_entry *slot = &g_cache[idx];
	if (slot->tex) {
		wlr_texture_destroy(slot->tex);
		slot->tex = NULL;
	}
	free(slot->text);
	memset(slot, 0, sizeof(*slot));
	return slot;
}

static void draw_internal(struct wlr_render_pass *pass, struct wlr_output *output,
		const char *text, double lx, double ly, double px_size,
		double max_width, bool bold, struct wlr_render_color color)
{
	if (!pass || !output || !g_renderer || !text || text[0] == '\0' || px_size <= 0.25) {
		return;
	}

	double eff_scale = (output->scale > 0.1f) ? (double)output->scale : 1.0;
	if (eff_scale > 3.0) eff_scale = 3.0;

	/* Quantize zoom/size/max_width so smooth zooming doesn't thrash texture cache. */
	int size_q = (int)llround(px_size * 4.0);
	if (size_q < 2) size_q = 2;
	double q_px_size = (double)size_q * 0.25;

	int scale_q = (int)llround(eff_scale * 4.0);
	double q_scale = (double)scale_q * 0.25;

	int max_w_q = 0;
	if (max_width > 0.0) {
		max_w_q = (int)ceil(max_width / 8.0) * 8;
		if (max_w_q < 8) max_w_q = 8;
	}

	uint8_t r8 = f_to_u8(color.r);
	uint8_t g8 = f_to_u8(color.g);
	uint8_t b8 = f_to_u8(color.b);
	uint8_t a8 = f_to_u8(color.a);

	bool hit = false;
	struct font_cache_entry *e = find_or_evict(
			text, size_q, max_w_q, scale_q, bold, r8, g8, b8, a8, &hit);

	if (!hit) {
		ensure_measure_ctx();
		PangoLayout *layout = pango_cairo_create_layout(g_measure_cr);
		PangoFontDescription *desc = make_font_desc(q_px_size, bold);
		pango_layout_set_font_description(layout, desc);
		pango_layout_set_auto_dir(layout, TRUE);
		pango_layout_set_single_paragraph_mode(layout, TRUE);
		if (max_w_q > 0) {
			pango_layout_set_width(layout, (int)llround((double)max_w_q * PANGO_SCALE));
			pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
		}
		pango_layout_set_text(layout, text, -1);

		int lw_px = 0, lh_px = 0;
		PangoRectangle ink_rect = {0}, log_rect = {0};
		pango_layout_get_pixel_extents(layout, &ink_rect, &log_rect);
		lw_px = log_rect.width;
		lh_px = log_rect.height;
		pango_font_description_free(desc);

		if (lw_px <= 0 || lh_px <= 0) {
			g_object_unref(layout);
			return;
		}
		/* Add tiny padding for antialiasing/descenders/combining diacritics (Persian/CJK). */
		int pad = 2;
		int bw = (int)ceil(((double)lw_px + pad * 2) * q_scale);
		int bh = (int)ceil(((double)lh_px + pad * 2) * q_scale);
		if (bw > 4096) bw = 4096;
		if (bh > 512) bh = 512;

		cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, bw, bh);
		cairo_t *cr = cairo_create(surf);
		cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
		cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

		cairo_scale(cr, q_scale, q_scale);
		/* Compensate for logical rect X/Y so strong-RTL text (e.g. Persian) isn't clipped! */
		cairo_move_to(cr, (double)pad - (double)log_rect.x, (double)pad - (double)log_rect.y);
		cairo_set_source_rgba(cr,
				(double)r8 / 255.0,
				(double)g8 / 255.0,
				(double)b8 / 255.0,
				(double)a8 / 255.0);
		pango_cairo_update_layout(cr, layout);
		pango_cairo_show_layout(cr, layout);
		cairo_surface_flush(surf);

		const unsigned char *data = cairo_image_surface_get_data(surf);
		int stride = cairo_image_surface_get_stride(surf);
		struct wlr_texture *tex = wlr_texture_from_pixels(
				g_renderer, DRM_FORMAT_ARGB8888, (uint32_t)stride,
				(uint32_t)bw, (uint32_t)bh, data);

		cairo_destroy(cr);
		cairo_surface_destroy(surf);
		g_object_unref(layout);

		if (!tex) {
			return;
		}

		e->used = true;
		e->text = strdup(text);
		e->size_q = size_q;
		e->max_w_q = max_w_q;
		e->scale_q = scale_q;
		e->bold = bold;
		e->r = r8; e->g = g8; e->b = b8; e->a = a8;
		e->buf_w = bw;
		e->buf_h = bh;
		e->log_w = (double)bw / q_scale;
		e->log_h = (double)bh / q_scale;
		e->last_use = ++g_use_seq;
		e->tex = tex;
	}

	if (!e->tex) {
		return;
	}

	/* Compensate for exact 2px padding so glyphs align vertically as callers expect. */
	double dx = lx - 2.0;
	double dy = ly - 2.0;
	struct wlr_box dst = il_render_to_buffer_box(output, dx, dy, e->log_w, e->log_h);
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = e->tex,
		.src_box = { .x = 0, .y = 0, .width = e->buf_w, .height = e->buf_h },
		.dst_box = dst,
		.clip = il_render_current_clip(),
		.transform = output->transform,
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
	});
}

void il_font_draw(struct wlr_render_pass *pass, struct wlr_output *output,
		const char *text, double lx, double ly, double px_size,
		double max_width, struct wlr_render_color color)
{
	draw_internal(pass, output, text, lx, ly, px_size, max_width, false, color);
}

void il_font_draw_bold(struct wlr_render_pass *pass, struct wlr_output *output,
		const char *text, double lx, double ly, double px_size,
		double max_width, struct wlr_render_color color)
{
	draw_internal(pass, output, text, lx, ly, px_size, max_width, true, color);
}
