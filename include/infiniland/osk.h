#ifndef INFINILAND_OSK_H
#define INFINILAND_OSK_H

#include <stdbool.h>
#include <stdint.h>
#include <wlr/util/box.h>

struct il_output;
struct il_server;
struct wl_event_source;
struct wlr_render_pass;

enum il_osk_drag_mode {
	IL_OSK_DRAG_NONE = 0,
	IL_OSK_DRAG_MOVE,
	IL_OSK_DRAG_RESIZE,
};

struct il_osk {
	struct il_server *server;
	bool open;
	bool shift;
	bool caps;
	bool ctrl;
	bool super;
	bool alt;
	bool symbols;
	int lang; /* 0 = EN, 1 = FA (Persian) */

	int pressed_row;
	int pressed_col;
	bool repeating;
	uint32_t repeat_time_msec;
	struct wl_event_source *repeat_timer;

	bool auto_opened;
	bool hw_kb_active;
	struct wl_event_source *auto_hide_timer;

	enum il_osk_drag_mode drag_mode;
	double drag_start_sx, drag_start_sy;
	double drag_orig_x, drag_orig_y;
	double drag_orig_w, drag_orig_h;
};

void il_osk_init(struct il_osk *osk);
void il_osk_fini(struct il_osk *osk);
void il_osk_builtin_toggle(struct il_server *server);
void il_osk_builtin_close(struct il_server *server);
void il_osk_auto_show(struct il_server *server);
void il_osk_auto_hide(struct il_server *server);
int il_osk_height(int vp_w, int vp_h);
void il_osk_get_box(const struct il_server *server, int vp_w, int vp_h, struct wlr_box *out);

bool il_osk_handle_touch_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec);
bool il_osk_handle_touch_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_osk_handle_touch_up(struct il_server *server, uint32_t time_msec);
bool il_osk_handle_click(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec);

void il_osk_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
