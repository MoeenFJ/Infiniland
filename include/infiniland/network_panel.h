#ifndef INFINILAND_NETWORK_PANEL_H
#define INFINILAND_NETWORK_PANEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define IL_NET_MAX_WIFI 32
#define IL_NET_MAX_VPN 16

struct il_output;
struct il_server;
struct wl_event_source;
struct wlr_render_pass;

struct il_wifi_entry {
	char ssid[64];
	int signal;
	char security[24];
	bool active;
	bool saved;
};

struct il_vpn_entry {
	char name[64];
	char type[24];
	char detail[48];
	bool active;
	bool is_tailscale;
};

struct il_network_panel {
	struct il_server *server;
	bool open;

	bool wifi_enabled;
	char active_ssid[64];
	bool any_vpn_active;

	struct il_wifi_entry wifis[IL_NET_MAX_WIFI];
	size_t wifi_count;

	struct il_vpn_entry vpns[IL_NET_MAX_VPN];
	size_t vpn_count;

	double wifi_scroll_y;
	double wifi_max_scroll_y;
	double vpn_scroll_y;
	double vpn_max_scroll_y;

	bool prompt_active;
	char prompt_ssid[64];
	char password[64];
	size_t password_len;

	char status_msg[96];
	bool busy;

	int pipe_fd;
	struct wl_event_source *pipe_source;
	pid_t worker_pid;
	char read_buf[8192];
	size_t read_len;

	struct wl_event_source *poll_timer;
};

void il_network_panel_init(struct il_network_panel *panel, struct il_server *server);
void il_network_panel_fini(struct il_network_panel *panel);

void il_network_panel_toggle(struct il_server *server);
void il_network_panel_close(struct il_server *server);
void il_network_panel_refresh(struct il_server *server, bool rescan);

void il_network_panel_scroll(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy, double dy);

bool il_network_panel_button_hit_test(struct il_server *server, int vp_w,
		double sx, double sy);
bool il_network_panel_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

/* Returns true if the panel's Wi-Fi password prompt consumed the key/text. */
bool il_network_panel_handle_key(struct il_server *server, uint32_t keycode,
		const char *utf8);
bool il_network_panel_handle_osk_key(struct il_server *server,
		const char *label, uint32_t linux_keycode);

void il_network_panel_render_hud_button(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w);
void il_network_panel_render(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h);

#endif
