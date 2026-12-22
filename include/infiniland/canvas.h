#ifndef INFINILAND_CANVAS_H
#define INFINILAND_CANVAS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IL_CANVAS_MIN_ZOOM 0.12
#define IL_CANVAS_MAX_ZOOM 4.00
#define IL_ZOOM_UNFOCUS_THRESHOLD 0.60
#define IL_CANVAS_MAX_BOOKMARKS 16

struct il_bookmark {
	bool used;
	char name[128];
	double x;
	double y;
	double zoom;
};

/*
 * Infinite 2D whiteboard camera state.
 * (cam_x, cam_y) is the world-space point currently centered in the viewport.
 */
struct il_canvas {
	double cam_x;
	double cam_y;
	double zoom;

	/* Target state for smooth animated swoops (e.g. reset or bookmark jump) */
	bool animating;
	double target_x;
	double target_y;
	double target_zoom;

	/* Inertial velocity in world units/sec (zoom is dimensionless/sec) */
	bool inertia_active;
	double vel_x;
	double vel_y;

	/* When locked, touch pan/zoom on the canvas is disabled (useful for writing) */
	bool locked;

	/* True when snapped/focused onto a window (keeps focus mode even below 60% zoom) */
	bool snap_focused;

	int active_bookmark;
	struct il_bookmark bookmarks[IL_CANVAS_MAX_BOOKMARKS];

	/* Configurable zoom bounds/thresholds (synced from il_config) */
	double min_zoom;
	double max_zoom;
	double unfocus_threshold;

	/* Inline world-space island rename state */
	int editing_bookmark;
	char edit_buf[128];
};

static inline bool il_canvas_is_unfocused(const struct il_canvas *canvas)
{
	double thr = (canvas->unfocus_threshold > 0.0)
		? canvas->unfocus_threshold
		: IL_ZOOM_UNFOCUS_THRESHOLD;
	return !canvas->snap_focused && (canvas->zoom < thr);
}

static inline bool il_canvas_is_focused(const struct il_canvas *canvas)
{
	return !il_canvas_is_unfocused(canvas);
}

void il_canvas_init(struct il_canvas *canvas);

/* World <-> Screen coordinate conversions given viewport dimensions (vp_w, vp_h). */
void il_canvas_world_to_screen(const struct il_canvas *canvas,
		int vp_w, int vp_h, double wx, double wy, double *sx, double *sy);
void il_canvas_screen_to_world(const struct il_canvas *canvas,
		int vp_w, int vp_h, double sx, double sy, double *wx, double *wy);

/* Pan by screen-pixel delta (dsx, dsy). */
void il_canvas_pan_screen(struct il_canvas *canvas, double dsx, double dsy);

/*
 * Zoom by scale_factor while keeping the world point under screen coordinate
 * (anchor_sx, anchor_sy) stationary on screen.
 */
void il_canvas_zoom_at(struct il_canvas *canvas, int vp_w, int vp_h,
		double anchor_sx, double anchor_sy, double scale_factor);

/* Snap zoom to 1.0 if within a narrow magnetic detent around 100%. */
void il_canvas_apply_zoom_detent(struct il_canvas *canvas);

/* Start smooth animated camera transition to (wx, wy, zoom). */
void il_canvas_fly_to(struct il_canvas *canvas, double wx, double wy, double zoom);

/* Start inertial glide from screen-space velocity (px/sec). */
void il_canvas_start_inertia(struct il_canvas *canvas, double screen_vx, double screen_vy);
void il_canvas_stop_motion(struct il_canvas *canvas);

/* Advance animation/inertia by dt seconds. Returns true if camera changed. */
bool il_canvas_tick(struct il_canvas *canvas, double dt_sec);

/* Compute adaptive grid spacing in world units so screen spacing stays ~48-240px. */
double il_canvas_grid_step(double zoom);

bool il_canvas_save_bookmark(struct il_canvas *canvas, size_t slot, const char *name);
bool il_canvas_jump_bookmark(struct il_canvas *canvas, size_t slot);
bool il_canvas_cycle_bookmark(struct il_canvas *canvas, int dir);

#endif
