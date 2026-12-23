#ifndef INFINILAND_MIXER_PANEL_H
#define INFINILAND_MIXER_PANEL_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct il_output;
struct il_server;
struct wl_event_source;
struct wlr_render_pass;

#define IL_MIXER_MAX_ITEMS 16

enum il_mixer_kind {
	IL_MIXER_SINK = 0,
	IL_MIXER_SOURCE = 1,
	IL_MIXER_STREAM = 2,
};

struct il_mixer_item {
	uint32_t id;
	enum il_mixer_kind kind;
	char name[64];
	int percent;
	bool muted;
	bool is_default;
};

struct il_mixer_panel {
	struct il_server *server;
	bool open;
	bool busy;
	double open_anim; /* 0..1 smooth fade/slide */

	struct il_mixer_item sinks[IL_MIXER_MAX_ITEMS];
	int sink_count;
	struct il_mixer_item sources[IL_MIXER_MAX_ITEMS];
	int source_count;
	struct il_mixer_item streams[IL_MIXER_MAX_ITEMS];
	int stream_count;

	int drag_kind; /* -1 none, else enum il_mixer_kind */
	int drag_idx;
	char status_msg[96];

	int pipe_fd;
	pid_t worker_pid;
	struct wl_event_source *pipe_source;
	struct wl_event_source *poll_timer;
	char read_buf[8192];
	size_t read_len;
};

void il_mixer_panel_init(struct il_mixer_panel *p, struct il_server *server);
void il_mixer_panel_fini(struct il_mixer_panel *p);

void il_mixer_panel_open(struct il_server *server);
void il_mixer_panel_close(struct il_server *server);
void il_mixer_panel_toggle(struct il_server *server);
bool il_mixer_panel_tick(struct il_server *server, double dt);

bool il_mixer_panel_handle_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_mixer_panel_handle_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_mixer_panel_handle_up(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

void il_mixer_panel_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
