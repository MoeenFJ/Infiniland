#ifndef INFINILAND_BLUETOOTH_PANEL_H
#define INFINILAND_BLUETOOTH_PANEL_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define IL_BT_MAX_DEVICES 48

struct il_output;
struct il_server;
struct wl_event_source;
struct wlr_render_pass;

struct il_bt_device {
	char path[96];
	char address[24];
	char name[64];
	char kind[16];
	bool paired;
	bool trusted;
	bool connected;
};

struct il_bluetooth_panel {
	struct il_server *server;
	bool open;

	bool has_adapter;
	bool powered;
	bool discovering;

	struct il_bt_device devices[IL_BT_MAX_DEVICES];
	size_t device_count;
	size_t connected_count;
	char first_connected[64];

	double scroll_y;
	double max_scroll_y;

	char status_msg[96];
	bool busy;

	int pipe_fd;
	struct wl_event_source *pipe_source;
	pid_t worker_pid;
	char read_buf[16384];
	size_t read_len;

	struct wl_event_source *poll_timer;
};

void il_bluetooth_panel_init(struct il_bluetooth_panel *panel, struct il_server *server);
void il_bluetooth_panel_fini(struct il_bluetooth_panel *panel);

void il_bluetooth_panel_toggle(struct il_server *server);
void il_bluetooth_panel_close(struct il_server *server);
void il_bluetooth_panel_refresh(struct il_server *server, bool scan);

void il_bluetooth_panel_scroll(struct il_server *server, double dy);

bool il_bluetooth_panel_button_hit_test(struct il_server *server, int vp_w,
		double sx, double sy);
bool il_bluetooth_panel_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

void il_bluetooth_panel_render_hud_button(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w);
void il_bluetooth_panel_render(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h);

#endif
