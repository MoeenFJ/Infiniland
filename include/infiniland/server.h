#ifndef INFINILAND_SERVER_H
#define INFINILAND_SERVER_H

#include <stdbool.h>
#include <wayland-server-core.h>

#include "infiniland/bluetooth_panel.h"
#include "infiniland/canvas.h"
#include "infiniland/config.h"
#include "infiniland/gamepad.h"
#include "infiniland/input.h"
#include "infiniland/launcher.h"
#include "infiniland/lockscreen.h"
#include "infiniland/mixer_panel.h"
#include "infiniland/network_panel.h"
#include "infiniland/notes.h"
#include "infiniland/osk.h"
#include "infiniland/overview.h"
#include "infiniland/persistence.h"
#include "infiniland/power_panel.h"
#include "infiniland/screencast.h"
#include "infiniland/sensors.h"
#include "infiniland/system.h"
#include "infiniland/text_input.h"
#include "infiniland/widgets.h"

struct wlr_allocator;
struct wlr_backend;
struct wlr_compositor;
struct wlr_layer_shell_v1;
struct wlr_output_layout;
struct wlr_renderer;
struct wlr_seat;
struct wlr_cursor_shape_manager_v1;
struct wlr_fractional_scale_manager_v1;
struct wlr_idle_inhibit_manager_v1;
struct wlr_input_method_manager_v2;
struct wlr_tablet_manager_v2;
struct wlr_text_input_manager_v3;
struct wlr_virtual_keyboard_manager_v1;
struct wlr_xdg_activation_v1;
struct wlr_xdg_decoration_manager_v1;
struct wlr_xwayland;
struct wlr_xdg_shell;

struct il_snap_guide {
	bool has_x;
	double x_world;
	bool has_y;
	double y_world;
};

struct il_server {
	struct wl_display *wl_display;
	struct wl_event_loop *wl_event_loop;
	const char *socket;

	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wl_listener new_surface;

	struct wlr_output_layout *output_layout;
	struct wl_list outputs; /* il_output.link */
	struct wl_listener new_output;

	struct wlr_xdg_shell *xdg_shell;
	struct wlr_xdg_decoration_manager_v1 *xdg_decoration_mgr;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_listener new_xdg_toplevel_decoration;

	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_listener new_layer_surface;

	struct wlr_text_input_manager_v3 *text_input_mgr;
	struct wlr_input_method_manager_v2 *input_method_mgr;
	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_mgr;
	struct wl_listener new_virtual_keyboard;

	struct wlr_xdg_activation_v1 *xdg_activation;
	struct wl_listener request_activate;

	struct wlr_cursor_shape_manager_v1 *cursor_shape_mgr;
	struct wl_listener request_set_cursor_shape;

	struct wlr_fractional_scale_manager_v1 *fractional_scale_mgr;
	struct wlr_tablet_manager_v2 *tablet_mgr;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit_mgr;
	struct wl_listener new_idle_inhibitor;

	struct wlr_seat *seat;
	struct wl_list views; /* il_view.link, front = topmost */

	struct il_canvas canvas;
	struct il_config config;
	struct il_overview overview;
	struct il_whiteboard whiteboard;
	struct il_persistence persistence;
	struct il_input input;
	struct il_text_input_relay text_input_relay;
	struct il_launcher launcher;
	struct il_lockscreen lockscreen;
	struct il_widgets widgets;
	struct il_bluetooth_panel bluetooth_panel;
	struct il_network_panel network_panel;
	struct il_mixer_panel mixer_panel;
	struct il_power_panel power_panel;
	struct il_osk osk;
	struct il_system system;
	struct il_sensors sensors;
	struct il_gamepad gamepad;
	struct il_screencast screencast;
	struct il_snap_guide snap_guide;

	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready;
	struct wl_listener xwayland_new_surface;
	struct wl_list xwayland_or_views; /* il_xwayland_or.link */

	bool running;
	bool restart_requested;
	bool bg_pending;
};

bool il_server_init(struct il_server *server);
void il_server_run(struct il_server *server, const char *startup_cmd);
void il_server_fini(struct il_server *server);
bool il_server_has_active_idle_inhibitor(const struct il_server *server);

static inline bool il_server_hud_visible(const struct il_server *server)
{
	return !server->lockscreen.locked &&
	       !server->overview.active &&
	       (server->widgets.edit_mode ||
	        il_canvas_is_unfocused(&server->canvas) ||
	        server->whiteboard.ink_mode ||
	        server->launcher.open || server->power_panel.open ||
	        server->network_panel.open || server->bluetooth_panel.open ||
	        server->mixer_panel.open);
}

#endif
