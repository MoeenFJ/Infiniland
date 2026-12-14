#ifndef INFINILAND_OSK_H
#define INFINILAND_OSK_H

#include <stdbool.h>
#include <stdint.h>

struct il_output;
struct il_server;
struct wlr_render_pass;

struct il_osk {
	bool open;
	bool shift;
	bool ctrl;
	bool alt;
	bool symbols;
	int pressed_row;
	int pressed_col;
};

void il_osk_init(struct il_osk *osk);
void il_osk_builtin_toggle(struct il_server *server);
void il_osk_builtin_close(struct il_server *server);
int il_osk_height(int vp_w, int vp_h);

bool il_osk_handle_touch_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec);
bool il_osk_handle_touch_up(struct il_server *server, uint32_t time_msec);
bool il_osk_handle_click(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, uint32_t time_msec);

void il_osk_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
