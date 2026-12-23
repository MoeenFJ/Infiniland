#ifndef INFINILAND_OUTPUT_H
#define INFINILAND_OUTPUT_H

#include <stdbool.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wlr/types/wlr_damage_ring.h>

struct il_server;
struct wlr_output;

struct il_output {
	struct wl_list link; /* il_server.outputs */
	struct il_server *server;
	struct wlr_output *wlr_output;
	struct wlr_damage_ring damage_ring;

	/* Screen-space layer-shell lists indexed by zwlr_layer_shell_v1_layer (0..3) */
	struct wl_list layers[4];

	bool needs_frame;
	bool has_pending_transform;
	enum wl_output_transform pending_transform;
	double rot_fade; /* 0..1 brief rotation veil fade-out */
	struct timespec last_frame;

	struct wl_listener frame;
	struct wl_listener damage;
	struct wl_listener wlr_needs_frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

void il_output_init(struct il_server *server);
void il_output_schedule_frame(struct il_output *output);
void il_outputs_damage_all(struct il_server *server);
void il_output_damage_box(struct il_output *output,
		double lx, double ly, double lw, double lh);
void il_outputs_damage_box(struct il_server *server,
		double lx, double ly, double lw, double lh);
struct il_output *il_output_primary(struct il_server *server);
void il_output_logical_size(struct il_output *output, int *w, int *h);
void il_output_rotate_cw(struct il_output *output);
void il_output_set_transform(struct il_output *output, enum wl_output_transform transform);

#endif
