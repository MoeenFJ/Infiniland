#ifndef INFINILAND_SCREENCAST_H
#define INFINILAND_SCREENCAST_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct il_output;
struct il_server;
struct pw_core;
struct pw_loop;
struct pw_stream;
struct sd_bus;
struct sd_bus_message;
struct sd_bus_slot;
struct wl_event_source;
struct wlr_buffer;

struct il_screencast_session {
	char *path;
	struct sd_bus_slot *slot;
};

struct il_screencast {
	struct il_server *server;

	struct sd_bus *bus;
	struct sd_bus_slot *portal_slot;
	struct sd_bus_slot *screenshot_slot;
	struct wl_event_source *bus_ev;
	bool has_bus_name;

	struct pw_loop *pw_loop;
	struct pw_context *pw_context;
	struct pw_core *pw_core;
	struct pw_stream *pw_stream;
	struct wl_event_source *pw_ev;
	struct wl_event_source *frame_timer;
	void *pw_stream_hook; /* struct spa_hook * */

	uint32_t pw_node_id;
	bool streaming;
	int width;
	int height;
	int stride;
	uint32_t pw_format;
	bool format_negotiated;

	/* Reusable upright GPU buffer and CPU staging buffer for captured display */
	struct wlr_buffer *gpu_buf;
	int gpu_buf_w;
	int gpu_buf_h;
	uint8_t *frame_pixels;
	size_t frame_pixels_cap;
	bool has_frame;
	bool dirty;
	struct timespec last_capture;

	struct il_screencast_session session;
	struct sd_bus_message *pending_start;
	struct sd_bus_message *pending_screenshot;
	uint32_t screenshot_seq;
};

bool il_screencast_init(struct il_screencast *sc, struct il_server *server);
void il_screencast_fini(struct il_screencast *sc);

/* Returns true if the screencast backend needs a fresh frame capture on commit. */
bool il_screencast_needs_capture(const struct il_screencast *sc);

/*
 * Capture what is currently rendered on the primary display (rotated to upright
 * display orientation and scaled to logical viewport size) right after render
 * pass submission and before/around output commit.
 */
void il_screencast_on_output_frame(struct il_screencast *sc,
		struct il_output *output, struct wlr_buffer *src_buffer);

#endif
