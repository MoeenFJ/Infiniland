#ifndef INFINILAND_OUTPUT_H
#define INFINILAND_OUTPUT_H

#include <stdbool.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

struct il_server;
struct wlr_output;

struct il_output {
	struct wl_list link; /* il_server.outputs */
	struct il_server *server;
	struct wlr_output *wlr_output;

	/* Screen-space layer-shell lists indexed by zwlr_layer_shell_v1_layer (0..3) */
	struct wl_list layers[4];

	bool needs_frame;
	bool has_pending_transform;
	enum wl_output_transform pending_transform;
	struct timespec last_frame;

	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

void il_output_init(struct il_server *server);
void il_output_schedule_frame(struct il_output *output);
void il_outputs_damage_all(struct il_server *server);
struct il_output *il_output_primary(struct il_server *server);
void il_output_logical_size(struct il_output *output, int *w, int *h);
void il_output_rotate_cw(struct il_output *output);

#endif
