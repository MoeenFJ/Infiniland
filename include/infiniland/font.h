#ifndef INFINILAND_FONT_H
#define INFINILAND_FONT_H

#include <wlr/render/pass.h>

struct wlr_output;

/*
 * Draw an ASCII string using a compact embedded 5x7 bitmap font via render pass
 * rectangles. Coordinates and pixel_size are in logical output pixels.
 */
void il_font_draw(struct wlr_render_pass *pass, struct wlr_output *output,
		const char *text, double lx, double ly, double px_size,
		double max_width, struct wlr_render_color color);

double il_font_measure_width(const char *text, double px_size);

#endif
