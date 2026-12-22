#include "infiniland/canvas.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static double clamp_zoom_for(const struct il_canvas *canvas, double z)
{
	double lo = (canvas && canvas->min_zoom > 0.0) ? canvas->min_zoom : IL_CANVAS_MIN_ZOOM;
	double hi = (canvas && canvas->max_zoom > lo) ? canvas->max_zoom : IL_CANVAS_MAX_ZOOM;
	if (z < lo) {
		return lo;
	}
	if (z > hi) {
		return hi;
	}
	return z;
}

void il_canvas_init(struct il_canvas *canvas)
{
	memset(canvas, 0, sizeof(*canvas));
	canvas->cam_x = 0.0;
	canvas->cam_y = 0.0;
	canvas->zoom = 1.0;
	canvas->active_bookmark = -1;
	canvas->editing_bookmark = -1;
	canvas->min_zoom = IL_CANVAS_MIN_ZOOM;
	canvas->max_zoom = IL_CANVAS_MAX_ZOOM;
	canvas->unfocus_threshold = IL_ZOOM_UNFOCUS_THRESHOLD;
}

void il_canvas_world_to_screen(const struct il_canvas *canvas,
		int vp_w, int vp_h, double wx, double wy, double *sx, double *sy)
{
	*sx = (wx - canvas->cam_x) * canvas->zoom + (double)vp_w * 0.5;
	*sy = (wy - canvas->cam_y) * canvas->zoom + (double)vp_h * 0.5;
}

void il_canvas_screen_to_world(const struct il_canvas *canvas,
		int vp_w, int vp_h, double sx, double sy, double *wx, double *wy)
{
	*wx = (sx - (double)vp_w * 0.5) / canvas->zoom + canvas->cam_x;
	*wy = (sy - (double)vp_h * 0.5) / canvas->zoom + canvas->cam_y;
}

void il_canvas_pan_screen(struct il_canvas *canvas, double dsx, double dsy)
{
	if (canvas->locked) {
		return;
	}
	canvas->animating = false;
	canvas->snap_focused = false;
	canvas->cam_x -= dsx / canvas->zoom;
	canvas->cam_y -= dsy / canvas->zoom;
}

void il_canvas_zoom_at(struct il_canvas *canvas, int vp_w, int vp_h,
		double anchor_sx, double anchor_sy, double scale_factor)
{
	if (canvas->locked || scale_factor <= 0.0) {
		return;
	}
	canvas->animating = false;
	canvas->snap_focused = false;

	double anchor_wx, anchor_wy;
	il_canvas_screen_to_world(canvas, vp_w, vp_h, anchor_sx, anchor_sy,
			&anchor_wx, &anchor_wy);

	double new_zoom = clamp_zoom_for(canvas, canvas->zoom * scale_factor);
	canvas->zoom = new_zoom;
	canvas->cam_x = anchor_wx - (anchor_sx - (double)vp_w * 0.5) / new_zoom;
	canvas->cam_y = anchor_wy - (anchor_sy - (double)vp_h * 0.5) / new_zoom;
}

void il_canvas_apply_zoom_detent(struct il_canvas *canvas)
{
	if (fabs(canvas->zoom - 1.0) < 0.035) {
		canvas->zoom = 1.0;
	}
}

void il_canvas_fly_to(struct il_canvas *canvas, double wx, double wy, double zoom)
{
	canvas->inertia_active = false;
	canvas->vel_x = 0.0;
	canvas->vel_y = 0.0;
	canvas->animating = true;
	canvas->snap_focused = false;
	canvas->target_x = wx;
	canvas->target_y = wy;
	canvas->target_zoom = clamp_zoom_for(canvas, zoom);
}

void il_canvas_start_inertia(struct il_canvas *canvas, double screen_vx, double screen_vy)
{
	if (canvas->locked) {
		return;
	}
	double speed = hypot(screen_vx, screen_vy);
	if (speed < 80.0) {
		canvas->inertia_active = false;
		return;
	}
	/* Cap extreme flick velocities to keep motion predictable. */
	const double max_px_sec = 4500.0;
	if (speed > max_px_sec) {
		double scale = max_px_sec / speed;
		screen_vx *= scale;
		screen_vy *= scale;
	}
	canvas->animating = false;
	canvas->inertia_active = true;
	canvas->vel_x = -screen_vx / canvas->zoom;
	canvas->vel_y = -screen_vy / canvas->zoom;
}

void il_canvas_stop_motion(struct il_canvas *canvas)
{
	canvas->animating = false;
	canvas->inertia_active = false;
	canvas->vel_x = 0.0;
	canvas->vel_y = 0.0;
}

bool il_canvas_tick(struct il_canvas *canvas, double dt_sec)
{
	if (dt_sec <= 0.0) {
		return false;
	}
	if (dt_sec > 0.05) {
		dt_sec = 0.05;
	}

	if (canvas->animating) {
		double alpha = 1.0 - exp(-11.0 * dt_sec);
		canvas->cam_x += (canvas->target_x - canvas->cam_x) * alpha;
		canvas->cam_y += (canvas->target_y - canvas->cam_y) * alpha;
		canvas->zoom += (canvas->target_zoom - canvas->zoom) * alpha;

		double dist_px = hypot(canvas->target_x - canvas->cam_x,
				canvas->target_y - canvas->cam_y) * canvas->zoom;
		double zdiff = fabs(canvas->target_zoom - canvas->zoom);
		if (dist_px < 0.35 && zdiff < 0.002) {
			canvas->cam_x = canvas->target_x;
			canvas->cam_y = canvas->target_y;
			canvas->zoom = canvas->target_zoom;
			canvas->animating = false;
		}
		return true;
	}

	if (canvas->inertia_active) {
		canvas->cam_x += canvas->vel_x * dt_sec;
		canvas->cam_y += canvas->vel_y * dt_sec;

		double decay = exp(-5.5 * dt_sec);
		canvas->vel_x *= decay;
		canvas->vel_y *= decay;

		double speed_px = hypot(canvas->vel_x, canvas->vel_y) * canvas->zoom;
		if (speed_px < 12.0) {
			canvas->vel_x = 0.0;
			canvas->vel_y = 0.0;
			canvas->inertia_active = false;
		}
		return true;
	}

	return false;
}

double il_canvas_grid_step(double zoom)
{
	double step = 64.0;
	while (step * zoom < 44.0) {
		step *= 2.0;
	}
	while (step * zoom > 160.0) {
		step *= 0.5;
	}
	return step;
}

bool il_canvas_save_bookmark(struct il_canvas *canvas, size_t slot, const char *name)
{
	if (slot >= IL_CANVAS_MAX_BOOKMARKS) {
		return false;
	}
	struct il_bookmark *bm = &canvas->bookmarks[slot];
	bm->used = true;
	bm->x = canvas->cam_x;
	bm->y = canvas->cam_y;
	bm->zoom = canvas->zoom;
	if (name && name[0] != '\0') {
		snprintf(bm->name, sizeof(bm->name), "%s", name);
	} else {
		snprintf(bm->name, sizeof(bm->name), "Island %zu", slot + 1);
	}
	canvas->active_bookmark = (int)slot;
	return true;
}

bool il_canvas_jump_bookmark(struct il_canvas *canvas, size_t slot)
{
	if (slot >= IL_CANVAS_MAX_BOOKMARKS || !canvas->bookmarks[slot].used) {
		return false;
	}
	const struct il_bookmark *bm = &canvas->bookmarks[slot];
	canvas->snap_focused = false;
	canvas->active_bookmark = (int)slot;
	il_canvas_fly_to(canvas, bm->x, bm->y, bm->zoom);
	return true;
}

bool il_canvas_cycle_bookmark(struct il_canvas *canvas, int dir)
{
	size_t used[IL_CANVAS_MAX_BOOKMARKS];
	size_t count = 0;
	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		if (canvas->bookmarks[i].used) {
			used[count++] = i;
		}
	}
	if (count == 0) {
		return false;
	}
	if (count == 1) {
		return il_canvas_jump_bookmark(canvas, used[0]);
	}

	int step = (dir >= 0) ? 1 : -1;
	size_t cur = 0;
	bool found = false;
	if (canvas->active_bookmark >= 0 &&
	    canvas->active_bookmark < IL_CANVAS_MAX_BOOKMARKS &&
	    canvas->bookmarks[canvas->active_bookmark].used) {
		const struct il_bookmark *abm = &canvas->bookmarks[canvas->active_bookmark];
		if (hypot(canvas->cam_x - abm->x, canvas->cam_y - abm->y) < 350.0) {
			for (size_t i = 0; i < count; i++) {
				if ((int)used[i] == canvas->active_bookmark) {
					cur = i;
					found = true;
					break;
				}
			}
		}
	}
	if (!found) {
		double best_d = 1e18;
		for (size_t i = 0; i < count; i++) {
			const struct il_bookmark *bm = &canvas->bookmarks[used[i]];
			double d = hypot(canvas->cam_x - bm->x, canvas->cam_y - bm->y);
			if (d < best_d) {
				best_d = d;
				cur = i;
			}
		}
	}

	size_t next = (cur + count + (size_t)((step > 0) ? 1 : -1)) % count;
	return il_canvas_jump_bookmark(canvas, used[next]);
}
