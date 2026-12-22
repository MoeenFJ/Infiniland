#ifndef INFINILAND_BACKGROUND_H
#define INFINILAND_BACKGROUND_H

#include <stdbool.h>
#include <wlr/render/pass.h>

enum il_bg_style {
	IL_BG_SOLID = 0,
	/* Repeating seamless patterns (single cached 256x256 tile) */
	IL_BG_PAPER = 1,
	IL_BG_DOT_MATRIX = 2,
	IL_BG_BLUEPRINT = 3,
	IL_BG_ISOMETRIC = 4,
	IL_BG_SEIGAIHA = 5,
	IL_BG_CROSSHATCH = 6,
	/* Procedural infinite world-space chunks (LRU cache + lazy budget) */
	IL_BG_TOPO = 7,
	IL_BG_STARFIELD = 8,
	IL_BG_DUNES = 9,
	IL_BG_TERRAIN = 10,
	IL_BG_STYLE_COUNT,
};

struct il_output;
struct il_server;
struct wlr_renderer;

void il_background_init(struct wlr_renderer *renderer);
void il_background_fini(void);
void il_background_invalidate(void);

/*
 * Render active pattern or procedural chunk background behind the canvas grid.
 * Returns true if more lazy procedural chunks still need to be generated on
 * upcoming frames.
 */
bool il_background_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
