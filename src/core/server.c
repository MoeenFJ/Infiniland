#include "infiniland/server.h"
#include "infiniland/background.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/canvas.h"
#include "infiniland/config.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/layer.h"
#include "infiniland/network_panel.h"
#include "infiniland/notes.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/overview.h"
#include "infiniland/persistence.h"
#include "infiniland/power_panel.h"
#include "infiniland/render.h"
#include "infiniland/screencast.h"
#include "infiniland/system.h"
#include "infiniland/text_input.h"
#include "infiniland/view.h"

#include <math.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

struct il_surface_tracker {
	struct il_server *server;
	struct wlr_surface *surface;
	bool was_mapped;
	struct wl_listener commit;
	struct wl_listener destroy;
};

static void damage_surface_bounds(struct il_server *server, struct wlr_surface *surface)
{
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	struct il_view *view = root ? il_view_from_wlr_surface(server, root) : NULL;
	if (!view || !view->mapped) {
		il_outputs_damage_all(server);
		return;
	}
	if (view->type == IL_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base &&
	    !wl_list_empty(&view->xdg_toplevel->base->popups)) {
		il_outputs_damage_all(server);
		return;
	}

	struct il_output *primary = il_output_primary(server);
	if (!primary) {
		return;
	}
	int vp_w = 0, vp_h = 0;
	il_output_logical_size(primary, &vp_w, &vp_h);

	double wx, wy, ww, wh;
	il_view_get_world_box(view, &wx, &wy, &ww, &wh);
	double sx, sy;
	il_canvas_world_to_screen(&server->canvas, vp_w, vp_h, wx, wy, &sx, &sy);
	double sw = ww * server->canvas.zoom;
	double sh = wh * server->canvas.zoom;
	double pad_top = fmax(IL_VIEW_TITLEBAR_H * server->canvas.zoom, 30.0) + 26.0;
	double margin = 24.0;

	il_outputs_damage_box(server,
			sx - margin, sy - pad_top,
			sw + margin * 2.0, sh + pad_top + margin);
}

static void on_surface_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_surface_tracker *tr = wl_container_of(listener, tr, commit);
	if (tr->surface->mapped || tr->was_mapped) {
		damage_surface_bounds(tr->server, tr->surface);
	}
	tr->was_mapped = tr->surface->mapped;
}

static void on_surface_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_surface_tracker *tr = wl_container_of(listener, tr, destroy);
	wl_list_remove(&tr->commit.link);
	wl_list_remove(&tr->destroy.link);
	free(tr);
}

static void on_new_surface(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_surface);
	struct wlr_surface *surface = data;
	struct il_surface_tracker *tr = calloc(1, sizeof(*tr));
	if (!tr) {
		return;
	}
	tr->server = server;
	tr->surface = surface;
	tr->was_mapped = surface->mapped;

	tr->commit.notify = on_surface_commit;
	wl_signal_add(&surface->events.commit, &tr->commit);

	tr->destroy.notify = on_surface_destroy;
	wl_signal_add(&surface->events.destroy, &tr->destroy);

	struct il_output *primary = il_output_primary(server);
	if (primary && primary->wlr_output) {
		wlr_fractional_scale_v1_notify_scale(surface, primary->wlr_output->scale);
	}
}

static void on_xdg_activation_request_activate(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, request_activate);
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	if (!ev->surface) {
		return;
	}
	struct il_view *view = il_view_from_wlr_surface(server, ev->surface);
	if (view && view->mapped) {
		il_view_focus(view);
	}
}

static void on_new_idle_inhibitor(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_idle_inhibitor);
	struct wlr_idle_inhibitor_v1 *inhib = data;
	if (inhib && inhib->surface && inhib->surface->mapped) {
		il_system_notify_activity(server, false);
	}
}

bool il_server_has_active_idle_inhibitor(const struct il_server *server)
{
	if (!server || !server->idle_inhibit_mgr) {
		return false;
	}
	struct wlr_idle_inhibitor_v1 *inhib;
	wl_list_for_each(inhib, &server->idle_inhibit_mgr->inhibitors, link) {
		if (inhib->surface && inhib->surface->mapped) {
			return true;
		}
	}
	return false;
}

bool il_server_init(struct il_server *server)
{
	server->wl_display = wl_display_create();
	if (!server->wl_display) {
		wlr_log(WLR_ERROR, "Failed to create wl_display");
		return false;
	}
	server->wl_event_loop = wl_display_get_event_loop(server->wl_display);

	server->backend = wlr_backend_autocreate(server->wl_event_loop, NULL);
	if (!server->backend) {
		wlr_log(WLR_ERROR, "Failed to create wlr_backend");
		return false;
	}

	server->renderer = wlr_renderer_autocreate(server->backend);
	if (!server->renderer) {
		wlr_log(WLR_ERROR, "Failed to create wlr_renderer");
		return false;
	}
	wlr_renderer_init_wl_display(server->renderer, server->wl_display);

	server->allocator = wlr_allocator_autocreate(server->backend, server->renderer);
	if (!server->allocator) {
		wlr_log(WLR_ERROR, "Failed to create wlr_allocator");
		return false;
	}

	server->compositor = wlr_compositor_create(server->wl_display, 5, server->renderer);
	server->new_surface.notify = on_new_surface;
	wl_signal_add(&server->compositor->events.new_surface, &server->new_surface);
	wlr_subcompositor_create(server->wl_display);
	wlr_data_device_manager_create(server->wl_display);
	wlr_primary_selection_v1_device_manager_create(server->wl_display);
	wlr_viewporter_create(server->wl_display);
	wlr_single_pixel_buffer_manager_v1_create(server->wl_display);
	server->fractional_scale_mgr = wlr_fractional_scale_manager_v1_create(server->wl_display, 1);

	server->output_layout = wlr_output_layout_create(server->wl_display);
	wlr_xdg_output_manager_v1_create(server->wl_display, server->output_layout);
	wlr_screencopy_manager_v1_create(server->wl_display);

	wl_list_init(&server->outputs);
	wl_list_init(&server->views);

	il_font_init(server->renderer);
	il_background_init(server->renderer);
	il_canvas_init(&server->canvas);
	il_whiteboard_init(&server->whiteboard);
	il_launcher_init(&server->launcher);
	il_persistence_load(server);
	il_osk_init(&server->osk);
	il_overview_init(&server->overview);
	il_config_init(&server->config, server);
	il_config_apply(&server->config);
	il_bluetooth_panel_init(&server->bluetooth_panel, server);
	il_network_panel_init(&server->network_panel, server);
	il_mixer_panel_init(&server->mixer_panel, server);
	il_power_panel_init(&server->power_panel, server);
	il_lockscreen_init(&server->lockscreen, server);
	il_widgets_init(&server->widgets, server);
	il_system_init(server);
	il_sensors_init(&server->sensors, server);
	il_gamepad_init(&server->gamepad, server);

	server->seat = wlr_seat_create(server->wl_display, "seat0");
	if (!server->seat) {
		wlr_log(WLR_ERROR, "Failed to create wlr_seat");
		return false;
	}

	server->text_input_mgr = wlr_text_input_manager_v3_create(server->wl_display);
	server->input_method_mgr = wlr_input_method_manager_v2_create(server->wl_display);
	server->virtual_keyboard_mgr = wlr_virtual_keyboard_manager_v1_create(server->wl_display);
	wlr_pointer_gestures_v1_create(server->wl_display);

	server->xdg_activation = wlr_xdg_activation_v1_create(server->wl_display);
	server->request_activate.notify = on_xdg_activation_request_activate;
	wl_signal_add(&server->xdg_activation->events.request_activate, &server->request_activate);

	server->cursor_shape_mgr = wlr_cursor_shape_manager_v1_create(server->wl_display, 1);
	server->tablet_mgr = wlr_tablet_v2_create(server->wl_display);
	server->idle_inhibit_mgr = wlr_idle_inhibit_v1_create(server->wl_display);
	if (server->idle_inhibit_mgr) {
		server->new_idle_inhibitor.notify = on_new_idle_inhibitor;
		wl_signal_add(&server->idle_inhibit_mgr->events.new_inhibitor,
				&server->new_idle_inhibitor);
	}

	il_output_init(server);
	il_xdg_shell_init(server);
	il_layer_shell_init(server);
	il_text_input_init(server);
	il_input_init(server);
	il_xwayland_init(server);

	server->socket = wl_display_add_socket_auto(server->wl_display);
	if (!server->socket) {
		wlr_log(WLR_ERROR, "Failed to add Wayland socket");
		return false;
	}

	if (!wlr_backend_start(server->backend)) {
		wlr_log(WLR_ERROR, "Failed to start wlr_backend");
		return false;
	}

	setenv("WAYLAND_DISPLAY", server->socket, true);
	setenv("XDG_CURRENT_DESKTOP", "Infiniland", false);
	/* Prefer server-side Infiniland chrome over duplicate GNOME/Qt CSD titlebars */
	setenv("GTK_CSD", "0", false);
	setenv("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1", false);
	setenv("MOZ_GTK_TITLEBAR_DECORATION", "none", false);
	il_screencast_init(&server->screencast, server);
	{
		pid_t p = fork();
		if (p == 0) {
			if (fork() == 0) {
				execl("/bin/sh", "/bin/sh", "-c",
						"command -v dbus-update-activation-environment >/dev/null 2>&1 && "
						"dbus-update-activation-environment --systemd WAYLAND_DISPLAY XDG_CURRENT_DESKTOP >/dev/null 2>&1; "
						"systemctl --user import-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP >/dev/null 2>&1; "
						"systemctl --user restart xdg-desktop-portal >/dev/null 2>&1",
						(void *)NULL);
				_exit(127);
			}
			_exit(0);
		} else if (p > 0) {
			waitpid(p, NULL, 0);
		}
	}
	wlr_log(WLR_INFO, "Infiniland running on WAYLAND_DISPLAY=%s", server->socket);
	server->running = true;
	return true;
}

void il_server_run(struct il_server *server, const char *startup_cmd)
{
	if (startup_cmd && startup_cmd[0] != '\0') {
		pid_t pid = fork();
		if (pid == 0) {
			execl("/bin/sh", "/bin/sh", "-c", startup_cmd, (void *)NULL);
			_exit(127);
		}
	}

	wl_display_run(server->wl_display);
}

void il_server_fini(struct il_server *server)
{
	server->running = false;
	il_persistence_save(server);
	il_config_fini(&server->config);
	il_screencast_fini(&server->screencast);
	il_whiteboard_fini(&server->whiteboard);
	il_launcher_fini(&server->launcher);
	il_osk_fini(&server->osk);
	il_system_fini(server);
	il_gamepad_fini(&server->gamepad);
	il_sensors_fini(&server->sensors);
	il_widgets_fini(&server->widgets);
	il_lockscreen_fini(&server->lockscreen);
	il_bluetooth_panel_fini(&server->bluetooth_panel);
	il_network_panel_fini(&server->network_panel);
	il_mixer_panel_fini(&server->mixer_panel);
	il_power_panel_fini(&server->power_panel);
	il_xwayland_fini(server);
	il_background_fini();
	il_render_clear_fx_cache();
	il_font_fini();

	if (server->wl_display) {
		wl_display_destroy_clients(server->wl_display);
	}

	il_input_fini(server);

	if (server->wl_display) {
		wl_list_remove(&server->new_output.link);
		wl_list_remove(&server->new_xdg_toplevel.link);
		wl_list_remove(&server->new_xdg_popup.link);
		wl_list_remove(&server->new_xdg_toplevel_decoration.link);
		wl_list_remove(&server->new_layer_surface.link);
		wl_list_remove(&server->request_activate.link);
		wl_list_remove(&server->new_surface.link);
		wl_list_remove(&server->text_input_relay.new_text_input.link);
		wl_list_remove(&server->text_input_relay.new_input_method.link);
		if (server->idle_inhibit_mgr && server->new_idle_inhibitor.link.next) {
			wl_list_remove(&server->new_idle_inhibitor.link);
		}
		wl_display_destroy(server->wl_display);
		server->wl_display = NULL;
	}
}
