#include "infiniland/background.h"
#include "infiniland/canvas.h"
#include "infiniland/config.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"

#include <cairo/cairo.h>
#include <libdrm/drm_fourcc.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>

#define BG_PATTERN_PX 256
#define BG_CHUNK_PX 128
#define BG_CHUNK_CACHE_CAP 32
#define BG_CHUNKS_PER_FRAME 2

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct bg_chunk_entry {
	bool used;
	int style;
	int seed;
	int tier; /* 0 = 512 world units, 1 = 1024, 2 = 2048 */
	int cx;
	int cy;
	uint64_t last_use;
	struct wlr_texture *tex;
};

static struct wlr_renderer *g_renderer = NULL;
static struct wlr_texture *g_pattern_tex = NULL;
static int g_pattern_style = -1;
static struct il_color g_pattern_bg = {0};
static struct il_color g_pattern_grid = {0};
static struct il_color g_pattern_acc = {0};
static double g_pattern_strength = -1.0;

static struct bg_chunk_entry g_chunks[BG_CHUNK_CACHE_CAP];
static int g_chunk_style = -1;
static int g_chunk_seed = -1;
static struct il_color g_chunk_bg = {0};
static struct il_color g_chunk_grid = {0};
static struct il_color g_chunk_acc = {0};
static double g_chunk_strength = -1.0;
static uint64_t g_use_seq = 0;

static inline bool color_eq(struct il_color a, struct il_color b)
{
	return fabsf(a.r - b.r) < 0.004f &&
	       fabsf(a.g - b.g) < 0.004f &&
	       fabsf(a.b - b.b) < 0.004f;
}

static inline float clampf01(float v)
{
	if (v < 0.0f) return 0.0f;
	if (v > 1.0f) return 1.0f;
	return v;
}

static inline uint32_t hash2d(int32_t x, int32_t y, uint32_t seed)
{
	uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + seed * 1442695041u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return h ^ (h >> 16);
}

static inline double hash01(int32_t x, int32_t y, uint32_t seed)
{
	return (double)(hash2d(x, y, seed) & 0x00FFFFFFu) / (double)0x01000000u;
}

static inline double fade(double t)
{
	return t * t * (3.0 - 2.0 * t);
}

static double value_noise(double x, double y, uint32_t seed)
{
	int32_t ix = (int32_t)floor(x);
	int32_t iy = (int32_t)floor(y);
	double fx = fade(x - (double)ix);
	double fy = fade(y - (double)iy);

	double v00 = hash01(ix, iy, seed);
	double v10 = hash01(ix + 1, iy, seed);
	double v01 = hash01(ix, iy + 1, seed);
	double v11 = hash01(ix + 1, iy + 1, seed);

	double vx0 = v00 + (v10 - v00) * fx;
	double vx1 = v01 + (v11 - v01) * fx;
	return vx0 + (vx1 - vx0) * fy;
}

static double fbm(double x, double y, uint32_t seed, int octaves)
{
	double sum = 0.0;
	double amp = 0.5;
	double norm = 0.0;
	double freq = 1.0;
	for (int i = 0; i < octaves; i++) {
		sum += value_noise(x * freq, y * freq, seed + (uint32_t)i * 1013u) * amp;
		norm += amp;
		amp *= 0.5;
		freq *= 2.03;
	}
	return (norm > 0.0) ? (sum / norm) : 0.0;
}

static void free_pattern_tex(void)
{
	if (g_pattern_tex) {
		wlr_texture_destroy(g_pattern_tex);
		g_pattern_tex = NULL;
	}
	g_pattern_style = -1;
}

static void free_chunk_cache(void)
{
	for (size_t i = 0; i < BG_CHUNK_CACHE_CAP; i++) {
		if (g_chunks[i].tex) {
			wlr_texture_destroy(g_chunks[i].tex);
			g_chunks[i].tex = NULL;
		}
		g_chunks[i].used = false;
	}
	g_chunk_style = -1;
}

void il_background_init(struct wlr_renderer *renderer)
{
	g_renderer = renderer;
}

void il_background_fini(void)
{
	free_pattern_tex();
	free_chunk_cache();
	g_renderer = NULL;
}

void il_background_invalidate(void)
{
	free_pattern_tex();
	free_chunk_cache();
}

static struct wlr_texture *upload_cairo_surface(cairo_surface_t *surf)
{
	if (!g_renderer || !surf) {
		return NULL;
	}
	cairo_surface_flush(surf);
	int w = cairo_image_surface_get_width(surf);
	int h = cairo_image_surface_get_height(surf);
	int stride = cairo_image_surface_get_stride(surf);
	const unsigned char *data = cairo_image_surface_get_data(surf);
	return wlr_texture_from_pixels(g_renderer, DRM_FORMAT_ARGB8888,
			(uint32_t)stride, (uint32_t)w, (uint32_t)h, data);
}

static struct wlr_texture *build_pattern_tex(int style, const struct il_theme *th,
		double strength)
{
	const int S = BG_PATTERN_PX;
	float s = clampf01((float)strength);
	bool light = th->is_light;
	struct il_color bg = th->bg;
	struct il_color gr = th->grid;
	struct il_color ac = th->accent;

	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
	cairo_t *cr = cairo_create(surf);

	/* Start with opaque canvas background so tiled drawing needs no extra alpha blend */
	cairo_set_source_rgba(cr, bg.r, bg.g, bg.b, 1.0);
	cairo_paint(cr);

	if (style == IL_BG_PAPER) {
		/* Fine seamless organic paper grain + faint warm/cool fiber flecks */
		unsigned char *px = cairo_image_surface_get_data(surf);
		int stride = cairo_image_surface_get_stride(surf);
		float amp = (light ? 0.045f : 0.032f) * (0.35f + 0.85f * s);
		for (int y = 0; y < S; y++) {
			uint32_t *row = (uint32_t *)(px + y * stride);
			for (int x = 0; x < S; x++) {
				/* Period-S seamless speckle */
				float n = (float)(hash01(x & (S - 1), y & (S - 1), 9173u) - 0.5) * 2.0f;
				float d = n * amp;
				/* Faint horizontal laid-paper watermark lines every 16px */
				if ((y & 15) == 0) {
					d += (light ? -0.014f : 0.012f) * s;
				}
				unsigned int rr = (unsigned int)(clampf01(bg.r + d) * 255.0f + 0.5f);
				unsigned int gg = (unsigned int)(clampf01(bg.g + d * 0.96f) * 255.0f + 0.5f);
				unsigned int bb = (unsigned int)(clampf01(bg.b + d * 0.88f) * 255.0f + 0.5f);
				row[x] = (0xFFu << 24) | (rr << 16) | (gg << 8) | bb;
			}
		}
		cairo_surface_mark_dirty(surf);
		/* Subtle fiber strokes wrapped seamlessly */
		cairo_set_line_width(cr, 0.8);
		double falpha = (light ? 0.055 : 0.045) * s;
		for (int i = 0; i < 42; i++) {
			double x = hash01(i, 1, 551u) * S;
			double y = hash01(i, 2, 551u) * S;
			double ang = hash01(i, 3, 551u) * M_PI;
			double len = 5.0 + hash01(i, 4, 551u) * 14.0;
			cairo_set_source_rgba(cr, gr.r, gr.g, gr.b, falpha);
			for (int ox = -1; ox <= 1; ox++) {
				cairo_move_to(cr, x + ox * S, y);
				cairo_line_to(cr, x + ox * S + cos(ang) * len, y + sin(ang) * len);
			}
			cairo_stroke(cr);
		}
	} else if (style == IL_BG_DOT_MATRIX) {
		double step = 32.0;
		double alpha = (light ? 0.42 : 0.45) * (0.25 + 0.75 * s);
		cairo_set_source_rgba(cr, gr.r, gr.g, gr.b, alpha);
		for (double y = 16.0; y < S; y += step) {
			for (double x = 16.0; x < S; x += step) {
				cairo_arc(cr, x, y, 1.5, 0.0, 2.0 * M_PI);
				cairo_fill(cr);
			}
		}
	} else if (style == IL_BG_BLUEPRINT) {
		double minor_a = (light ? 0.22 : 0.24) * s;
		double major_a = (light ? 0.42 : 0.44) * s;
		cairo_set_line_width(cr, 1.0);
		cairo_set_source_rgba(cr, gr.r, gr.g, gr.b, minor_a);
		for (int i = 0; i < S; i += 32) {
			cairo_move_to(cr, i + 0.5, 0.0);
			cairo_line_to(cr, i + 0.5, S);
			cairo_move_to(cr, 0.0, i + 0.5);
			cairo_line_to(cr, S, i + 0.5);
		}
		cairo_stroke(cr);
		cairo_set_source_rgba(cr, gr.r * 0.65f + ac.r * 0.35f,
				gr.g * 0.65f + ac.g * 0.35f,
				gr.b * 0.65f + ac.b * 0.35f, major_a);
		for (int i = 0; i < S; i += 128) {
			cairo_move_to(cr, i + 0.5, 0.0);
			cairo_line_to(cr, i + 0.5, S);
			cairo_move_to(cr, 0.0, i + 0.5);
			cairo_line_to(cr, S, i + 0.5);
		}
		cairo_stroke(cr);
		/* Registration ticks at major intersections */
		cairo_set_source_rgba(cr, ac.r, ac.g, ac.b, 0.36 * s);
		for (int y = 0; y < S; y += 128) {
			for (int x = 0; x < S; x += 128) {
				cairo_move_to(cr, x - 5.0, y + 0.5);
				cairo_line_to(cr, x + 6.0, y + 0.5);
				cairo_move_to(cr, x + 0.5, y - 5.0);
				cairo_line_to(cr, x + 0.5, y + 6.0);
			}
		}
		cairo_stroke(cr);
	} else if (style == IL_BG_ISOMETRIC) {
		cairo_set_line_width(cr, 1.0);
		cairo_set_source_rgba(cr, gr.r, gr.g, gr.b, (light ? 0.34 : 0.36) * s);
		const double step = 32.0;
		for (int i = -S; i <= S * 2; i += (int)step) {
			cairo_move_to(cr, i, 0.0);
			cairo_line_to(cr, i + S * 0.5, S);
			cairo_move_to(cr, i, 0.0);
			cairo_line_to(cr, i - S * 0.5, S);
		}
		for (double y = 0.0; y < S; y += step) {
			cairo_move_to(cr, 0.0, y + 0.5);
			cairo_line_to(cr, S, y + 0.5);
		}
		cairo_stroke(cr);
	} else if (style == IL_BG_SEIGAIHA) {
		/* Seamless Japanese wave arcs */
		const double R = 32.0;
		double alpha = (light ? 0.28 : 0.30) * s;
		cairo_set_line_width(cr, 1.15);
		for (int row = -1; row <= (int)(S / (R * 0.5)) + 1; row++) {
			double cy = (double)row * (R * 0.5);
			double xoff = (row & 1) ? R : 0.0;
			for (int col = -1; col <= (int)(S / (R * 2.0)) + 1; col++) {
				double cx = (double)col * (R * 2.0) + xoff;
				cairo_set_source_rgba(cr, bg.r, bg.g, bg.b, 1.0);
				cairo_arc(cr, cx, cy, R, M_PI, 2.0 * M_PI);
				cairo_fill(cr);
				for (int ring = 1; ring <= 3; ring++) {
					double rr = R * ((double)ring / 3.0);
					cairo_set_source_rgba(cr, gr.r, gr.g, gr.b, alpha);
					cairo_arc(cr, cx, cy, rr, M_PI, 2.0 * M_PI);
					cairo_stroke(cr);
				}
			}
		}
	} else if (style == IL_BG_CROSSHATCH) {
		cairo_set_line_width(cr, 1.0);
		double alpha = (light ? 0.18 : 0.22) * s;
		cairo_set_source_rgba(cr, gr.r, gr.g, gr.b, alpha);
		for (int i = -S; i <= S * 2; i += 16) {
			cairo_move_to(cr, i, 0.0);
			cairo_line_to(cr, i + S, S);
			cairo_move_to(cr, i, 0.0);
			cairo_line_to(cr, i - S, S);
		}
		cairo_stroke(cr);
	}

	struct wlr_texture *tex = upload_cairo_surface(surf);
	cairo_destroy(cr);
	cairo_surface_destroy(surf);
	return tex;
}

static void write_px(uint32_t *row, int x, float r, float g, float b)
{
	unsigned int rr = (unsigned int)(clampf01(r) * 255.0f + 0.5f);
	unsigned int gg = (unsigned int)(clampf01(g) * 255.0f + 0.5f);
	unsigned int bb = (unsigned int)(clampf01(b) * 255.0f + 0.5f);
	row[x] = (0xFFu << 24) | (rr << 16) | (gg << 8) | bb;
}

static struct wlr_texture *build_chunk_tex(int style, int seed, int tier,
		int cx, int cy, const struct il_theme *th, double strength)
{
	const int S = BG_CHUNK_PX;
	float s = clampf01((float)strength);
	bool light = th->is_light;
	struct il_color bg = th->bg;
	struct il_color gr = th->grid;
	struct il_color ac = th->accent;
	double world_span = 512.0 * (double)(1 << tier);
	double wx0 = (double)cx * world_span;
	double wy0 = (double)cy * world_span;
	uint32_t useed = (uint32_t)(seed * 2654435761u);

	cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
	unsigned char *px = cairo_image_surface_get_data(surf);
	int stride = cairo_image_surface_get_stride(surf);

	if (style == IL_BG_TOPO) {
		const double freq = 1.0 / 680.0;
		for (int y = 0; y < S; y++) {
			uint32_t *row = (uint32_t *)(px + y * stride);
			double wy = wy0 + ((double)y / (double)S) * world_span;
			for (int x = 0; x < S; x++) {
				double wx = wx0 + ((double)x / (double)S) * world_span;
				double h = fbm(wx * freq, wy * freq, useed, 4);
				/* Subtle elevation bands + crisp contour lines */
				double scaled = h * 10.0;
				double frac = scaled - floor(scaled);
				int band = (int)floor(scaled);
				float tint = ((band & 1) ? 0.025f : -0.015f) * s;
				float r = bg.r + tint;
				float g = bg.g + tint;
				float b = bg.b + tint;
				double dist = fabs(frac - 0.5);
				double edge = 0.075 + 0.025 * tier;
				if (dist > 0.5 - edge) {
					bool major = ((band % 5) == 0);
					float line_t = (major ? 0.55f : 0.30f) * s;
					struct il_color lc = major ? ac : gr;
					r += (lc.r - r) * line_t;
					g += (lc.g - g) * line_t;
					b += (lc.b - b) * line_t;
				}
				write_px(row, x, r, g, b);
			}
		}
		cairo_surface_mark_dirty(surf);
	} else if (style == IL_BG_DUNES) {
		/* Calm layered architectural hills with subtle regional hue shift */
		const double freq = 1.0 / 900.0;
		for (int y = 0; y < S; y++) {
			uint32_t *row = (uint32_t *)(px + y * stride);
			double wy = wy0 + ((double)y / (double)S) * world_span;
			for (int x = 0; x < S; x++) {
				double wx = wx0 + ((double)x / (double)S) * world_span;
				double h = fbm(wx * freq, wy * freq, useed + 77u, 3);
				double region = value_noise(wx / 2200.0, wy / 2200.0, useed + 313u);
				double band = floor(h * 6.0) / 6.0;
				float mix_acc = (float)(band * 0.24 * s);
				float shade = (float)((region - 0.5) * 0.08 * s);
				float r = bg.r + (ac.r - bg.r) * mix_acc + shade;
				float g = bg.g + (ac.g - bg.g) * mix_acc + shade * 0.6f;
				float b = bg.b + (ac.b - bg.b) * mix_acc - shade * 0.5f;
				write_px(row, x, r, g, b);
			}
		}
		cairo_surface_mark_dirty(surf);
	} else if (style == IL_BG_TERRAIN) {
		/* Muted Minecraft-style biome chunks (32x32 pixel cells per chunk!) */
		const int grid = 32;
		const double freq = 1.0 / 1200.0;
		const float blend = clampf01(0.16f + 0.34f * s);
		for (int gy = 0; gy < grid; gy++) {
			double wy = wy0 + ((double)gy + 0.5) * (world_span / (double)grid);
			for (int gx = 0; gx < grid; gx++) {
				double wx = wx0 + ((double)gx + 0.5) * (world_span / (double)grid);
				double elev = fbm(wx * freq, wy * freq, useed + 19u, 4);
				double moist = fbm(wx * freq * 0.85, wy * freq * 0.85, useed + 521u, 3);

				float br, bgc, bb;
				if (elev < 0.36) { /* deep water */
					br = 0.14f; bgc = 0.30f; bb = 0.52f;
				} else if (elev < 0.43) { /* shallows */
					br = 0.22f; bgc = 0.46f; bb = 0.66f;
				} else if (elev < 0.47) { /* sand */
					br = 0.78f; bgc = 0.72f; bb = 0.50f;
				} else if (elev < 0.66) { /* plains / forest */
					if (moist > 0.54) {
						br = 0.22f; bgc = 0.44f; bb = 0.25f;
					} else {
						br = 0.38f; bgc = 0.58f; bb = 0.30f;
					}
				} else if (elev < 0.77) { /* highlands / stone */
					br = 0.48f; bgc = 0.49f; bb = 0.46f;
				} else { /* snow peaks */
					br = 0.88f; bgc = 0.90f; bb = 0.94f;
				}
				/* Subtle per-tile pixel variance for retro map charm */
				float jit = (float)(hash01((int32_t)(wx / 16.0), (int32_t)(wy / 16.0), useed) - 0.5) * 0.04f;
				float fr = bg.r + (br + jit - bg.r) * blend;
				float fg = bg.g + (bgc + jit - bg.g) * blend;
				float fb = bg.b + (bb + jit - bg.b) * blend;

				int py0 = gy * (S / grid);
				int px0 = gx * (S / grid);
				for (int dy = 0; dy < S / grid; dy++) {
					uint32_t *row = (uint32_t *)(px + (py0 + dy) * stride);
					for (int dx = 0; dx < S / grid; dx++) {
						write_px(row, px0 + dx, fr, fg, fb);
					}
				}
			}
		}
		cairo_surface_mark_dirty(surf);
	} else if (style == IL_BG_STARFIELD) {
		cairo_t *cr = cairo_create(surf);
		cairo_set_source_rgba(cr, bg.r, bg.g, bg.b, 1.0);
		cairo_paint(cr);

		/* Faint nebula cloud glow tied to world coordinates */
		double neb = fbm((wx0 + world_span * 0.5) / 1400.0,
				(wy0 + world_span * 0.5) / 1400.0, useed + 41u, 3);
		if (neb > 0.44) {
			double a = (neb - 0.44) * 0.30 * s;
			cairo_pattern_t *rad = cairo_pattern_create_radial(
					S * 0.5, S * 0.5, 4.0, S * 0.5, S * 0.5, S * 0.65);
			cairo_pattern_add_color_stop_rgba(rad, 0.0, ac.r, ac.g, ac.b, a);
			cairo_pattern_add_color_stop_rgba(rad, 1.0, bg.r, bg.g, bg.b, 0.0);
			cairo_set_source(cr, rad);
			cairo_paint(cr);
			cairo_pattern_destroy(rad);
		}

		/* Deterministic stars + subtle constellation links inside chunk */
		double sx[10], sy[10];
		int bright = 0;
		for (int i = 0; i < 18; i++) {
			uint32_t h = hash2d(cx * 31 + i, cy * 17 - i, useed + 7u);
			double x = (double)(h & 0xFF) / 255.0 * (double)(S - 8) + 4.0;
			double y = (double)((h >> 8) & 0xFF) / 255.0 * (double)(S - 8) + 4.0;
			double mag = (double)((h >> 16) & 0xFF) / 255.0;
			float sr = light ? (gr.r * 0.6f) : (0.78f + 0.22f * ac.r);
			float sg = light ? (gr.g * 0.6f) : (0.82f + 0.18f * ac.g);
			float sb = light ? (gr.b * 0.6f) : (0.90f + 0.10f * ac.b);
			double r = (mag > 0.82) ? 1.8 : 1.0;
			double alpha = (0.28 + 0.65 * mag) * s;
			cairo_set_source_rgba(cr, sr, sg, sb, alpha);
			cairo_arc(cr, x, y, r, 0.0, 2.0 * M_PI);
			cairo_fill(cr);
			if (mag > 0.72 && bright < 10) {
				sx[bright] = x;
				sy[bright] = y;
				bright++;
			}
		}
		if (bright >= 2) {
			cairo_set_line_width(cr, 0.75);
			cairo_set_source_rgba(cr, ac.r, ac.g, ac.b, (light ? 0.16 : 0.20) * s);
			for (int i = 1; i < bright; i++) {
				if (hypot(sx[i] - sx[i - 1], sy[i] - sy[i - 1]) < 68.0) {
					cairo_move_to(cr, sx[i - 1], sy[i - 1]);
					cairo_line_to(cr, sx[i], sy[i]);
				}
			}
			cairo_stroke(cr);
		}
		cairo_destroy(cr);
	}

	struct wlr_texture *tex = upload_cairo_surface(surf);
	cairo_surface_destroy(surf);
	return tex;
}

static struct bg_chunk_entry *lookup_chunk(int style, int seed, int tier, int cx, int cy)
{
	for (size_t i = 0; i < BG_CHUNK_CACHE_CAP; i++) {
		struct bg_chunk_entry *e = &g_chunks[i];
		if (e->used && e->style == style && e->seed == seed &&
		    e->tier == tier && e->cx == cx && e->cy == cy) {
			e->last_use = ++g_use_seq;
			return e;
		}
	}
	return NULL;
}

static struct bg_chunk_entry *alloc_chunk_slot(void)
{
	size_t free_idx = BG_CHUNK_CACHE_CAP;
	size_t lru_idx = 0;
	uint64_t lru_seq = UINT64_MAX;
	for (size_t i = 0; i < BG_CHUNK_CACHE_CAP; i++) {
		if (!g_chunks[i].used) {
			free_idx = i;
			break;
		}
		if (g_chunks[i].last_use < lru_seq) {
			lru_seq = g_chunks[i].last_use;
			lru_idx = i;
		}
	}
	size_t idx = (free_idx < BG_CHUNK_CACHE_CAP) ? free_idx : lru_idx;
	struct bg_chunk_entry *slot = &g_chunks[idx];
	if (slot->tex) {
		wlr_texture_destroy(slot->tex);
		slot->tex = NULL;
	}
	slot->used = false;
	return slot;
}

bool il_background_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	const struct il_config *cfg = &server->config;
	const struct il_theme *th = &cfg->theme;
	const struct il_canvas *canvas = &server->canvas;
	int style = cfg->bg_style;

	if (!g_renderer || style <= IL_BG_SOLID || style >= IL_BG_STYLE_COUNT) {
		return false;
	}

	/* ---- Category 1: Seamless repeating pattern ---- */
	if (style >= IL_BG_PAPER && style <= IL_BG_CROSSHATCH) {
		if (!g_pattern_tex || g_pattern_style != style ||
		    !color_eq(g_pattern_bg, th->bg) ||
		    !color_eq(g_pattern_grid, th->grid) ||
		    !color_eq(g_pattern_acc, th->accent) ||
		    fabs(g_pattern_strength - cfg->bg_strength) > 0.01) {
			free_pattern_tex();
			g_pattern_tex = build_pattern_tex(style, th, cfg->bg_strength);
			g_pattern_style = style;
			g_pattern_bg = th->bg;
			g_pattern_grid = th->grid;
			g_pattern_acc = th->accent;
			g_pattern_strength = cfg->bg_strength;
		}
		if (!g_pattern_tex) {
			return false;
		}
		/* Subtle 0.45x parallax keeps paper/patterns grounded while preventing swim/shimmer */
		double off_x = fmod(canvas->cam_x * 0.45, (double)BG_PATTERN_PX);
		double off_y = fmod(canvas->cam_y * 0.45, (double)BG_PATTERN_PX);
		if (off_x < 0.0) off_x += (double)BG_PATTERN_PX;
		if (off_y < 0.0) off_y += (double)BG_PATTERN_PX;

		for (double sy = -off_y; sy < (double)vp_h; sy += (double)BG_PATTERN_PX) {
			for (double sx = -off_x; sx < (double)vp_w; sx += (double)BG_PATTERN_PX) {
				struct wlr_box dst = il_render_to_buffer_box(
						output->wlr_output, sx, sy,
						(double)BG_PATTERN_PX, (double)BG_PATTERN_PX);
				wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
					.texture = g_pattern_tex,
					.src_box = { 0, 0, BG_PATTERN_PX, BG_PATTERN_PX },
					.dst_box = dst,
					.clip = il_render_current_clip(),
					.transform = output->wlr_output->transform,
					.filter_mode = WLR_SCALE_FILTER_NEAREST,
				});
			}
		}
		return false;
	}

	/* ---- Category 2: Procedural infinite world-space chunks ---- */
	if (g_chunk_style != style || g_chunk_seed != cfg->bg_seed ||
	    !color_eq(g_chunk_bg, th->bg) ||
	    !color_eq(g_chunk_grid, th->grid) ||
	    !color_eq(g_chunk_acc, th->accent) ||
	    fabs(g_chunk_strength - cfg->bg_strength) > 0.01) {
		free_chunk_cache();
		g_chunk_style = style;
		g_chunk_seed = cfg->bg_seed;
		g_chunk_bg = th->bg;
		g_chunk_grid = th->grid;
		g_chunk_acc = th->accent;
		g_chunk_strength = cfg->bg_strength;
	}

	/* Adaptive chunk world-size tier keeps chunk count bounded even zoomed way out */
	int tier = 0;
	if (canvas->zoom < 0.28) tier = 2;
	else if (canvas->zoom < 0.56) tier = 1;
	double world_span = 512.0 * (double)(1 << tier);

	double wl, wt, wr, wb;
	il_canvas_screen_to_world(canvas, vp_w, vp_h, 0.0, 0.0, &wl, &wt);
	il_canvas_screen_to_world(canvas, vp_w, vp_h, (double)vp_w, (double)vp_h, &wr, &wb);

	int cx0 = (int)floor(wl / world_span);
	int cy0 = (int)floor(wt / world_span);
	int cx1 = (int)floor(wr / world_span);
	int cy1 = (int)floor(wb / world_span);

	int built = 0;
	bool pending = false;
	enum wlr_scale_filter_mode filt = (style == IL_BG_TERRAIN)
		? WLR_SCALE_FILTER_NEAREST
		: WLR_SCALE_FILTER_BILINEAR;

	for (int cy = cy0; cy <= cy1; cy++) {
		for (int cx = cx0; cx <= cx1; cx++) {
			struct bg_chunk_entry *e = lookup_chunk(style, cfg->bg_seed, tier, cx, cy);
			if (!e) {
				if (built >= BG_CHUNKS_PER_FRAME) {
					pending = true;
					continue;
				}
				e = alloc_chunk_slot();
				e->tex = build_chunk_tex(style, cfg->bg_seed, tier, cx, cy, th, cfg->bg_strength);
				if (!e->tex) {
					continue;
				}
				e->used = true;
				e->style = style;
				e->seed = cfg->bg_seed;
				e->tier = tier;
				e->cx = cx;
				e->cy = cy;
				e->last_use = ++g_use_seq;
				built++;
			}
			double sx, sy;
			il_canvas_world_to_screen(canvas, vp_w, vp_h,
					(double)cx * world_span, (double)cy * world_span, &sx, &sy);
			double sw = world_span * canvas->zoom;
			double sh = world_span * canvas->zoom;
			/* Tiny +0.5px overlap prevents hairline seams under fractional scale */
			struct wlr_box dst = il_render_to_buffer_box(
					output->wlr_output, sx, sy, sw + 0.5, sh + 0.5);
			wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
				.texture = e->tex,
				.src_box = { 0, 0, BG_CHUNK_PX, BG_CHUNK_PX },
				.dst_box = dst,
				.clip = il_render_current_clip(),
				.transform = output->wlr_output->transform,
				.filter_mode = filt,
			});
		}
	}
	return pending;
}
