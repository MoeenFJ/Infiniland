#include "infiniland/server.h"
#include "infiniland/layer.h"
#include "infiniland/output.h"
#include "infiniland/view.h"

#include <stdlib.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>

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
	wlr_subcompositor_create(server->wl_display);
	wlr_data_device_manager_create(server->wl_display);

	if (wlr_renderer_get_texture_formats(server->renderer, WLR_BUFFER_CAP_DMABUF)) {
		wlr_linux_dmabuf_v1_create_with_renderer(server->wl_display, 4, server->renderer);
	}

	server->output_layout = wlr_output_layout_create(server->wl_display);
	wlr_xdg_output_manager_v1_create(server->wl_display, server->output_layout);

	wl_list_init(&server->outputs);
	wl_list_init(&server->views);

	il_canvas_init(&server->canvas);

	server->seat = wlr_seat_create(server->wl_display, "seat0");
	if (!server->seat) {
		wlr_log(WLR_ERROR, "Failed to create wlr_seat");
		return false;
	}

	server->text_input_mgr = wlr_text_input_manager_v3_create(server->wl_display);
	server->virtual_keyboard_mgr = wlr_virtual_keyboard_manager_v1_create(server->wl_display);

	il_output_init(server);
	il_xdg_shell_init(server);
	il_layer_shell_init(server);
	il_input_init(server);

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
	il_input_fini(server);
	if (server->wl_display) {
		wl_display_destroy_clients(server->wl_display);
		wl_display_destroy(server->wl_display);
	}
}
