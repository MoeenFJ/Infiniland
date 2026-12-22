#ifndef INFINILAND_FONT_H
#define INFINILAND_FONT_H

#include <wlr/render/pass.h>

struct wlr_output;
struct wlr_renderer;

void il_font_init(struct wlr_renderer *renderer);
void il_font_fini(void);

/* Configure base UI font family (Fontconfig fallback handles Persian/Japanese/CJK). */
void il_font_set_family(const char *family);
const char *il_font_get_family(void);
void il_font_set_size_scale(double scale);
double il_font_get_size_scale(void);
void il_font_clear_cache(void);

/*
 * Draw a UTF-8 string using PangoCairo + HarfBuzz shaping with Fontconfig
 * fallback (supports Latin, Persian/Arabic RTL, Japanese/CJK, symbols).
 * Coordinates and px_size are in logical output pixels.
 */
void il_font_draw(struct wlr_render_pass *pass, struct wlr_output *output,
		const char *text, double lx, double ly, double px_size,
		double max_width, struct wlr_render_color color);

/* Convenience variant for bold/medium labels. */
void il_font_draw_bold(struct wlr_render_pass *pass, struct wlr_output *output,
		const char *text, double lx, double ly, double px_size,
		double max_width, struct wlr_render_color color);

double il_font_measure_width(const char *text, double px_size);
double il_font_measure_width_bold(const char *text, double px_size);
double il_font_line_height(double px_size);

#endif
