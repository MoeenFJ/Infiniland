#ifndef INFINILAND_INPUT_INTERNAL_H
#define INFINILAND_INPUT_INTERNAL_H

#include "infiniland/input.h"
#include "infiniland/render.h"

struct wlr_input_device;
struct wlr_surface;

bool il_input_primary_viewport(struct il_server *server, int *vp_w, int *vp_h);
void il_input_norm_to_screen(struct il_input *input, struct wlr_input_device *device,
		double nx, double ny, double *sx, double *sy);
bool il_input_trigger_hud_action(struct il_server *server, enum il_hud_action action);
struct wlr_surface *il_input_hit_test_screen_surface(struct il_server *server,
		double sx, double sy, double *sub_x, double *sub_y);

bool il_input_is_resize_hit(enum il_chrome_hit hit);
void il_input_begin_view_resize(struct il_input *input, struct il_view *view,
		enum il_chrome_hit corner, double wx, double wy);
void il_input_apply_view_resize(struct il_input *input, struct il_view *view,
		double cur_wx, double cur_wy);
void il_input_end_view_resize(struct il_view *view);

struct il_touch_slot *il_touch_find_slot(struct il_input *input, int32_t id);
void il_touch_reject_palm(struct il_input *input, uint32_t now_msec);
void il_touch_on_down(struct wl_listener *listener, void *data);
void il_touch_on_motion(struct wl_listener *listener, void *data);
void il_touch_on_up(struct wl_listener *listener, void *data);
void il_touch_on_cancel(struct wl_listener *listener, void *data);
void il_touch_on_frame(struct wl_listener *listener, void *data);

void il_tablet_attach(struct il_server *server, struct wlr_input_device *device);

#endif
