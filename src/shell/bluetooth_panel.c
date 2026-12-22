#include "infiniland/bluetooth_panel.h"
#include "infiniland/font.h"
#include "infiniland/network_panel.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"

#include <fcntl.h>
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

#define BT_POLL_MS 10000

static void hud_button_rect(int vp_w, double *px, double *py, double *pw, double *ph)
{
	*pw = 212.0;
	*ph = 30.0;
	*px = (double)vp_w - *pw - 14.0;
	*py = 150.0;
}

static bool hud_button_visible(const struct il_server *server, int vp_w)
{
	return il_server_hud_visible(server) &&
	       !server->whiteboard.ink_mode &&
	       !server->launcher.open &&
	       !server->power_panel.open &&
	       !server->network_panel.open &&
	       vp_w >= 460;
}

static void panel_geometry(int vp_w, int vp_h, struct wlr_box *panel,
		struct wlr_box *list_box)
{
	int pw = (vp_w > 680) ? 560 : (vp_w - 36);
	int ph = (vp_h > 620) ? 468 : (vp_h - 96);
	if (pw < 300) pw = vp_w - 16;
	if (ph < 260) ph = vp_h - 40;

	panel->x = (vp_w - pw) / 2;
	panel->y = (vp_h - ph) / 2 - 12;
	if (panel->y < 18) panel->y = 18;
	panel->width = pw;
	panel->height = ph;

	*list_box = (struct wlr_box){
		.x = panel->x + 18,
		.y = panel->y + 70,
		.width = pw - 36,
		.height = ph - 102,
	};
}

static const char *map_bt_kind(const char *icon)
{
	if (!icon || icon[0] == '\0') return "BT";
	if (strstr(icon, "audio") || strstr(icon, "head")) return "AUDIO";
	if (strstr(icon, "keyboard")) return "KBD";
	if (strstr(icon, "mouse")) return "MOUSE";
	if (strstr(icon, "gaming") || strstr(icon, "joypad")) return "PAD";
	if (strstr(icon, "phone")) return "PHONE";
	if (strstr(icon, "computer")) return "PC";
	return "BT";
}

static int cmp_device(const void *pa, const void *pb)
{
	const struct il_bt_device *a = pa;
	const struct il_bt_device *b = pb;
	if (a->connected != b->connected) {
		return a->connected ? -1 : 1;
	}
	if (a->paired != b->paired) {
		return a->paired ? -1 : 1;
	}
	return strcasecmp(a->name, b->name);
}

static bool busctl_bool_is_true(const char *s)
{
	return (s && (strstr(s, "true") != NULL));
}

static void parse_worker_output(struct il_bluetooth_panel *p, const char *buf)
{
	struct il_bt_device new_devs[IL_BT_MAX_DEVICES];
	size_t new_cnt = 0;

	p->has_adapter = false;
	p->discovering = false;
	p->connected_count = 0;
	p->first_connected[0] = '\0';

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

		if (strncmp(row, "BT_ADAPTER:", 11) == 0) {
			p->has_adapter = (strcmp(row + 11, "none") != 0 && row[11] != '\0');
		} else if (strncmp(row, "BT_POWER:", 9) == 0) {
			p->powered = busctl_bool_is_true(row + 9);
		} else if (strncmp(row, "BT_SCAN:", 8) == 0) {
			p->discovering = busctl_bool_is_true(row + 8);
		} else if (strncmp(row, "DEV:", 4) == 0 && new_cnt < IL_BT_MAX_DEVICES) {
			/* DEV:<path>|<addr>|<name>|<pair>|<trust>|<conn>|<icon> */
			char *s = row + 4;
			char *p1 = strchr(s, '|');
			char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
			char *p6 = strrchr(s, '|');
			if (p1 && p2 && p6 && p6 > p2) {
				*p6 = '\0';
				const char *icon = p6 + 1;
				char *p5 = strrchr(s, '|');
				char *p4 = NULL;
				char *p3 = NULL;
				if (p5 && p5 > p2) {
					*p5 = '\0';
					p4 = strrchr(s, '|');
				}
				if (p4 && p4 > p2) {
					*p4 = '\0';
					p3 = strrchr(s, '|');
				}
				if (p3 && p3 > p2) {
					*p1 = '\0';
					*p2 = '\0';
					*p3 = '\0';
					const char *path = s;
					const char *addr = p1 + 1;
					const char *name = p2 + 1;
					const char *pair_s = p3 + 1;
					const char *trus_s = p4 + 1;
					const char *conn_s = p5 + 1;

					struct il_bt_device *d = &new_devs[new_cnt++];
					memset(d, 0, sizeof(*d));
					snprintf(d->path, sizeof(d->path), "%.95s", path);
					snprintf(d->address, sizeof(d->address), "%.23s", addr);
					snprintf(d->name, sizeof(d->name), "%.63s",
							(name[0] != '\0') ? name : addr);
					snprintf(d->kind, sizeof(d->kind), "%.15s", map_bt_kind(icon));
					d->paired = busctl_bool_is_true(pair_s);
					d->trusted = busctl_bool_is_true(trus_s);
					d->connected = busctl_bool_is_true(conn_s);
					if (d->connected) {
						if (p->connected_count == 0) {
							snprintf(p->first_connected, sizeof(p->first_connected),
									"%.63s", d->name);
						}
						p->connected_count++;
					}
				}
			}
		} else if (strncmp(row, "ERR:", 4) == 0 && row[4] != '\0') {
			snprintf(p->status_msg, sizeof(p->status_msg), "%.95s", row + 4);
		}

		if (!eol) break;
		line = eol + 1;
	}

	if (new_cnt > 1) {
		qsort(new_devs, new_cnt, sizeof(new_devs[0]), cmp_device);
	}
	memcpy(p->devices, new_devs, sizeof(new_devs));
	p->device_count = new_cnt;
}

static void cleanup_worker(struct il_bluetooth_panel *p)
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
	struct il_bluetooth_panel *p = data;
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

static void start_worker(struct il_bluetooth_panel *p, const char *op,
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
			"ADAPTER=$(busctl tree --list org.bluez 2>/dev/null | grep -E '^/org/bluez/hci[0-9]+$' | head -n1)\n"
			"if [ -z \"$ADAPTER\" ]; then\n"
			"  echo \"BT_ADAPTER:none\"\n"
			"  exit 0\n"
			"fi\n"
			"case \"$IL_OP\" in\n"
			"  power_on)\n"
			"    command -v rfkill >/dev/null 2>&1 && rfkill unblock bluetooth >/dev/null 2>&1 || true\n"
			"    OUT=$(busctl set-property org.bluez \"$ADAPTER\" org.bluez.Adapter1 Powered b true 2>&1) || echo \"ERR:$OUT\"\n"
			"    ;;\n"
			"  power_off)\n"
			"    OUT=$(busctl set-property org.bluez \"$ADAPTER\" org.bluez.Adapter1 Powered b false 2>&1) || echo \"ERR:$OUT\"\n"
			"    ;;\n"
			"  scan)\n"
			"    OUT=$(busctl call org.bluez \"$ADAPTER\" org.bluez.Adapter1 StartDiscovery 2>&1) || echo \"ERR:$OUT\"\n"
			"    sleep 4\n"
			"    busctl call org.bluez \"$ADAPTER\" org.bluez.Adapter1 StopDiscovery >/dev/null 2>&1 || true\n"
			"    ;;\n"
			"  bt_connect)\n"
			"    if [ \"$IL_ARG2\" != \"1\" ]; then\n"
			"      OUT=$(busctl call org.bluez \"$IL_ARG1\" org.bluez.Device1 Pair 2>&1) || echo \"ERR:$OUT\"\n"
			"    fi\n"
			"    busctl set-property org.bluez \"$IL_ARG1\" org.bluez.Device1 Trusted b true >/dev/null 2>&1 || true\n"
			"    OUT=$(busctl call org.bluez \"$IL_ARG1\" org.bluez.Device1 Connect 2>&1) || echo \"ERR:$OUT\"\n"
			"    ;;\n"
			"  bt_disconnect)\n"
			"    OUT=$(busctl call org.bluez \"$IL_ARG1\" org.bluez.Device1 Disconnect 2>&1) || echo \"ERR:$OUT\"\n"
			"    ;;\n"
			"  bt_remove)\n"
			"    OUT=$(busctl call org.bluez \"$ADAPTER\" org.bluez.Adapter1 RemoveDevice o \"$IL_ARG1\" 2>&1) || echo \"ERR:$OUT\"\n"
			"    ;;\n"
			"esac\n"
			"echo \"BT_ADAPTER:$ADAPTER\"\n"
			"echo \"BT_POWER:$(busctl get-property org.bluez \"$ADAPTER\" org.bluez.Adapter1 Powered 2>/dev/null)\"\n"
			"echo \"BT_SCAN:$(busctl get-property org.bluez \"$ADAPTER\" org.bluez.Adapter1 Discovering 2>/dev/null)\"\n"
			"busctl tree --list org.bluez 2>/dev/null | grep -E \"^${ADAPTER}/dev_[0-9A-Fa-f_]+$\" | while read -r d; do\n"
			"  ADDR=$(busctl get-property org.bluez \"$d\" org.bluez.Device1 Address 2>/dev/null | sed 's/^s \"\\(.*\\)\"$/\\1/')\n"
			"  NAME=$(busctl get-property org.bluez \"$d\" org.bluez.Device1 Alias 2>/dev/null | sed 's/^s \"\\(.*\\)\"$/\\1/')\n"
			"  [ -z \"$NAME\" ] && NAME=\"$ADDR\"\n"
			"  PAIR=$(busctl get-property org.bluez \"$d\" org.bluez.Device1 Paired 2>/dev/null)\n"
			"  TRUS=$(busctl get-property org.bluez \"$d\" org.bluez.Device1 Trusted 2>/dev/null)\n"
			"  CONN=$(busctl get-property org.bluez \"$d\" org.bluez.Device1 Connected 2>/dev/null)\n"
			"  ICON=$(busctl get-property org.bluez \"$d\" org.bluez.Device1 Icon 2>/dev/null | sed 's/^s \"\\(.*\\)\"$/\\1/')\n"
			"  printf 'DEV:%s|%s|%s|%s|%s|%s|%s\\n' \"$d\" \"$ADDR\" \"$NAME\" \"$PAIR\" \"$TRUS\" \"$CONN\" \"$ICON\"\n"
			"done\n";
		execl("/bin/sh", "/bin/sh", "-c", script, (void *)NULL);
		_exit(127);
	}

	close(fds[1]);
	p->pipe_fd = fds[0];
	p->worker_pid = pid;
	p->read_len = 0;
	p->busy = true;
	if (status_text && status_text[0] != '\0') {
		snprintf(p->status_msg, sizeof(p->status_msg), "%.95s", status_text);
	}
	p->pipe_source = wl_event_loop_add_fd(p->server->wl_event_loop,
			p->pipe_fd, WL_EVENT_READABLE, on_worker_pipe, p);
	il_outputs_damage_all(p->server);
}

static int on_poll_timer(void *data)
{
	struct il_bluetooth_panel *p = data;
	if (!p->busy) {
		start_worker(p, "poll", NULL, NULL, NULL);
	}
	wl_event_source_timer_update(p->poll_timer, BT_POLL_MS);
	return 0;
}

void il_bluetooth_panel_init(struct il_bluetooth_panel *panel, struct il_server *server)
{
	memset(panel, 0, sizeof(*panel));
	panel->server = server;
	panel->pipe_fd = -1;
	panel->worker_pid = -1;
	panel->poll_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_poll_timer, panel);
	wl_event_source_timer_update(panel->poll_timer, 700);
}

void il_bluetooth_panel_fini(struct il_bluetooth_panel *panel)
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

void il_bluetooth_panel_refresh(struct il_server *server, bool scan)
{
	start_worker(&server->bluetooth_panel, scan ? "scan" : "poll",
			NULL, NULL, scan ? "Scanning Bluetooth..." : NULL);
}

void il_bluetooth_panel_toggle(struct il_server *server)
{
	struct il_bluetooth_panel *p = &server->bluetooth_panel;
	p->open = !p->open;
	p->scroll_y = 0.0;
	if (p->open) {
		il_network_panel_close(server);
		il_bluetooth_panel_refresh(server, false);
	}
	il_outputs_damage_all(server);
}

void il_bluetooth_panel_close(struct il_server *server)
{
	struct il_bluetooth_panel *p = &server->bluetooth_panel;
	if (p->open) {
		p->open = false;
		il_outputs_damage_all(server);
	}
}

void il_bluetooth_panel_scroll(struct il_server *server, double dy)
{
	struct il_bluetooth_panel *p = &server->bluetooth_panel;
	if (!p->open) {
		return;
	}
	p->scroll_y -= dy;
	if (p->scroll_y < 0.0) p->scroll_y = 0.0;
	if (p->scroll_y > p->max_scroll_y) p->scroll_y = p->max_scroll_y;
	il_outputs_damage_all(server);
}

bool il_bluetooth_panel_button_hit_test(struct il_server *server, int vp_w,
		double sx, double sy)
{
	if (!hud_button_visible(server, vp_w)) {
		return false;
	}
	double px, py, pw, ph;
	hud_button_rect(vp_w, &px, &py, &pw, &ph);
	return (sx >= px && sx <= px + pw && sy >= py && sy <= py + ph);
}

bool il_bluetooth_panel_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_bluetooth_panel *p = &server->bluetooth_panel;
	if (!p->open) {
		return false;
	}
	struct wlr_box panel, list_box;
	panel_geometry(vp_w, vp_h, &panel, &list_box);

	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_bluetooth_panel_close(server);
		return true;
	}

	/* Header buttons: [BT: ON/OFF] [SCAN] [X] */
	double hy = (double)panel.y + 12.0;
	double hh = 28.0;
	double close_x = (double)panel.x + (double)panel.width - 42.0;
	double scan_x = close_x - 68.0;
	double radio_x = scan_x - 94.0;
	if (sy >= hy && sy <= hy + hh) {
		if (sx >= close_x && sx <= close_x + 28.0) {
			il_bluetooth_panel_close(server);
			return true;
		}
		if (sx >= scan_x && sx <= scan_x + 62.0 && p->has_adapter && p->powered) {
			il_bluetooth_panel_refresh(server, true);
			return true;
		}
		if (sx >= radio_x && sx <= radio_x + 88.0 && p->has_adapter) {
			start_worker(p, p->powered ? "power_off" : "power_on", NULL, NULL,
					p->powered ? "Disabling Bluetooth..." : "Enabling Bluetooth...");
			return true;
		}
		return true;
	}

	/* Device list rows */
	if (sx >= list_box.x && sx <= list_box.x + list_box.width &&
	    sy >= list_box.y && sy <= list_box.y + list_box.height) {
		const double row_h = 46.0;
		const double gap = 6.0;
		for (size_t i = 0; i < p->device_count; i++) {
			double ry = (double)list_box.y + (double)i * (row_h + gap) - p->scroll_y;
			if (sy >= ry && sy <= ry + row_h) {
				const struct il_bt_device *d = &p->devices[i];
				char msg[96];
				double forget_x = (double)list_box.x + (double)list_box.width - 160.0;
				double forget_end = forget_x + 58.0;
				if (d->paired && sx >= forget_x && sx <= forget_end) {
					snprintf(msg, sizeof(msg), "Removing %.48s...", d->name);
					start_worker(p, "bt_remove", d->path, NULL, msg);
				} else if (d->connected) {
					snprintf(msg, sizeof(msg), "Disconnecting %.48s...", d->name);
					start_worker(p, "bt_disconnect", d->path, NULL, msg);
				} else {
					snprintf(msg, sizeof(msg), "Connecting to %.48s...", d->name);
					start_worker(p, "bt_connect", d->path, d->paired ? "1" : "0", msg);
				}
				return true;
			}
		}
		return true;
	}

	return true;
}

void il_bluetooth_panel_render_hud_button(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w)
{
	struct il_server *server = output->server;
	if (!hud_button_visible(server, vp_w)) {
		return;
	}
	const struct il_bluetooth_panel *p = &server->bluetooth_panel;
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

	/* Small geometric Bluetooth icon on left */
	struct wlr_render_color bcol = (!p->has_adapter || !p->powered)
		? muted
		: (p->connected_count > 0
			? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.98f}
			: fg);
	double ix = px + 15.0, iy = py + 7.0;
	il_render_add_rect(pass, output->wlr_output, ix + 3.0, iy, 2.2, 16.0, bcol);
	il_render_add_rect(pass, output->wlr_output, ix + 5.0, iy + 2.0, 4.0, 2.2, bcol);
	il_render_add_rect(pass, output->wlr_output, ix + 7.0, iy + 4.0, 2.2, 3.0, bcol);
	il_render_add_rect(pass, output->wlr_output, ix, iy + 6.5, 9.0, 2.2, bcol);
	il_render_add_rect(pass, output->wlr_output, ix + 7.0, iy + 8.5, 2.2, 3.0, bcol);
	il_render_add_rect(pass, output->wlr_output, ix + 5.0, iy + 11.5, 4.0, 2.2, bcol);

	char lbl[36];
	if (!p->has_adapter) {
		snprintf(lbl, sizeof(lbl), "NO BT");
	} else if (!p->powered) {
		snprintf(lbl, sizeof(lbl), "BT OFF");
	} else if (p->connected_count > 1) {
		snprintf(lbl, sizeof(lbl), "%.10s +%zu", p->first_connected,
				p->connected_count - 1);
	} else if (p->connected_count == 1) {
		snprintf(lbl, sizeof(lbl), "%.14s", p->first_connected);
	} else {
		snprintf(lbl, sizeof(lbl), "BLUETOOTH");
	}
	il_font_draw(pass, output->wlr_output, lbl, px + 32.0, py + 9.0, 1.45, 118.0, fg);

	/* Right pill badge showing active count / state */
	double vx = px + pw - 50.0;
	double vy = py + 5.0;
	struct wlr_render_color vbg = (!p->has_adapter || !p->powered)
		? (struct wlr_render_color){0.22f, 0.16f, 0.20f, 0.90f}
		: (p->connected_count > 0
			? (struct wlr_render_color){acc.r * 0.45f, acc.g * 0.45f, acc.b * 0.45f, 0.94f}
			: (light
				? (struct wlr_render_color){fmaxf(0.0f, hbg.r - 0.08f), fmaxf(0.0f, hbg.g - 0.08f), fmaxf(0.0f, hbg.b - 0.08f), 0.90f}
				: (struct wlr_render_color){0.15f, 0.19f, 0.27f, 0.90f}));
	struct wlr_render_color vfg = (!p->has_adapter || !p->powered)
		? (struct wlr_render_color){0.86f, 0.56f, 0.62f, 0.92f}
		: (p->connected_count > 0
			? (struct wlr_render_color){0.98f, 0.99f, 1.0f, 1.0f}
			: muted);
	char badge[24];
	if (!p->has_adapter || !p->powered) {
		snprintf(badge, sizeof(badge), "OFF");
	} else if (p->connected_count > 0) {
		snprintf(badge, sizeof(badge), "%zu", p->connected_count);
	} else {
		snprintf(badge, sizeof(badge), "ON");
	}
	il_render_add_rect(pass, output->wlr_output, vx, vy, 42.0, 20.0, vbg);
	il_font_draw(pass, output->wlr_output, badge, vx + 10.0, vy + 5.0, 1.35, 30.0, vfg);
}

void il_bluetooth_panel_render(struct wlr_render_pass *pass,
		struct il_output *output, int vp_w, int vp_h)
{
	struct il_bluetooth_panel *p = &output->server->bluetooth_panel;
	if (!p->open) {
		return;
	}

	il_render_add_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			(struct wlr_render_color){0.02f, 0.03f, 0.05f, 0.58f});

	struct wlr_box panel, list_box;
	panel_geometry(vp_w, vp_h, &panel, &list_box);

	struct il_color hbg = output->server->config.hud_bg_color;
	bool light = (0.299f * hbg.r + 0.587f * hbg.g + 0.114f * hbg.b) > 0.55f;
	il_render_add_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height,
			(struct wlr_render_color){hbg.r, hbg.g, hbg.b, 0.96f});
	il_render_add_outline(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height,
			1.5, light
				? (struct wlr_render_color){0.35f, 0.34f, 0.30f, 0.45f}
				: (struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.95f});

	il_font_draw(pass, output->wlr_output, "BLUETOOTH",
			panel.x + 18, panel.y + 18, 2.0, 180.0,
			(struct wlr_render_color){0.86f, 0.91f, 0.98f, 1.0f});

	/* Header buttons */
	double hy = (double)panel.y + 12.0;
	double hh = 28.0;
	double close_x = (double)panel.x + (double)panel.width - 42.0;
	double scan_x = close_x - 68.0;
	double radio_x = scan_x - 94.0;

	il_render_add_rect(pass, output->wlr_output, radio_x, hy, 88.0, hh,
			p->powered ? (struct wlr_render_color){0.15f, 0.34f, 0.46f, 0.95f}
			           : (struct wlr_render_color){0.34f, 0.18f, 0.22f, 0.95f});
	il_font_draw(pass, output->wlr_output, p->powered ? "BT: ON" : "BT: OFF",
			radio_x + 10.0, hy + 9.0, 1.45, 72.0,
			(struct wlr_render_color){0.92f, 0.96f, 1.0f, 1.0f});

	il_render_add_rect(pass, output->wlr_output, scan_x, hy, 62.0, hh,
			(struct wlr_render_color){0.14f, 0.18f, 0.25f, 0.95f});
	il_font_draw(pass, output->wlr_output, (p->busy || p->discovering) ? "..." : "SCAN",
			scan_x + 12.0, hy + 9.0, 1.45, 48.0,
			(struct wlr_render_color){0.82f, 0.90f, 1.0f, 1.0f});

	il_render_add_rect(pass, output->wlr_output, close_x, hy, 28.0, hh,
			(struct wlr_render_color){0.22f, 0.14f, 0.18f, 0.95f});
	il_font_draw(pass, output->wlr_output, "X",
			close_x + 9.0, hy + 8.0, 1.6, 14.0,
			(struct wlr_render_color){0.96f, 0.62f, 0.66f, 1.0f});

	il_font_draw(pass, output->wlr_output, "PAIRED & NEARBY DEVICES",
			list_box.x, list_box.y - 18, 1.4, (double)list_box.width,
			(struct wlr_render_color){0.62f, 0.72f, 0.88f, 0.95f});

	const double row_h = 46.0, gap = 6.0;
	double content_h = (double)p->device_count * (row_h + gap);
	p->max_scroll_y = fmax(0.0, content_h - (double)list_box.height);
	if (p->scroll_y > p->max_scroll_y) p->scroll_y = p->max_scroll_y;

	pixman_region32_t clip;
	const pixman_region32_t *prev = il_render_push_clip(output->wlr_output, &clip,
			list_box.x, list_box.y, list_box.width, list_box.height);
	if (!p->has_adapter) {
		il_font_draw(pass, output->wlr_output, "No Bluetooth adapter detected",
				list_box.x + 8, list_box.y + 12, 1.5, (double)list_box.width - 16.0,
				(struct wlr_render_color){0.65f, 0.72f, 0.84f, 0.85f});
	} else if (p->device_count == 0) {
		il_font_draw(pass, output->wlr_output,
				p->powered ? "No devices found (tap SCAN)" : "Bluetooth is off",
				list_box.x + 8, list_box.y + 12, 1.5, (double)list_box.width - 16.0,
				(struct wlr_render_color){0.65f, 0.72f, 0.84f, 0.85f});
	}

	for (size_t i = 0; i < p->device_count; i++) {
		double ry = (double)list_box.y + (double)i * (row_h + gap) - p->scroll_y;
		if (ry + row_h <= list_box.y || ry >= list_box.y + list_box.height) {
			continue;
		}
		const struct il_bt_device *d = &p->devices[i];
		struct wlr_render_color rbg = d->connected
			? (struct wlr_render_color){0.14f, 0.25f, 0.32f, 0.94f}
			: (struct wlr_render_color){0.12f, 0.15f, 0.21f, 0.88f};
		il_render_add_rect(pass, output->wlr_output, list_box.x, ry, list_box.width, row_h, rbg);
		if (d->connected) {
			il_render_add_rect(pass, output->wlr_output, list_box.x, ry, 4.0, row_h,
					(struct wlr_render_color){0.35f, 0.88f, 0.86f, 0.95f});
		} else if (d->paired) {
			il_render_add_rect(pass, output->wlr_output, list_box.x, ry, 3.0, row_h,
					(struct wlr_render_color){0.42f, 0.64f, 0.94f, 0.85f});
		}

		char n_lbl[32];
		snprintf(n_lbl, sizeof(n_lbl), "%.28s", d->name);
		il_font_draw(pass, output->wlr_output, n_lbl, list_box.x + 12.0, ry + 8.0,
				1.55, (double)list_box.width - 180.0,
				(struct wlr_render_color){0.94f, 0.97f, 1.0f, 1.0f});

		char meta[48];
		snprintf(meta, sizeof(meta), "%.10s  %.22s", d->kind, d->address);
		il_font_draw(pass, output->wlr_output, meta, list_box.x + 12.0, ry + 27.0,
				1.2, (double)list_box.width - 180.0,
				(struct wlr_render_color){0.64f, 0.72f, 0.84f, 0.90f});

		if (d->paired) {
			double fx = (double)list_box.x + (double)list_box.width - 160.0;
			il_render_add_rect(pass, output->wlr_output, fx, ry + 11.0, 58.0, 24.0,
					(struct wlr_render_color){0.24f, 0.16f, 0.20f, 0.92f});
			il_font_draw(pass, output->wlr_output, "FORGET", fx + 6.0, ry + 18.0,
					1.15, 50.0, (struct wlr_render_color){0.92f, 0.66f, 0.70f, 0.95f});
		}

		const char *act = d->connected ? "DISCONNECT" : (d->paired ? "CONNECT" : "PAIR");
		struct wlr_render_color acol = d->connected
			? (struct wlr_render_color){0.35f, 0.90f, 0.58f, 0.95f}
			: (struct wlr_render_color){0.55f, 0.78f, 0.96f, 0.95f};
		il_font_draw(pass, output->wlr_output, act,
				(double)list_box.x + (double)list_box.width - 94.0, ry + 16.0, 1.35, 88.0, acol);
	}
	il_render_pop_clip(&clip, prev);

	if (p->status_msg[0] != '\0') {
		il_font_draw(pass, output->wlr_output, p->status_msg,
				panel.x + 18.0, panel.y + panel.height - 22.0, 1.35,
				(double)panel.width - 36.0,
				(struct wlr_render_color){0.72f, 0.86f, 0.98f, 0.95f});
	}
}
