#ifndef INFINILAND_NOTES_H
#define INFINILAND_NOTES_H

#include <stdbool.h>
#include <stddef.h>

#define IL_INK_PALETTE_COUNT 6

struct il_ink_point {
	double wx;
	double wy;
	float pressure;
};

struct il_ink_stroke {
	float r, g, b;
	float width;
	struct il_ink_point *pts;
	size_t count;
	size_t cap;
	double min_x, min_y, max_x, max_y;
};

struct il_whiteboard {
	bool ink_mode;
	bool eraser_mode;
	int color_idx;
	float brush_width;

	struct il_ink_stroke *strokes;
	size_t stroke_count;
	size_t stroke_cap;
	bool drawing;
	bool dirty;
};

void il_whiteboard_init(struct il_whiteboard *wb);
void il_whiteboard_fini(struct il_whiteboard *wb);

void il_whiteboard_palette_color(int idx, float *r, float *g, float *b);

void il_whiteboard_begin_stroke(struct il_whiteboard *wb,
		double wx, double wy, float pressure);
bool il_whiteboard_extend_stroke(struct il_whiteboard *wb,
		double wx, double wy, float pressure);
void il_whiteboard_end_stroke(struct il_whiteboard *wb);

bool il_whiteboard_erase_at(struct il_whiteboard *wb,
		double wx, double wy, double radius_world);
bool il_whiteboard_undo(struct il_whiteboard *wb);
void il_whiteboard_clear(struct il_whiteboard *wb);

/* Add a fully constructed stroke (used when loading persisted annotations). */
bool il_whiteboard_append_stroke(struct il_whiteboard *wb,
		float r, float g, float b, float width,
		const struct il_ink_point *pts, size_t count);

#endif
