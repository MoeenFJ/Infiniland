#ifndef INFINILAND_GAMEPAD_H
#define INFINILAND_GAMEPAD_H

#include <stdbool.h>
#include <stdint.h>

struct il_server;
struct wl_event_source;

#define IL_GAMEPAD_MAX 4

struct il_gamepad_dev {
	int fd;
	char path[64];
	struct wl_event_source *ev;

	/* Normalized stick / trigger states (-1..1 for sticks, 0..1 for triggers) */
	double lx, ly;
	double rx, ry;
	double l2, r2;
	int abs_min[64];
	int abs_max[64];

	/* Home (BTN_MODE) chord / tap / double-tap state machine */
	bool home_down;
	bool home_chord_used;
	int64_t home_last_tap_ms;
	bool hid_generic_ps; /* DualShock 4 / DualSense bound to hid-generic */
	bool l1_down;
	bool r1_down;
};

struct il_gamepad {
	struct il_server *server;
	struct il_gamepad_dev devs[IL_GAMEPAD_MAX];
	struct wl_event_source *scan_timer;
	struct wl_event_source *tick_timer;
	struct wl_event_source *home_tap_timer;

	bool desktop_mode; /* true = controller drives canvas/cursor; false = game passthrough */
	bool pending_home_tap;
	bool l2_chord_armed;
	bool r2_chord_armed;
};

void il_gamepad_init(struct il_gamepad *gp, struct il_server *server);
void il_gamepad_fini(struct il_gamepad *gp);

#endif
