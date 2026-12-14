#include "infiniland/canvas.h"
#include "infiniland/notes.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static int approx_eq(double a, double b)
{
	return fabs(a - b) < 1e-6;
}

int main(void)
{
	struct il_canvas c;
	il_canvas_init(&c);

	assert(approx_eq(c.cam_x, 0.0));
	assert(approx_eq(c.cam_y, 0.0));
	assert(approx_eq(c.zoom, 1.0));

	/* World origin maps to viewport center */
	double sx, sy;
	il_canvas_world_to_screen(&c, 1280, 800, 0.0, 0.0, &sx, &sy);
	assert(approx_eq(sx, 640.0));
	assert(approx_eq(sy, 400.0));

	/* Zooming anchored at (300, 200) keeps the underlying world point fixed */
	double anchor_wx_before, anchor_wy_before;
	il_canvas_screen_to_world(&c, 1280, 800, 300.0, 200.0,
			&anchor_wx_before, &anchor_wy_before);

	il_canvas_zoom_at(&c, 1280, 800, 300.0, 200.0, 2.0);
	assert(approx_eq(c.zoom, 2.0));

	double anchor_wx_after, anchor_wy_after;
	il_canvas_screen_to_world(&c, 1280, 800, 300.0, 200.0,
			&anchor_wx_after, &anchor_wy_after);
	assert(approx_eq(anchor_wx_before, anchor_wx_after));
	assert(approx_eq(anchor_wy_before, anchor_wy_after));

	/* Panning right shifts camera left */
	double prev_x = c.cam_x;
	il_canvas_pan_screen(&c, 100.0, 0.0);
	assert(approx_eq(c.cam_x, prev_x - 50.0));

	/* Detent snaps near-1.0 zoom cleanly */
	c.zoom = 1.02;
	il_canvas_apply_zoom_detent(&c);
	assert(approx_eq(c.zoom, 1.0));

	/* Bookmarks save, jump, and cycle */
	assert(il_canvas_save_bookmark(&c, 0, "Origin"));
	il_canvas_pan_screen(&c, -500.0, -300.0);
	assert(il_canvas_jump_bookmark(&c, 0));
	assert(c.animating);
	for (int i = 0; i < 120; i++) {
		il_canvas_tick(&c, 0.016);
	}
	assert(!c.animating);
	assert(fabs(c.cam_x - c.bookmarks[0].x) < 1.0);
	c.cam_x = 1200.0;
	c.cam_y = 0.0;
	assert(il_canvas_save_bookmark(&c, 1, "Second"));
	c.cam_x = 2400.0;
	assert(il_canvas_save_bookmark(&c, 2, "Third"));
	assert(il_canvas_cycle_bookmark(&c, 1));
	assert(c.active_bookmark == 0);
	c.cam_x = c.bookmarks[0].x;
	c.cam_y = c.bookmarks[0].y;
	assert(il_canvas_cycle_bookmark(&c, -1));
	assert(c.active_bookmark == 2);

	/* Focus vs Unfocused transitions (60% threshold + snap focus override) */
	il_canvas_init(&c);
	assert(il_canvas_is_focused(&c));
	assert(!il_canvas_is_unfocused(&c));
	c.zoom = 0.60;
	assert(il_canvas_is_focused(&c));
	c.zoom = 0.59;
	assert(il_canvas_is_unfocused(&c));
	c.snap_focused = true;
	assert(il_canvas_is_focused(&c));
	il_canvas_pan_screen(&c, 10.0, 0.0);
	assert(!c.snap_focused);
	assert(il_canvas_is_unfocused(&c));

	/* Whiteboard ink stroke & eraser */
	struct il_whiteboard wb;
	il_whiteboard_init(&wb);
	il_whiteboard_begin_stroke(&wb, 0.0, 0.0, 0.8f);
	assert(il_whiteboard_extend_stroke(&wb, 50.0, 0.0, 0.9f));
	il_whiteboard_end_stroke(&wb);
	assert(wb.stroke_count == 1);
	assert(il_whiteboard_erase_at(&wb, 25.0, 4.0, 10.0));
	assert(wb.stroke_count == 0);
	il_whiteboard_fini(&wb);

	printf("test_canvas: all assertions passed.\n");
	return 0;
}
