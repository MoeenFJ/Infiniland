#ifndef INFINILAND_INPUT_H
#define INFINILAND_INPUT_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/box.h>

#include "infiniland/view.h"

#define IL_MAX_TOUCH_POINTS 16

struct il_server;
struct il_view;
struct wlr_drag;
struct wlr_input_device;
struct wlr_pointer;
struct wlr_touch;
struct wlr_surface;

enum il_cursor_mode {
	IL_CURSOR_PASSTHROUGH = 0,
	IL_CURSOR_MOVE_VIEW,
	IL_CURSOR_RESIZE_VIEW,
	IL_CURSOR_PAN_CANVAS,
	IL_CURSOR_HUD_SLIDER,
};

enum il_touch_mode {
	IL_TOUCH_IDLE = 0,
	IL_TOUCH_CLIENT,          /* 1-2 fingers passed directly to Wayland surface */
	IL_TOUCH_CANVAS_PAN,      /* 1 finger dragging empty canvas */
	IL_TOUCH_CANVAS_PINCH,    /* 2+ fingers in Unfocused or 3+ fingers anywhere */
	IL_TOUCH_VIEW_MOVE,       /* 1 finger titlebar drag moving a view */
	IL_TOUCH_VIEW_RESIZE,     /* 1 finger bottom-right corner resize grip */
	IL_TOUCH_MINIMAP,         /* Dragging inside the minimap HUD */
	IL_TOUCH_HUD_SLIDER,      /* Scrubbing HUD volume or brightness slider */
	IL_TOUCH_LAUNCHER,        /* Tapping or scrolling inside app launcher */
	IL_TOUCH_NET_PANEL,       /* Tapping or scrolling inside Network & VPN panel */
	IL_TOUCH_BT_PANEL,        /* Tapping or scrolling inside Bluetooth panel */
	IL_TOUCH_MIXER_PANEL,     /* Tapping or dragging sliders in Volume Mixer */
	IL_TOUCH_POWER_PANEL,     /* Tapping inside session/power control panel */
	IL_TOUCH_OSK,             /* Tapping built-in on-screen keyboard */
	IL_TOUCH_BOTTOM_EDGE,     /* Bottom-edge swipe up to toggle OSK */
	IL_TOUCH_SIDE_EDGE,       /* Left/right-edge swipe inward to cycle islands/apps */
	IL_TOUCH_GESTURE_PILL,    /* Android-style bottom pill (cycle apps / unfocus / overview) */
	IL_TOUCH_OVERVIEW,        /* All-windows exposé overview */
	IL_TOUCH_LOCKSCREEN,      /* Built-in touch-first lockscreen */
	IL_TOUCH_WIDGET_EDIT,     /* Dragging HUD widgets on fine grid */
};

struct il_touch_slot {
	bool active;
	int32_t id;
	double start_sx, start_sy;
	double cur_sx, cur_sy;
	double prev_sx, prev_sy;
	uint32_t down_msec;
};

struct il_keyboard {
	struct wl_list link;
	struct il_server *server;
	struct wlr_keyboard *wlr_keyboard;

	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
};

struct il_input {
	struct il_server *server;

	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;

	enum il_cursor_mode cursor_mode;
	struct il_view *grabbed_view;
	enum il_chrome_hit resize_corner;
	double grab_wx, grab_wy;
	struct wlr_box grab_geobox;
	double grab_aspect;
	bool resize_aspect_broken;
	uint32_t resize_edges;
	double last_ptr_sx, last_ptr_sy;
	bool pointer_pan_held;

	/* Touch-first multi-finger state */
	enum il_touch_mode touch_mode;
	struct il_touch_slot touch_slots[IL_MAX_TOUCH_POINTS];
	int touch_count;
	struct il_view *touch_grabbed_view;
	double touch_view_offset_wx, touch_view_offset_wy;
	double touch_vx, touch_vy; /* smoothed screen px/sec for inertia */
	int active_slider;
	int side_edge_dir;
	double edge_swipe_progress;
	double pill_drag_dy;
	uint8_t edge_pan_mask; /* bits: 1=L, 2=R, 4=T, 8=B */
	uint32_t last_motion_msec;
	uint32_t last_canvas_tap_msec;
	double last_canvas_tap_sx, last_canvas_tap_sy;
	uint32_t last_view_tap_msec;
	struct il_view *last_view_tap_ptr;
	bool tap_candidate;

	struct wlr_keyboard fallback_kb;
	bool fallback_kb_ready;
	struct wl_list keyboards;
	struct wl_list tablets; /* il_tablet.link */
	struct wl_event_source *widget_lp_timer;
	bool widget_lp_armed;
	struct wl_event_source *scroll_snap_timer;
	struct wl_event_source *hw_key_repeat_timer;
	uint32_t hw_repeat_keycode;
	bool super_down;
	bool super_used;

	/* Stylus / pen state (for hover reticle & touch palm rejection) */
	bool stylus_in_proximity;
	bool stylus_tip_down;
	double stylus_sx, stylus_sy;
	uint32_t stylus_last_active_msec;
	struct il_view *stylus_grabbed_view;
	double stylus_view_offset_wx, stylus_view_offset_wy;

	/* Active Wayland Drag and Drop state */
	struct wlr_drag *active_drag;
	int32_t drag_touch_id;
	double drag_sx, drag_sy;
	struct wl_listener request_start_drag;
	struct wl_listener start_drag;
	struct wl_listener drag_destroy;
	struct wl_listener drag_icon_destroy;

	struct wl_listener new_input;
	struct wl_listener request_cursor;
	struct wl_listener request_set_selection;
	struct wl_listener request_set_primary_selection;

	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;

	struct wl_listener touch_down;
	struct wl_listener touch_up;
	struct wl_listener touch_motion;
	struct wl_listener touch_cancel;
	struct wl_listener touch_frame;
};

void il_input_init(struct il_server *server);
void il_input_fini(struct il_server *server);
void il_input_cycle_spatial_app(struct il_server *server, int dir);

/* Re-evaluate drag target surface after edge auto-pan moves the canvas. */
void il_input_refresh_drag_target(struct il_server *server, uint32_t time_msec);

/* Advance canvas auto-pan while dragging DnD or moving a window near viewport edges. */
bool il_input_edge_pan_step(struct il_server *server, int vp_w, int vp_h,
		double dt, uint32_t time_msec);

#endif
