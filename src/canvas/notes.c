#include "infiniland/notes.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const float INK_PALETTE[IL_INK_PALETTE_COUNT][3] = {
	{0.35f, 0.90f, 0.88f}, /* Cyan */
	{0.96f, 0.72f, 0.24f}, /* Amber */
	{0.95f, 0.42f, 0.48f}, /* Coral */
	{0.42f, 0.88f, 0.56f}, /* Mint */
	{0.72f, 0.56f, 0.98f}, /* Violet */
	{0.94f, 0.96f, 1.00f}, /* White */
};

void il_whiteboard_palette_color(int idx, float *r, float *g, float *b)
{
	int c = (idx >= 0 && idx < IL_INK_PALETTE_COUNT) ? idx : 0;
	*r = INK_PALETTE[c][0];
	*g = INK_PALETTE[c][1];
	*b = INK_PALETTE[c][2];
}

void il_whiteboard_init(struct il_whiteboard *wb)
{
	memset(wb, 0, sizeof(*wb));
	wb->brush_width = 4.0f;
}

static void free_stroke(struct il_ink_stroke *st)
{
	free(st->pts);
	st->pts = NULL;
	st->count = 0;
	st->cap = 0;
}

void il_whiteboard_fini(struct il_whiteboard *wb)
{
	for (size_t i = 0; i < wb->stroke_count; i++) {
		free_stroke(&wb->strokes[i]);
	}
	free(wb->strokes);
	wb->strokes = NULL;
	wb->stroke_count = 0;
	wb->stroke_cap = 0;
	wb->drawing = false;
}

static struct il_ink_stroke *alloc_stroke(struct il_whiteboard *wb)
{
	if (wb->stroke_count == wb->stroke_cap) {
		size_t next = wb->stroke_cap ? (wb->stroke_cap * 2) : 16;
		struct il_ink_stroke *arr = realloc(wb->strokes, next * sizeof(*arr));
		if (!arr) {
			return NULL;
		}
		wb->strokes = arr;
		wb->stroke_cap = next;
	}
	struct il_ink_stroke *st = &wb->strokes[wb->stroke_count++];
	memset(st, 0, sizeof(*st));
	return st;
}

static bool push_point(struct il_ink_stroke *st, double wx, double wy, float pressure)
{
	if (st->count == st->cap) {
		size_t next = st->cap ? (st->cap * 2) : 32;
		struct il_ink_point *arr = realloc(st->pts, next * sizeof(*arr));
		if (!arr) {
			return false;
		}
		st->pts = arr;
		st->cap = next;
	}
	float p = (pressure > 0.05f) ? pressure : 0.75f;
	if (p > 1.5f) p = 1.5f;
	st->pts[st->count++] = (struct il_ink_point){
		.wx = wx,
		.wy = wy,
		.pressure = p,
	};
	if (st->count == 1) {
		st->min_x = st->max_x = wx;
		st->min_y = st->max_y = wy;
	} else {
		if (wx < st->min_x) st->min_x = wx;
		if (wx > st->max_x) st->max_x = wx;
		if (wy < st->min_y) st->min_y = wy;
		if (wy > st->max_y) st->max_y = wy;
	}
	return true;
}

void il_whiteboard_begin_stroke(struct il_whiteboard *wb,
		double wx, double wy, float pressure)
{
	struct il_ink_stroke *st = alloc_stroke(wb);
	if (!st) {
		return;
	}
	il_whiteboard_palette_color(wb->color_idx, &st->r, &st->g, &st->b);
	st->width = (wb->brush_width > 0.5f) ? wb->brush_width : 4.0f;
	if (!push_point(st, wx, wy, pressure)) {
		wb->stroke_count--;
		return;
	}
	wb->drawing = true;
	wb->dirty = true;
}

bool il_whiteboard_extend_stroke(struct il_whiteboard *wb,
		double wx, double wy, float pressure)
{
	if (!wb->drawing || wb->stroke_count == 0) {
		return false;
	}
	struct il_ink_stroke *st = &wb->strokes[wb->stroke_count - 1];
	if (st->count > 0) {
		const struct il_ink_point *last = &st->pts[st->count - 1];
		if (hypot(wx - last->wx, wy - last->wy) < 1.8) {
			return false;
		}
	}
	if (push_point(st, wx, wy, pressure)) {
		wb->dirty = true;
		return true;
	}
	return false;
}

void il_whiteboard_end_stroke(struct il_whiteboard *wb)
{
	wb->drawing = false;
}

static double dist_point_to_segment(double px, double py,
		double ax, double ay, double bx, double by)
{
	double dx = bx - ax;
	double dy = by - ay;
	double len2 = dx * dx + dy * dy;
	if (len2 < 1e-9) {
		return hypot(px - ax, py - ay);
	}
	double t = ((px - ax) * dx + (py - ay) * dy) / len2;
	if (t < 0.0) t = 0.0;
	if (t > 1.0) t = 1.0;
	return hypot(px - (ax + t * dx), py - (ay + t * dy));
}

static bool stroke_hits_circle(const struct il_ink_stroke *st,
		double wx, double wy, double radius)
{
	double r = radius + (double)st->width * 0.5;
	if (wx < st->min_x - r || wx > st->max_x + r ||
	    wy < st->min_y - r || wy > st->max_y + r) {
		return false;
	}
	if (st->count == 1) {
		return hypot(wx - st->pts[0].wx, wy - st->pts[0].wy) <= r;
	}
	for (size_t i = 1; i < st->count; i++) {
		if (dist_point_to_segment(wx, wy,
				st->pts[i - 1].wx, st->pts[i - 1].wy,
				st->pts[i].wx, st->pts[i].wy) <= r) {
			return true;
		}
	}
	return false;
}

bool il_whiteboard_erase_at(struct il_whiteboard *wb,
		double wx, double wy, double radius_world)
{
	bool erased = false;
	size_t i = 0;
	while (i < wb->stroke_count) {
		if (stroke_hits_circle(&wb->strokes[i], wx, wy, radius_world)) {
			free_stroke(&wb->strokes[i]);
			if (i + 1 < wb->stroke_count) {
				memmove(&wb->strokes[i], &wb->strokes[i + 1],
						(wb->stroke_count - i - 1) * sizeof(*wb->strokes));
			}
			wb->stroke_count--;
			erased = true;
		} else {
			i++;
		}
	}
	if (erased) {
		wb->dirty = true;
	}
	return erased;
}

bool il_whiteboard_undo(struct il_whiteboard *wb)
{
	if (wb->stroke_count == 0) {
		return false;
	}
	free_stroke(&wb->strokes[wb->stroke_count - 1]);
	wb->stroke_count--;
	wb->drawing = false;
	wb->dirty = true;
	return true;
}

void il_whiteboard_clear(struct il_whiteboard *wb)
{
	if (wb->stroke_count == 0) {
		return;
	}
	for (size_t i = 0; i < wb->stroke_count; i++) {
		free_stroke(&wb->strokes[i]);
	}
	wb->stroke_count = 0;
	wb->drawing = false;
	wb->dirty = true;
}

bool il_whiteboard_append_stroke(struct il_whiteboard *wb,
		float r, float g, float b, float width,
		const struct il_ink_point *pts, size_t count)
{
	if (!pts || count == 0) {
		return false;
	}
	struct il_ink_stroke *st = alloc_stroke(wb);
	if (!st) {
		return false;
	}
	st->r = r;
	st->g = g;
	st->b = b;
	st->width = (width > 0.5f) ? width : 4.0f;
	for (size_t i = 0; i < count; i++) {
		if (!push_point(st, pts[i].wx, pts[i].wy, pts[i].pressure)) {
			free_stroke(st);
			wb->stroke_count--;
			return false;
		}
	}
	return true;
}
