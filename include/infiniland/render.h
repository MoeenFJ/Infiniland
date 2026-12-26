#ifndef INFINILAND_RENDER_H
#define INFINILAND_RENDER_H

#include <pixman.h>
#include <stdbool.h>
#include <wlr/render/pass.h>
#include <wlr/util/box.h>

#include "infiniland/config.h"

struct il_output;
struct il_server;
struct wlr_output;

static inline struct wlr_render_color il_wlr_col(struct il_color c)
{
	return (struct wlr_render_color){c.r, c.g, c.b, c.a};
}

static inline struct wlr_render_color il_wlr_col_a(struct il_color c, float a)
{
	return (struct wlr_render_color){c.r, c.g, c.b, c.a * a};
}

enum il_hud_action {
	IL_HUD_NONE = 0,
	IL_HUD_LAUNCHER,
	IL_HUD_HOME,
	IL_HUD_LOCK_TOGGLE,
	IL_HUD_ROTATE,
	IL_HUD_OSK,
	IL_HUD_INK,
	IL_HUD_POWER,
};

enum il_hud_control {
	IL_CTRL_NONE = 0,
	IL_CTRL_MUTE,
	IL_CTRL_VOLUME,
	IL_CTRL_BRIGHTNESS,
	IL_CTRL_MIXER,
};

/* Active frame damage clip region during il_render_output (NULL outside frame). */
const pixman_region32_t *il_render_current_clip(void);

/* Push a temporary logical-space clip intersected with active frame damage. */
const pixman_region32_t *il_render_push_clip(struct wlr_output *output,
		pixman_region32_t *storage, double lx, double ly, double lw, double lh);
void il_render_pop_clip(pixman_region32_t *storage, const pixman_region32_t *prev);

/* Transform a logical-pixel rectangle into rotated/scaled output buffer pixels. */
struct wlr_box il_render_to_buffer_box(struct wlr_output *output,
		double lx, double ly, double lw, double lh);

/* Append a solid logical-coordinate rectangle to the render pass. */
void il_render_add_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh,
		struct wlr_render_color color);

/* Append a 4-sided rectangular border of given logical thickness. */
void il_render_add_outline(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double thickness,
		struct wlr_render_color color);

/* Rounded-corner rectangle (falls back to sharp rect when polish_rounded_corners is off). */
void il_render_add_rounded_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double radius,
		struct wlr_render_color color);

/* Rounded-corner outline matching il_render_add_rounded_rect (falls back when off). */
void il_render_add_rounded_outline(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double radius,
		double thickness, struct wlr_render_color color);

/* Smooth gradient drop shadow (no-op when polish_shadows is off). */
void il_render_add_shadow(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, double radius, float strength);

/* Release cached rounded-corner FX textures on compositor shutdown. */
void il_render_clear_fx_cache(void);

/* Compute screen-space bounding box of the corner minimap HUD. */
struct wlr_box il_render_minimap_box(int vp_w, int vp_h);

/* Bottom-center Android-style gesture pill hit box. */
struct wlr_box il_render_gesture_pill_box(const struct il_server *server, int vp_w, int vp_h);

/* Hit-test touch-friendly quick action buttons on the HUD. */
enum il_hud_action il_render_hud_hit_test(int vp_w, int vp_h, double sx, double sy);

/* Hit-test & execute taps on the Spatial Islands bar or Ink toolbar. Return true if handled. */
bool il_render_islands_handle_tap(struct il_server *server, int vp_w, double sx, double sy);
bool il_render_ink_toolbar_handle_tap(struct il_server *server, int vp_w, double sx, double sy);

/* Hit-test world-space island tag banners (returns bookmark index or -1). */
int il_render_world_island_hit_test(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

/* Hit-test & scrub top-right Volume / Brightness control sliders. */
enum il_hud_control il_render_controls_hit_test(struct il_server *server,
		int vp_w, int vp_h, double sx, double sy);
void il_render_controls_drag(struct il_server *server, int vp_w, int vp_h,
		enum il_hud_control ctrl, double sx, bool final_commit);
/* Hit-test top-right Caffeine keep-awake pill (next to battery). */
bool il_render_caffeine_hit_test(const struct il_server *server, int vp_w, double sx, double sy);

/* Hit-test & apply temporary Android-style rotate suggestion button. */
bool il_render_rotate_prompt_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

/*
 * Map a screen point inside the minimap HUD to the corresponding world-space
 * coordinates so tapping/dragging on the minimap teleports the camera.
 */
bool il_render_minimap_to_world(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, double *out_wx, double *out_wy);

void il_render_output(struct il_output *output);

#endif
