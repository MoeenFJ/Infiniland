#ifndef INFINILAND_LAYER_H
#define INFINILAND_LAYER_H

#include <stdbool.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct il_server;
struct il_output;
struct wlr_layer_surface_v1;

struct il_layer_surface {
	struct wl_list link; /* il_output.layers[layer] */
	struct il_server *server;
	struct il_output *output;
	struct wlr_layer_surface_v1 *layer_surface;

	struct wlr_box geo;
	bool mapped;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
};

void il_layer_shell_init(struct il_server *server);
void il_layer_arrange_output(struct il_output *output);
struct wlr_surface *il_layer_surface_at(struct il_output *output,
		double sx, double sy, double *sub_x, double *sub_y, bool overlay_only);

#endif
