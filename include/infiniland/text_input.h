#ifndef INFINILAND_TEXT_INPUT_H
#define INFINILAND_TEXT_INPUT_H

#include <stdbool.h>
#include <wayland-server-core.h>

struct il_server;
struct wlr_input_method_v2;
struct wlr_surface;
struct wlr_text_input_v3;

struct il_text_input {
	struct wl_list link;
	struct il_server *server;
	struct wlr_text_input_v3 *wlr_text_input;

	struct wl_listener enable;
	struct wl_listener commit;
	struct wl_listener disable;
	struct wl_listener destroy;
};

struct il_text_input_relay {
	struct il_server *server;
	struct wl_list text_inputs; /* il_text_input.link */
	struct il_text_input *active_text_input;
	struct wlr_input_method_v2 *input_method;

	struct wl_listener new_text_input;
	struct wl_listener new_input_method;
	struct wl_listener im_commit;
	struct wl_listener im_destroy;

	/* Smart OSK auto-pan state */
	bool osk_visible;
	int osk_height;
	bool saved_cam_valid;
	double saved_cam_y;
};

void il_text_input_init(struct il_server *server);
void il_text_input_focus_surface(struct il_server *server, struct wlr_surface *surface);
bool il_text_input_commit_string(struct il_server *server, const char *utf8);

/* Notify relay when an OSK layer-shell surface maps, resizes, or unmaps. */
void il_osk_notify_visibility(struct il_server *server, bool visible, int height);

/* Toggle an installed touch on-screen keyboard (wvkbd-mobintl / squeekboard). */
void il_osk_toggle(struct il_server *server);

#endif
