#ifndef INFINILAND_OVERVIEW_H
#define INFINILAND_OVERVIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#define IL_OVERVIEW_MAX_ITEMS 64

struct il_output;
struct il_server;
struct il_view;
struct wlr_render_pass;

struct il_overview_item {
	struct il_view *view;
	double src_x, src_y, src_w, src_h;
	double dst_x, dst_y, dst_w, dst_h;
};

struct il_overview {
	bool active;
	double anim_t;
	double saved_cam_x;
	double saved_cam_y;
	double saved_zoom;
	bool saved_snap_focused;
	struct il_overview_item items[IL_OVERVIEW_MAX_ITEMS];
	size_t count;
	int hovered_idx;
};

void il_overview_init(struct il_overview *ov);
void il_overview_open(struct il_server *server);
void il_overview_close_restore(struct il_server *server);
void il_overview_focus_view(struct il_server *server, struct il_view *view);
void il_overview_remove_view(struct il_server *server, struct il_view *view);
bool il_overview_tick(struct il_server *server, double dt);

bool il_overview_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
void il_overview_handle_motion(struct il_server *server, double sx, double sy);
void il_overview_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h, const struct timespec *now);

#endif
