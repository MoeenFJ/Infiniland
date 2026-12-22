#include "infiniland/network_panel.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/font.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <pixman.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>

#define NET_POLL_MS 10000

static void hud_button_rect(int vp_w, double *px, double *py, double *pw, double *ph)
{
	*pw = 212.0;
	*ph = 30.0;
	*px = (double)vp_w - *pw - 14.0;
	*py = 114.0;
}

static bool hud_button_visible(const struct il_server *server, int vp_w)
{
	return il_server_hud_visible(server) &&
	       !server->whiteboard.ink_mode &&
	       !server->launcher.open &&
	       !server->power_panel.open &&
	       !server->bluetooth_panel.open &&
	       vp_w >= 460;
}

static void panel_geometry(int vp_w, int vp_h, struct wlr_box *panel,
		bool *split_cols, struct wlr_box *wifi_box, struct wlr_box *vpn_box)
{
	int pw = (vp_w > 860) ? 740 : (vp_w - 36);
	int ph = (vp_h > 640) ? 468 : (vp_h - 96);
	if (pw < 300) pw = vp_w - 16;
	if (ph < 260) ph = vp_h - 40;

	panel->x = (vp_w - pw) / 2;
	panel->y = (vp_h - ph) / 2 - 12;
	if (panel->y < 18) panel->y = 18;
	panel->width = pw;
	panel->height = ph;

	int body_top = panel->y + 52;
	int body_bot = panel->y + panel->height - 32;
	int body_h = body_bot - body_top;
	int gap = 14;

	*split_cols = (pw >= 580);
	if (*split_cols) {
		int left_w = (pw - 36 - gap) * 57 / 100;
		int right_w = (pw - 36 - gap) - left_w;
		*wifi_box = (struct wlr_box){
			.x = panel->x + 18,
			.y = body_top + 22,
			.width = left_w,
			.height = body_h - 22,
		};
		*vpn_box = (struct wlr_box){
			.x = wifi_box->x + left_w + gap,
			.y = body_top + 22,
			.width = right_w,
			.height = body_h - 22,
		};
	} else {
		int top_h = (body_h - 48) * 58 / 100;
		int bot_h = (body_h - 48) - top_h;
		*wifi_box = (struct wlr_box){
			.x = panel->x + 14,
			.y = body_top + 22,
			.width = pw - 28,
			.height = top_h,
		};
		*vpn_box = (struct wlr_box){
			.x = panel->x + 14,
			.y = wifi_box->y + top_h + 26,
			.width = pw - 28,
			.height = bot_h,
		};
	}
}

static int cmp_wifi(const void *pa, const void *pb)
{
	const struct il_wifi_entry *a = pa;
	const struct il_wifi_entry *b = pb;
	if (a->active != b->active) {
		return a->active ? -1 : 1;
	}
	if (a->saved != b->saved) {
		return a->saved ? -1 : 1;
	}
	if (a->signal != b->signal) {
		return (a->signal > b->signal) ? -1 : 1;
	}
	return strcasecmp(a->ssid, b->ssid);
}

static void parse_worker_output(struct il_network_panel *p, const char *buf)
{
	struct il_wifi_entry new_wifis[IL_NET_MAX_WIFI];
	size_t new_wifi_cnt = 0;
	struct il_vpn_entry new_vpns[IL_NET_MAX_VPN];
	size_t new_vpn_cnt = 0;
	char saved_wifis[IL_NET_MAX_WIFI][64];
	size_t saved_cnt = 0;

	p->active_ssid[0] = '\0';
	p->any_vpn_active = false;

	const char *line = buf;
	while (*line != '\0') {
		const char *eol = strchr(line, '\n');
		size_t len = eol ? (size_t)(eol - line) : strlen(line);
		char row[512];
		if (len >= sizeof(row)) len = sizeof(row) - 1;
		memcpy(row, line, len);
		row[len] = '\0';
		if (len > 0 && row[len - 1] == '\r') {
			row[--len] = '\0';
		}

		if (strncmp(row, "WIFI_RADIO:", 11) == 0) {
			p->wifi_enabled = (strncasecmp(row + 11, "enabled", 7) == 0);
		} else if (strncmp(row, "CON:", 4) == 0) {
			char *s = row + 4;
			char *c2 = strrchr(s, ':');
			if (c2) {
				*c2 = '\0';
				const char *dev = c2 + 1;
				char *c1 = strrchr(s, ':');
				if (c1) {
					*c1 = '\0';
					const char *type = c1 + 1;
					const char *name = s;
					if (strcmp(type, "802-11-wireless") == 0 &&
					    name[0] != '\0' && saved_cnt < IL_NET_MAX_WIFI) {
						snprintf(saved_wifis[saved_cnt++],
								sizeof(saved_wifis[0]), "%.63s", name);
					} else if ((strcmp(type, "vpn") == 0 ||
					            strcmp(type, "wireguard") == 0) &&
					           name[0] != '\0' && new_vpn_cnt < IL_NET_MAX_VPN) {
						struct il_vpn_entry *v = &new_vpns[new_vpn_cnt++];
						memset(v, 0, sizeof(*v));
						snprintf(v->name, sizeof(v->name), "%.63s", name);
						snprintf(v->type, sizeof(v->type), "%s",
								(strcmp(type, "wireguard") == 0) ? "WG" : "VPN");
						v->active = (dev[0] != '\0' && strcmp(dev, "--") != 0);
						if (v->active) {
							snprintf(v->detail, sizeof(v->detail), "%.47s", dev);
							p->any_vpn_active = true;
						}
					}
				}
			}
		} else if (strncmp(row, "WNET:", 5) == 0) {
			char *s = row + 5;
			char *c_in = strchr(s, ':');
			char *c_sec = strrchr(s, ':');
			if (c_in && c_sec && c_sec > c_in) {
				*c_sec = '\0';
				const char *sec = c_sec + 1;
				char *c_sig = strrchr(s, ':');
				if (c_sig && c_sig > c_in) {
					*c_sig = '\0';
					const char *sig_s = c_sig + 1;
					*c_in = '\0';
					bool active = (strchr(s, '*') != NULL);
					const char *ssid = c_in + 1;
					int sig = atoi(sig_s);

					if (ssid[0] != '\0') {
						bool dup = false;
						for (size_t i = 0; i < new_wifi_cnt; i++) {
							if (strcmp(new_wifis[i].ssid, ssid) == 0) {
								if (active) new_wifis[i].active = true;
								if (sig > new_wifis[i].signal) new_wifis[i].signal = sig;
								dup = true;
								break;
							}
						}
						if (!dup && new_wifi_cnt < IL_NET_MAX_WIFI) {
							struct il_wifi_entry *w = &new_wifis[new_wifi_cnt++];
							memset(w, 0, sizeof(*w));
							snprintf(w->ssid, sizeof(w->ssid), "%.63s", ssid);
							w->signal = sig;
							w->active = active;
							snprintf(w->security, sizeof(w->security), "%.23s",
									(sec[0] && strcmp(sec, "--") != 0) ? sec : "OPEN");
						}
						if (active) {
							snprintf(p->active_ssid, sizeof(p->active_ssid), "%.63s", ssid);
						}
					}
				}
			}
		} else if (strncmp(row, "TS:", 3) == 0) {
			const char *body = row + 3;
			const char *bar = strchr(body, '|');
			const char *ip = bar ? (bar + 1) : "";
			if (new_vpn_cnt < IL_NET_MAX_VPN) {
				struct il_vpn_entry *v = &new_vpns[new_vpn_cnt++];
				memset(v, 0, sizeof(*v));
				snprintf(v->name, sizeof(v->name), "Tailscale");
				snprintf(v->type, sizeof(v->type), "TS");
				v->is_tailscale = true;
				v->active = (ip[0] != '\0');
				if (v->active) {
					snprintf(v->detail, sizeof(v->detail), "%.47s", ip);
					p->any_vpn_active = true;
				}
			}
		} else if (strncmp(row, "ERR:", 4) == 0 && row[4] != '\0') {
			snprintf(p->status_msg, sizeof(p->status_msg), "%.95s", row + 4);
		}

		if (!eol) break;
		line = eol + 1;
	}

	for (size_t i = 0; i < new_wifi_cnt; i++) {
		for (size_t k = 0; k < saved_cnt; k++) {
			if (strcmp(new_wifis[i].ssid, saved_wifis[k]) == 0) {
				new_wifis[i].saved = true;
				break;
			}
		}
	}
	if (new_wifi_cnt > 1) {
		qsort(new_wifis, new_wifi_cnt, sizeof(new_wifis[0]), cmp_wifi);
	}

	memcpy(p->wifis, new_wifis, sizeof(new_wifis));
	p->wifi_count = new_wifi_cnt;
	memcpy(p->vpns, new_vpns, sizeof(new_vpns));
	p->vpn_count = new_vpn_cnt;
}

static void cleanup_worker(struct il_network_panel *p)
{
	if (p->pipe_source) {
		wl_event_source_remove(p->pipe_source);
		p->pipe_source = NULL;
	}
	if (p->pipe_fd >= 0) {
		close(p->pipe_fd);
		p->pipe_fd = -1;
	}
	if (p->worker_pid > 0) {
		waitpid(p->worker_pid, NULL, 0);
		p->worker_pid = -1;
	}
	p->busy = false;
}

static int on_worker_pipe(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_network_panel *p = data;
	for (;;) {
		size_t avail = sizeof(p->read_buf) - 1 - p->read_len;
		if (avail == 0) {
			break;
		}
		ssize_t n = read(fd, p->read_buf + p->read_len, avail);
		if (n > 0) {
			p->read_len += (size_t)n;
			continue;
		}
		if (n == 0) {
			p->read_buf[p->read_len] = '\0';
			p->status_msg[0] = '\0';
			parse_worker_output(p, p->read_buf);
			cleanup_worker(p);
			il_outputs_damage_all(p->server);
			return 0;
		}
		break;
	}
	return 0;
}

static void start_worker(struct il_network_panel *p, const char *op,
		const char *arg1, const char *arg2, const char *status_text)
{
	if (p->busy) {
		if (p->worker_pid > 0) {
			kill(p->worker_pid, SIGTERM);
		}
		cleanup_worker(p);
	}

	int fds[2];
	if (pipe(fds) != 0) {
		return;
	}
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);

	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return;
	}

	if (pid == 0) {
		close(fds[0]);
		dup2(fds[1], STDOUT_FILENO);
		close(fds[1]);
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}

		setenv("IL_OP", op ? op : "poll", 1);
		setenv("IL_ARG1", arg1 ? arg1 : "", 1);
		setenv("IL_ARG2", arg2 ? arg2 : "", 1);

		const char *script =
			"RESCAN=no\n"
			"case \"$IL_OP\" in\n"
			"  scan) RESCAN=yes ;;\n"
			"  wifi_on) OUT=$(nmcli radio wifi on 2>&1) || echo \"ERR:$OUT\"; RESCAN=yes ;;\n"
			"  wifi_off) OUT=$(nmcli radio wifi off 2>&1) || echo \"ERR:$OUT\" ;;\n"
			"  wifi_connect)\n"
			"    if [ -n \"$IL_ARG2\" ]; then\n"
			"      OUT=$(nmcli dev wifi connect \"$IL_ARG1\" password \"$IL_ARG2\" 2>&1) || echo \"ERR:$OUT\"\n"
			"    else\n"
			"      OUT=$(nmcli dev wifi connect \"$IL_ARG1\" 2>&1) || echo \"ERR:$OUT\"\n"
			"    fi ;;\n"
			"  con_up) OUT=$(nmcli con up id \"$IL_ARG1\" 2>&1) || echo \"ERR:$OUT\" ;;\n"
			"  con_down) OUT=$(nmcli con down id \"$IL_ARG1\" 2>&1) || echo \"ERR:$OUT\" ;;\n"
			"  ts_up) OUT=$(tailscale up 2>&1) || echo \"ERR:$OUT\" ;;\n"
			"  ts_down) OUT=$(tailscale down 2>&1) || echo \"ERR:$OUT\" ;;\n"
			"esac\n"
			"echo \"WIFI_RADIO:$(nmcli -t -f WIFI general 2>/dev/null)\"\n"
			"nmcli -t -f NAME,TYPE,DEVICE con show 2>/dev/null | sed 's/^/CON:/'\n"
			"nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY dev wifi list --rescan \"$RESCAN\" 2>/dev/null | sed 's/^/WNET:/'\n"
			"if command -v tailscale >/dev/null 2>&1; then\n"
			"  TS_IP=$(tailscale ip -4 2>/dev/null | head -n1)\n"
			"  TS_ST=$(tailscale status --peers=false 2>/dev/null | head -n1)\n"
			"  echo \"TS:$TS_ST|$TS_IP\"\n"
			"fi\n";
		execl("/bin/sh", "/bin/sh", "-c", script, (void *)NULL);
		_exit(127);
	}

	close(fds[1]);
	p->pipe_fd = fds[0];
	p->worker_pid = pid;
	p->read_len = 0;
	p->busy = true;
	if (status_text && status_text[0] != '\0') {
		snprintf(p->status_msg, sizeof(p->status_msg), "%s", status_text);
	}
	p->pipe_source = wl_event_loop_add_fd(p->server->wl_event_loop,
			p->pipe_fd, WL_EVENT_READABLE, on_worker_pipe, p);
	il_outputs_damage_all(p->server);
}

static int on_poll_timer(void *data)
{
	struct il_network_panel *p = data;
	if (!p->busy) {
		start_worker(p, "poll", NULL, NULL, NULL);
	}
	wl_event_source_timer_update(p->poll_timer, NET_POLL_MS);
	return 0;
}

void il_network_panel_init(struct il_network_panel *panel, struct il_server *server)
{
	memset(panel, 0, sizeof(*panel));
	panel->server = server;
	panel->pipe_fd = -1;
	panel->worker_pid = -1;
	panel->wifi_enabled = true;
	panel->poll_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_poll_timer, panel);
	wl_event_source_timer_update(panel->poll_timer, 500);
}

void il_network_panel_fini(struct il_network_panel *panel)
{
	if (panel->poll_timer) {
		wl_event_source_remove(panel->poll_timer);
		panel->poll_timer = NULL;
	}
	if (panel->worker_pid > 0) {
		kill(panel->worker_pid, SIGTERM);
	}
	cleanup_worker(panel);
}

void il_network_panel_refresh(struct il_server *server, bool rescan)
{
	start_worker(&server->network_panel, rescan ? "scan" : "poll",
			NULL, NULL, rescan ? "Scanning Wi-Fi..." : NULL);
}

void il_network_panel_toggle(struct il_server *server)
{
	struct il_network_panel *p = &server->network_panel;
	p->open = !p->open;
	p->wifi_scroll_y = 0.0;
	p->vpn_scroll_y = 0.0;
	p->prompt_active = false;
	p->password_len = 0;
	p->password[0] = '\0';
	if (p->open) {
		il_bluetooth_panel_close(server);
		il_network_panel_refresh(server, true);
	}
	il_outputs_damage_all(server);
}

void il_network_panel_close(struct il_server *server)
{
	struct il_network_panel *p = &server->network_panel;
	if (p->open || p->prompt_active) {
		p->open = false;
		p->prompt_active = false;
		p->password_len = 0;
		p->password[0] = '\0';
		il_outputs_damage_all(server);
	}
}

void il_network_panel_scroll(struct il_server *server, int vp_w, int vp_h,
		double sx, double dy)
{
	struct il_network_panel *p = &server->network_panel;
	if (!p->open) {
		return;
	}
	struct wlr_box panel, wifi_box, vpn_box;
	bool split = false;
	panel_geometry(vp_w, vp_h, &panel, &split, &wifi_box, &vpn_box);
	if (sx >= vpn_box.x && sx <= vpn_box.x + vpn_box.width) {
		p->vpn_scroll_y -= dy;
		if (p->vpn_scroll_y < 0.0) p->vpn_scroll_y = 0.0;
		if (p->vpn_scroll_y > p->vpn_max_scroll_y) p->vpn_scroll_y = p->vpn_max_scroll_y;
	} else {
		p->wifi_scroll_y -= dy;
		if (p->wifi_scroll_y < 0.0) p->wifi_scroll_y = 0.0;
		if (p->wifi_scroll_y > p->wifi_max_scroll_y) p->wifi_scroll_y = p->wifi_max_scroll_y;
	}
	il_outputs_damage_all(server);
}

bool il_network_panel_button_hit_test(struct il_server *server, int vp_w,
		double sx, double sy)
{
	if (!hud_button_visible(server, vp_w)) {
		return false;
	}
	double px, py, pw, ph;
	hud_button_rect(vp_w, &px, &py, &pw, &ph);
	return (sx >= px && sx <= px + pw && sy >= py && sy <= py + ph);
}

static void submit_wifi_password(struct il_server *server)
{
	struct il_network_panel *p = &server->network_panel;
	if (!p->prompt_active) {
		return;
	}
	char ssid[64];
	char pass[64];
	snprintf(ssid, sizeof(ssid), "%s", p->prompt_ssid);
	snprintf(pass, sizeof(pass), "%s", p->password);
	p->prompt_active = false;
	p->password_len = 0;
	p->password[0] = '\0';
	il_osk_builtin_close(server);
	char msg[96];
	snprintf(msg, sizeof(msg), "Connecting to %.48s...", ssid);
	start_worker(p, "wifi_connect", ssid, pass, msg);
}

bool il_network_panel_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_network_panel *p = &server->network_panel;
	if (!p->open) {
		return false;
	}
	struct wlr_box panel, wifi_box, vpn_box;
	bool split = false;
	panel_geometry(vp_w, vp_h, &panel, &split, &wifi_box, &vpn_box);

	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_network_panel_close(server);
		return true;
	}

	/* Header buttons: [WIFI ON/OFF] [SCAN] [X] */
	double hy = (double)panel.y + 12.0;
	double hh = 28.0;
	double close_x = (double)panel.x + (double)panel.width - 42.0;
	double scan_x = close_x - 68.0;
	double radio_x = scan_x - 102.0;
	if (sy >= hy && sy <= hy + hh) {
		if (sx >= close_x && sx <= close_x + 28.0) {
			il_network_panel_close(server);
			return true;
		}
		if (sx >= scan_x && sx <= scan_x + 62.0) {
			il_network_panel_refresh(server, true);
			return true;
		}
		if (sx >= radio_x && sx <= radio_x + 96.0) {
			start_worker(p, p->wifi_enabled ? "wifi_off" : "wifi_on", NULL, NULL,
					p->wifi_enabled ? "Disabling Wi-Fi..." : "Enabling Wi-Fi...");
			return true;
		}
		return true;
	}

	/* Inline password prompt bar if active */
	if (p->prompt_active) {
		double bar_y = (double)panel.y + (double)panel.height - 46.0;
		if (sy >= bar_y && sy <= bar_y + 36.0) {
			double join_x = (double)panel.x + (double)panel.width - 146.0;
			double cancel_x = (double)panel.x + (double)panel.width - 78.0;
			if (sx >= cancel_x && sx <= cancel_x + 62.0) {
				p->prompt_active = false;
				p->password_len = 0;
				p->password[0] = '\0';
				il_osk_builtin_close(server);
				il_outputs_damage_all(server);
			} else if (sx >= join_x && sx < cancel_x) {
				submit_wifi_password(server);
			} else if (!server->osk.open) {
				il_osk_builtin_toggle(server);
			}
			return true;
		}
	}

	/* Wi-Fi rows */
	if (sx >= wifi_box.x && sx <= wifi_box.x + wifi_box.width &&
	    sy >= wifi_box.y && sy <= wifi_box.y + wifi_box.height) {
		const double row_h = 42.0;
		const double gap = 6.0;
		for (size_t i = 0; i < p->wifi_count; i++) {
			double ry = (double)wifi_box.y + (double)i * (row_h + gap) - p->wifi_scroll_y;
			if (sy >= ry && sy <= ry + row_h) {
				const struct il_wifi_entry *w = &p->wifis[i];
				char msg[96];
				if (w->active) {
					snprintf(msg, sizeof(msg), "Disconnecting %.48s...", w->ssid);
					start_worker(p, "con_down", w->ssid, NULL, msg);
				} else if (w->saved || strcmp(w->security, "OPEN") == 0) {
					snprintf(msg, sizeof(msg), "Connecting to %.48s...", w->ssid);
					start_worker(p, "wifi_connect", w->ssid, NULL, msg);
				} else {
					p->prompt_active = true;
					snprintf(p->prompt_ssid, sizeof(p->prompt_ssid), "%s", w->ssid);
					p->password_len = 0;
					p->password[0] = '\0';
					if (!server->osk.open) {
						il_osk_builtin_toggle(server);
					}
					il_outputs_damage_all(server);
				}
				return true;
			}
		}
		return true;
	}

	/* VPN rows */
	if (sx >= vpn_box.x && sx <= vpn_box.x + vpn_box.width &&
	    sy >= vpn_box.y && sy <= vpn_box.y + vpn_box.height) {
		const double row_h = 44.0;
		const double gap = 6.0;
		for (size_t i = 0; i < p->vpn_count; i++) {
			double ry = (double)vpn_box.y + (double)i * (row_h + gap) - p->vpn_scroll_y;
			if (sy >= ry && sy <= ry + row_h) {
				const struct il_vpn_entry *v = &p->vpns[i];
				char msg[96];
				snprintf(msg, sizeof(msg), "%s %.48s...",
						v->active ? "Disconnecting" : "Connecting", v->name);
				if (v->is_tailscale) {
					start_worker(p, v->active ? "ts_down" : "ts_up", NULL, NULL, msg);
				} else {
					start_worker(p, v->active ? "con_down" : "con_up", v->name, NULL, msg);
				}
				return true;
			}
		}
		return true;
	}

	return true;
}

bool il_network_panel_handle_key(struct il_server *server, uint32_t keycode,
		const char *utf8)
{
	struct il_network_panel *p = &server->network_panel;
	if (!p->open || !p->prompt_active) {
		return false;
	}
	if (keycode == KEY_ESC) {
		p->prompt_active = false;
		p->password_len = 0;
		p->password[0] = '\0';
		il_osk_builtin_close(server);
		il_outputs_damage_all(server);
		return true;
	}
	if (keycode == KEY_BACKSPACE) {
		if (p->password_len > 0) {
			p->password[--p->password_len] = '\0';
			il_outputs_damage_all(server);
		}
		return true;
	}
	if (keycode == KEY_ENTER || keycode == KEY_KPENTER) {
		submit_wifi_password(server);
		return true;
	}
	if (utf8 && (unsigned char)utf8[0] >= 0x20 && utf8[0] < 0x7f) {
		for (size_t i = 0; utf8[i] != '\0' && p->password_len + 1 < sizeof(p->password); i++) {
			if ((unsigned char)utf8[i] >= 0x20 && utf8[i] < 0x7f) {
				p->password[p->password_len++] = utf8[i];
				p->password[p->password_len] = '\0';
			}
		}
		il_outputs_damage_all(server);
		return true;
	}
	return true;
}

bool il_network_panel_handle_osk_key(struct il_server *server,
		const char *label, uint32_t linux_keycode)
{
	if (!server->network_panel.open || !server->network_panel.prompt_active) {
		return false;
	}
	if (linux_keycode == KEY_BACKSPACE || linux_keycode == KEY_ENTER) {
		return il_network_panel_handle_key(server, linux_keycode, NULL);
	}
	if (linux_keycode == KEY_SPACE) {
		return il_network_panel_handle_key(server, linux_keycode, " ");
	}
	if (label && strlen(label) == 1) {
		return il_network_panel_handle_key(server, linux_keycode, label);
	}
	return true;
}

void il_network_panel_render_hud_button(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	struct il_server *server = output->server;
	if (!hud_button_visible(server, vp_w)) {
		return;
	}
	const struct il_network_panel *p = &server->network_panel;
	double px, py, pw, ph;
	hud_button_rect(vp_w, &px, &py, &pw, &ph);

	struct il_color hbg = server->config.hud_bg_color;
	struct il_color acc = server->config.accent_color;
	bool light = (0.299f * hbg.r + 0.587f * hbg.g + 0.114f * hbg.b) > 0.55f;
	struct wlr_render_color fg = light
		? (struct wlr_render_color){0.14f, 0.14f, 0.16f, 0.98f}
		: (struct wlr_render_color){0.92f, 0.95f, 1.0f, 0.96f};
	struct wlr_render_color muted = light
		? (struct wlr_render_color){0.36f, 0.34f, 0.30f, 0.90f}
		: (struct wlr_render_color){0.64f, 0.72f, 0.84f, 0.88f};
	struct wlr_render_color border = light
		? (struct wlr_render_color){0.35f, 0.34f, 0.30f, 0.45f}
		: (struct wlr_render_color){0.28f, 0.34f, 0.45f, 0.85f};
	il_render_add_rect(pass, output->wlr_output, px, py, pw, ph,
			(struct wlr_render_color){hbg.r, hbg.g, hbg.b, hbg.a});
	il_render_add_outline(pass, output->wlr_output, px, py, pw, ph, 1.2,
			p->open ? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.95f}
			        : border);

	/* 3 rising Wi-Fi bars on the left */
	bool online = (p->wifi_enabled && p->active_ssid[0] != '\0');
	struct wlr_render_color wcol = !p->wifi_enabled
		? (struct wlr_render_color){0.88f, 0.40f, 0.44f, 0.95f}
		: (online ? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.95f}
		          : muted);
	double ix = px + 11.0, base_y = py + 21.0;
	il_render_add_rect(pass, output->wlr_output, ix, base_y - 5.0, 3.0, 5.0, wcol);
	il_render_add_rect(pass, output->wlr_output, ix + 5.0, base_y - 9.0, 3.0, 9.0, wcol);
	il_render_add_rect(pass, output->wlr_output, ix + 10.0, base_y - 13.0, 3.0, 13.0, wcol);

	const char *lbl = !p->wifi_enabled ? "WIFI OFF"
		: (p->active_ssid[0] ? p->active_ssid : "NETWORK");
	char short_lbl[18];
	snprintf(short_lbl, sizeof(short_lbl), "%.14s", lbl);
	il_font_draw(pass, output->wlr_output, short_lbl, px + 32.0, py + 9.0, 1.45, 118.0, fg);

	/* Right VPN status pill */
	double vx = px + pw - 50.0;
	double vy = py + 5.0;
	struct wlr_render_color vbg = p->any_vpn_active
		? (struct wlr_render_color){0.16f, 0.44f, 0.32f, 0.92f}
		: (light
			? (struct wlr_render_color){fmaxf(0.0f, hbg.r - 0.08f), fmaxf(0.0f, hbg.g - 0.08f), fmaxf(0.0f, hbg.b - 0.08f), 0.90f}
			: (struct wlr_render_color){0.15f, 0.19f, 0.27f, 0.90f});
	struct wlr_render_color vfg = p->any_vpn_active
		? (struct wlr_render_color){0.42f, 0.96f, 0.66f, 1.0f}
		: muted;
	il_render_add_rect(pass, output->wlr_output, vx, vy, 42.0, 20.0, vbg);
	il_font_draw(pass, output->wlr_output, "VPN", vx + 8.0, vy + 5.0, 1.35, 32.0, vfg);
}

void il_network_panel_render(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	struct il_network_panel *p = &output->server->network_panel;
	if (!p->open) {
		return;
	}

	il_render_add_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			(struct wlr_render_color){0.02f, 0.03f, 0.05f, 0.58f});

	struct wlr_box panel, wifi_box, vpn_box;
	bool split = false;
	panel_geometry(vp_w, vp_h, &panel, &split, &wifi_box, &vpn_box);

	struct il_color hbg = output->server->config.hud_bg_color;
	bool light = (0.299f * hbg.r + 0.587f * hbg.g + 0.114f * hbg.b) > 0.55f;
	il_render_add_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height,
			(struct wlr_render_color){hbg.r, hbg.g, hbg.b, 0.96f});
	il_render_add_outline(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height,
			1.5, light
				? (struct wlr_render_color){0.35f, 0.34f, 0.30f, 0.45f}
				: (struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.95f});

	il_font_draw(pass, output->wlr_output, "NETWORK & VPN",
			panel.x + 18, panel.y + 18, 2.0, 210.0,
			light
				? (struct wlr_render_color){0.14f, 0.14f, 0.16f, 1.0f}
				: (struct wlr_render_color){0.86f, 0.91f, 0.98f, 1.0f});

	/* Header buttons */
	double hy = (double)panel.y + 12.0;
	double hh = 28.0;
	double close_x = (double)panel.x + (double)panel.width - 42.0;
	double scan_x = close_x - 68.0;
	double radio_x = scan_x - 102.0;

	il_render_add_rect(pass, output->wlr_output, radio_x, hy, 96.0, hh,
			p->wifi_enabled ? (struct wlr_render_color){0.16f, 0.38f, 0.42f, 0.95f}
			                : (struct wlr_render_color){0.34f, 0.18f, 0.22f, 0.95f});
	il_font_draw(pass, output->wlr_output, p->wifi_enabled ? "WIFI: ON" : "WIFI: OFF",
			radio_x + 10.0, hy + 9.0, 1.45, 80.0,
			(struct wlr_render_color){0.92f, 0.96f, 1.0f, 1.0f});

	il_render_add_rect(pass, output->wlr_output, scan_x, hy, 62.0, hh,
			(struct wlr_render_color){0.14f, 0.18f, 0.25f, 0.95f});
	il_font_draw(pass, output->wlr_output, p->busy ? "..." : "SCAN",
			scan_x + 12.0, hy + 9.0, 1.45, 48.0,
			(struct wlr_render_color){0.82f, 0.90f, 1.0f, 1.0f});

	il_render_add_rect(pass, output->wlr_output, close_x, hy, 28.0, hh,
			(struct wlr_render_color){0.22f, 0.14f, 0.18f, 0.95f});
	il_font_draw(pass, output->wlr_output, "X",
			close_x + 9.0, hy + 8.0, 1.6, 14.0,
			(struct wlr_render_color){0.96f, 0.62f, 0.66f, 1.0f});

	/* Section labels */
	il_font_draw(pass, output->wlr_output, "WI-FI NETWORKS",
			wifi_box.x, wifi_box.y - 18, 1.4, (double)wifi_box.width,
			(struct wlr_render_color){0.62f, 0.72f, 0.88f, 0.95f});
	il_font_draw(pass, output->wlr_output, "VPNS & TAILSCALE",
			vpn_box.x, vpn_box.y - 18, 1.4, (double)vpn_box.width,
			(struct wlr_render_color){0.62f, 0.72f, 0.88f, 0.95f});

	/* Wi-Fi list (clipped) */
	const double wrow_h = 42.0, wgap = 6.0;
	double w_content = (double)p->wifi_count * (wrow_h + wgap);
	p->wifi_max_scroll_y = fmax(0.0, w_content - (double)wifi_box.height);
	if (p->wifi_scroll_y > p->wifi_max_scroll_y) p->wifi_scroll_y = p->wifi_max_scroll_y;

	pixman_region32_t wclip;
	const pixman_region32_t *prev = il_render_push_clip(output->wlr_output, &wclip,
			wifi_box.x, wifi_box.y, wifi_box.width, wifi_box.height);
	if (p->wifi_count == 0) {
		il_font_draw(pass, output->wlr_output,
				p->wifi_enabled ? "No networks found" : "Wi-Fi radio is off",
				wifi_box.x + 8, wifi_box.y + 12, 1.5, (double)wifi_box.width - 16.0,
				(struct wlr_render_color){0.65f, 0.72f, 0.84f, 0.85f});
	}
	for (size_t i = 0; i < p->wifi_count; i++) {
		double ry = (double)wifi_box.y + (double)i * (wrow_h + wgap) - p->wifi_scroll_y;
		if (ry + wrow_h <= wifi_box.y || ry >= wifi_box.y + wifi_box.height) {
			continue;
		}
		const struct il_wifi_entry *w = &p->wifis[i];
		il_render_add_rect(pass, output->wlr_output, wifi_box.x, ry, wifi_box.width, wrow_h,
				w->active ? (struct wlr_render_color){0.14f, 0.24f, 0.28f, 0.94f}
				          : (struct wlr_render_color){0.12f, 0.15f, 0.21f, 0.88f});
		if (w->active) {
			il_render_add_rect(pass, output->wlr_output, wifi_box.x, ry, 4.0, wrow_h,
					(struct wlr_render_color){0.35f, 0.88f, 0.86f, 0.95f});
		}
		char s_lbl[26];
		snprintf(s_lbl, sizeof(s_lbl), "%.22s", w->ssid);
		il_font_draw(pass, output->wlr_output, s_lbl, wifi_box.x + 12.0, ry + 7.0,
				1.55, (double)wifi_box.width - 96.0,
				(struct wlr_render_color){0.94f, 0.97f, 1.0f, 1.0f});

		char meta[40];
		snprintf(meta, sizeof(meta), "%s %d%%",
				w->security[0] ? w->security : "OPEN", w->signal);
		il_font_draw(pass, output->wlr_output, meta, wifi_box.x + 12.0, ry + 25.0,
				1.2, (double)wifi_box.width - 104.0,
				(struct wlr_render_color){0.64f, 0.72f, 0.84f, 0.90f});

		const char *act = w->active ? "CONNECTED" : (w->saved ? "JOIN" : "CONNECT");
		struct wlr_render_color acol = w->active
			? (struct wlr_render_color){0.35f, 0.90f, 0.58f, 0.95f}
			: (struct wlr_render_color){0.55f, 0.78f, 0.96f, 0.95f};
		il_font_draw(pass, output->wlr_output, act,
				wifi_box.x + wifi_box.width - 86.0, ry + 14.0, 1.35, 80.0, acol);
	}
	il_render_pop_clip(&wclip, prev);

	/* VPN list (clipped) */
	const double vrow_h = 44.0, vgap = 6.0;
	double v_content = (double)p->vpn_count * (vrow_h + vgap);
	p->vpn_max_scroll_y = fmax(0.0, v_content - (double)vpn_box.height);
	if (p->vpn_scroll_y > p->vpn_max_scroll_y) p->vpn_scroll_y = p->vpn_max_scroll_y;

	pixman_region32_t vclip;
	prev = il_render_push_clip(output->wlr_output, &vclip,
			vpn_box.x, vpn_box.y, vpn_box.width, vpn_box.height);
	if (p->vpn_count == 0) {
		il_font_draw(pass, output->wlr_output, "No VPN profiles",
				vpn_box.x + 8, vpn_box.y + 12, 1.5, (double)vpn_box.width - 16.0,
				(struct wlr_render_color){0.65f, 0.72f, 0.84f, 0.85f});
	}
	for (size_t i = 0; i < p->vpn_count; i++) {
		double ry = (double)vpn_box.y + (double)i * (vrow_h + vgap) - p->vpn_scroll_y;
		if (ry + vrow_h <= vpn_box.y || ry >= vpn_box.y + vpn_box.height) {
			continue;
		}
		const struct il_vpn_entry *v = &p->vpns[i];
		il_render_add_rect(pass, output->wlr_output, vpn_box.x, ry, vpn_box.width, vrow_h,
				v->active ? (struct wlr_render_color){0.14f, 0.27f, 0.22f, 0.94f}
				          : (struct wlr_render_color){0.12f, 0.15f, 0.21f, 0.88f});
		if (v->active) {
			il_render_add_rect(pass, output->wlr_output, vpn_box.x, ry, 4.0, vrow_h,
					(struct wlr_render_color){0.35f, 0.90f, 0.58f, 0.95f});
		}

		char n_lbl[24];
		snprintf(n_lbl, sizeof(n_lbl), "%.20s", v->name);
		il_font_draw(pass, output->wlr_output, n_lbl, vpn_box.x + 12.0, ry + 8.0,
				1.5, (double)vpn_box.width - 68.0,
				(struct wlr_render_color){0.94f, 0.97f, 1.0f, 1.0f});

		char sub[36];
		if (v->active && v->detail[0] != '\0') {
			snprintf(sub, sizeof(sub), "%s  %s", v->type, v->detail);
		} else {
			snprintf(sub, sizeof(sub), "%s", v->type);
		}
		il_font_draw(pass, output->wlr_output, sub, vpn_box.x + 12.0, ry + 26.0,
				1.2, (double)vpn_box.width - 68.0,
				(struct wlr_render_color){0.64f, 0.72f, 0.84f, 0.90f});

		il_font_draw(pass, output->wlr_output, v->active ? "ON" : "OFF",
				vpn_box.x + vpn_box.width - 42.0, ry + 15.0, 1.45, 36.0,
				v->active ? (struct wlr_render_color){0.35f, 0.90f, 0.58f, 1.0f}
				          : (struct wlr_render_color){0.68f, 0.74f, 0.84f, 0.85f});
	}
	il_render_pop_clip(&vclip, prev);

	/* Password prompt overlay bar OR status footer */
	if (p->prompt_active) {
		double bar_y = (double)panel.y + (double)panel.height - 46.0;
		il_render_add_rect(pass, output->wlr_output, panel.x + 12.0, bar_y,
				(double)panel.width - 24.0, 36.0,
				(struct wlr_render_color){0.11f, 0.14f, 0.20f, 0.98f});
		il_render_add_outline(pass, output->wlr_output, panel.x + 12.0, bar_y,
				(double)panel.width - 24.0, 36.0, 1.2,
				(struct wlr_render_color){0.35f, 0.88f, 0.86f, 0.92f});

		char stars[68];
		size_t n = (p->password_len < 24) ? p->password_len : 24;
		for (size_t i = 0; i < n; i++) stars[i] = '*';
		stars[n] = '_';
		stars[n + 1] = '\0';

		char prompt_txt[128];
		snprintf(prompt_txt, sizeof(prompt_txt), "PASS (%.12s): %s", p->prompt_ssid, stars);
		il_font_draw(pass, output->wlr_output, prompt_txt,
				panel.x + 22.0, bar_y + 11.0, 1.45, (double)panel.width - 180.0,
				(struct wlr_render_color){0.94f, 0.97f, 1.0f, 1.0f});

		double join_x = (double)panel.x + (double)panel.width - 146.0;
		double cancel_x = (double)panel.x + (double)panel.width - 78.0;
		il_render_add_rect(pass, output->wlr_output, join_x, bar_y + 4.0, 60.0, 28.0,
				(struct wlr_render_color){0.18f, 0.44f, 0.36f, 0.95f});
		il_font_draw(pass, output->wlr_output, "JOIN", join_x + 12.0, bar_y + 12.0, 1.4, 42.0,
				(struct wlr_render_color){0.92f, 1.0f, 0.96f, 1.0f});
		il_render_add_rect(pass, output->wlr_output, cancel_x, bar_y + 4.0, 60.0, 28.0,
				(struct wlr_render_color){0.34f, 0.18f, 0.22f, 0.95f});
		il_font_draw(pass, output->wlr_output, "CANCEL", cancel_x + 6.0, bar_y + 12.0, 1.25, 50.0,
				(struct wlr_render_color){0.98f, 0.78f, 0.82f, 1.0f});
	} else if (p->status_msg[0] != '\0') {
		il_font_draw(pass, output->wlr_output, p->status_msg,
				panel.x + 18.0, panel.y + panel.height - 22.0, 1.35,
				(double)panel.width - 36.0,
				(struct wlr_render_color){0.72f, 0.86f, 0.98f, 0.95f});
	}
}
