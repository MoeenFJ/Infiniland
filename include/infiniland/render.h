#ifndef INFINILAND_RENDER_H
#define INFINILAND_RENDER_H

#include <stdbool.h>
#include <wlr/util/box.h>

struct il_output;
struct il_server;

enum il_hud_action {
	IL_HUD_NONE = 0,
	IL_HUD_LAUNCHER,
	IL_HUD_HOME,
	IL_HUD_LOCK_TOGGLE,
	IL_HUD_ROTATE,
	IL_HUD_OSK,
	IL_HUD_POWER,
};

/* Compute screen-space bounding box of the corner minimap HUD. */
struct wlr_box il_render_minimap_box(int vp_w, int vp_h);

/* Hit-test touch-friendly quick action buttons on the HUD. */
enum il_hud_action il_render_hud_hit_test(int vp_w, int vp_h, double sx, double sy);

/*
 * Map a screen point inside the minimap HUD to the corresponding world-space
 * coordinates so tapping/dragging on the minimap teleports the camera.
 */
bool il_render_minimap_to_world(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, double *out_wx, double *out_wy);

void il_render_output(struct il_output *output);

#endif
