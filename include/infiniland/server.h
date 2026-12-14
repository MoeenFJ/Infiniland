#ifndef INFINILAND_SERVER_H
#define INFINILAND_SERVER_H

#include <stdbool.h>
#include <wayland-server-core.h>

#include "infiniland/canvas.h"
#include "infiniland/input.h"

struct wlr_allocator;
struct wlr_backend;
struct wlr_compositor;
struct wlr_layer_shell_v1;
struct wlr_output_layout;
struct wlr_renderer;
struct wlr_seat;
struct wlr_text_input_manager_v3;
struct wlr_virtual_keyboard_manager_v1;
struct wlr_xdg_shell;

struct il_server {
	struct wl_display *wl_display;
	struct wl_event_loop *wl_event_loop;
	const char *socket;

	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;

	struct wlr_output_layout *output_layout;
	struct wl_list outputs; /* il_output.link */
	struct wl_listener new_output;

	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;

	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_listener new_layer_surface;

	struct wlr_text_input_manager_v3 *text_input_mgr;
	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_mgr;
	struct wl_listener new_virtual_keyboard;

	struct wlr_seat *seat;
	struct wl_list views; /* il_view.link, front = topmost */

	struct il_canvas canvas;
	struct il_input input;

	/* Future extension hooks:
	 * - struct wlr_tablet_manager_v2 *tablet_mgr;
	 * - struct wlr_xwayland *xwayland;
	 */
	bool running;
};

bool il_server_init(struct il_server *server);
void il_server_run(struct il_server *server, const char *startup_cmd);
void il_server_fini(struct il_server *server);

#endif
