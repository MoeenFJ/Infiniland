#include "infiniland/mixer_panel.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/network_panel.h"
#include "infiniland/output.h"
#include "infiniland/power_panel.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/util.h"

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>

#define MIXER_POLL_MS 2500

static void panel_geometry(int vp_w, int vp_h, struct wlr_box *panel,
		bool *split_cols, struct wlr_box *dev_box, struct wlr_box *str_box)
{
	int pw = (vp_w >= 860) ? 740 : (vp_w - 32);
	if (pw > vp_w - 24) pw = vp_w - 24;
	if (pw < 300) pw = 300;
	int ph = (vp_h >= 600) ? 460 : (vp_h - 40);
	if (ph < 280) ph = 280;

	panel->x = (vp_w - pw) / 2;
	panel->y = (vp_h - ph) / 2;
	panel->width = pw;
	panel->height = ph;

	*split_cols = (pw >= 620);
	int top = panel->y + 72;
	int bot = panel->y + panel->height - 32;
	int h = bot - top;
	if (*split_cols) {
		int cw = (pw - 48) / 2;
		dev_box->x = panel->x + 16;
		dev_box->y = top;
		dev_box->width = cw;
		dev_box->height = h;
		str_box->x = dev_box->x + cw + 16;
		str_box->y = top;
		str_box->width = cw;
		str_box->height = h;
	} else {
		int half = (h - 32) / 2;
		dev_box->x = panel->x + 16;
		dev_box->y = top;
		dev_box->width = pw - 32;
		dev_box->height = half;
		str_box->x = panel->x + 16;
		str_box->y = top + half + 32;
		str_box->width = pw - 32;
		str_box->height = half;
	}
}

static void parse_wpctl_vol(const char *s, int *out_pct, bool *out_muted)
{
	const char *v = strstr(s, "vol:");
	if (!v) v = strstr(s, "Volume:");
	if (v) {
		while (*v && !isdigit((unsigned char)*v)) v++;
		double f = atof(v);
		*out_pct = il_clampi((int)llround(f * 100.0), 0, 150);
	}
	*out_muted = (strstr(s, "MUTED") != NULL);
}

static void parse_worker_output(struct il_mixer_panel *p, char *buf)
{
	p->sink_count = 0;
	p->source_count = 0;
	p->stream_count = 0;

	char *save = NULL;
	for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "SINK|", 5) == 0 && p->sink_count < IL_MIXER_MAX_ITEMS) {
			struct il_mixer_item *it = &p->sinks[p->sink_count++];
			memset(it, 0, sizeof(*it));
			it->kind = IL_MIXER_SINK;
			char *q = line + 5;
			it->id = (uint32_t)strtoul(q, &q, 10);
			if (*q == '|') q++;
			it->is_default = (*q == '1');
			char *n = strchr(q, '|');
			if (n) {
				n++;
				char *v = strchr(n, '|');
				if (v) {
					*v++ = '\0';
					parse_wpctl_vol(v, &it->percent, &it->muted);
				}
				snprintf(it->name, sizeof(it->name), "%s", il_trim_ws(n));
			}
		} else if (strncmp(line, "SRC|", 4) == 0 && p->source_count < IL_MIXER_MAX_ITEMS) {
			struct il_mixer_item *it = &p->sources[p->source_count++];
			memset(it, 0, sizeof(*it));
			it->kind = IL_MIXER_SOURCE;
			char *q = line + 4;
			it->id = (uint32_t)strtoul(q, &q, 10);
			if (*q == '|') q++;
			it->is_default = (*q == '1');
			char *n = strchr(q, '|');
			if (n) {
				n++;
				char *v = strchr(n, '|');
				if (v) {
					*v++ = '\0';
					parse_wpctl_vol(v, &it->percent, &it->muted);
				}
				snprintf(it->name, sizeof(it->name), "%s", il_trim_ws(n));
			}
		} else if (strncmp(line, "STR|", 4) == 0 && p->stream_count < IL_MIXER_MAX_ITEMS) {
			struct il_mixer_item *it = &p->streams[p->stream_count++];
			memset(it, 0, sizeof(*it));
			it->kind = IL_MIXER_STREAM;
			char *q = line + 4;
			it->id = (uint32_t)strtoul(q, &q, 10);
			char *n = strchr(q, '|');
			if (n) {
				n++;
				char *v = strchr(n, '|');
				if (v) {
					*v++ = '\0';
					parse_wpctl_vol(v, &it->percent, &it->muted);
				}
				snprintf(it->name, sizeof(it->name), "%s", il_trim_ws(n));
			}
		}
	}
}

static void cleanup_worker(struct il_mixer_panel *p)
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
		int st = 0;
		if (waitpid(p->worker_pid, &st, WNOHANG) == 0) {
			kill(p->worker_pid, SIGTERM);
		}
		p->worker_pid = -1;
	}
	p->busy = false;
}

static int on_worker_pipe(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_mixer_panel *p = data;
	for (;;) {
		size_t avail = sizeof(p->read_buf) - 1 - p->read_len;
		if (avail == 0) {
			char discard[256];
			ssize_t dn = read(fd, discard, sizeof(discard));
			if (dn > 0) continue;
			if (dn == 0) {
				p->read_buf[p->read_len] = '\0';
				parse_worker_output(p, p->read_buf);
				cleanup_worker(p);
				il_outputs_damage_all(p->server);
			}
			return 0;
		}
		ssize_t n = read(fd, p->read_buf + p->read_len, avail);
		if (n > 0) {
			p->read_len += (size_t)n;
			continue;
		}
		if (n == 0) {
			p->read_buf[p->read_len] = '\0';
			parse_worker_output(p, p->read_buf);
			cleanup_worker(p);
			il_outputs_damage_all(p->server);
			return 0;
		}
		break;
	}
	return 0;
}

static void start_poll_worker(struct il_mixer_panel *p)
{
	if (p->busy) {
		return;
	}
	int fds[2];
	if (il_pipe_nonblock_cloexec(fds) != 0) {
		return;
	}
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
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) {
			dup2(dn, STDERR_FILENO);
			close(dn);
		}
		const char *script =
			"wpctl status 2>/dev/null | awk '\n"
			"  /^Audio/ { audio=1; next }\n"
			"  /^Video|^Settings/ { audio=0; sec=\"\"; next }\n"
			"  !audio { next }\n"
			"  /Sinks:/ { sec=\"SINK\"; next }\n"
			"  /Sources:/ { sec=\"SRC\"; next }\n"
			"  /Streams:/ { sec=\"STR\"; next }\n"
			"  /Devices:|Filters:/ { sec=\"\"; next }\n"
			"  sec==\"SINK\" || sec==\"SRC\" {\n"
			"    if ($0 ~ /[0-9]+\\./) {\n"
			"      def = ($0 ~ /\\*/) ? 1 : 0;\n"
			"      line = $0; gsub(/^[[:space:]│├└─*]+/, \"\", line);\n"
			"      id = line; sub(/\\..*/, \"\", id);\n"
			"      rest = line; sub(/^[0-9]+\\.[[:space:]]*/, \"\", rest);\n"
			"      vol = \"\"; if (match(rest, /\\[vol:[^]]+\\]/)) { vol = substr(rest, RSTART, RLENGTH); rest = substr(rest, 1, RSTART-1); }\n"
			"      gsub(/[[:space:]]+$/, \"\", rest);\n"
			"      if (id ~ /^[0-9]+$/) print sec \"|\" id \"|\" def \"|\" rest \"|\" vol;\n"
			"    }\n"
			"  }\n"
			"  sec==\"STR\" {\n"
			"    if ($0 ~ /[0-9]+\\./ && $0 !~ /output_|input_/) {\n"
			"      line = $0; gsub(/^[[:space:]│├└─*]+/, \"\", line);\n"
			"      id = line; sub(/\\..*/, \"\", id);\n"
			"      rest = line; sub(/^[0-9]+\\.[[:space:]]*/, \"\", rest);\n"
			"      gsub(/[[:space:]]+$/, \"\", rest);\n"
			"      if (id ~ /^[0-9]+$/) {\n"
			"        cmd = \"wpctl get-volume \" id \" 2>/dev/null\";\n"
			"        vol = \"\"; cmd | getline vol; close(cmd);\n"
			"        print \"STR|\" id \"|\" rest \"|\" vol;\n"
			"      }\n"
			"    }\n"
			"  }\n"
			"'\n";
		execl("/bin/sh", "/bin/sh", "-c", script, (void *)NULL);
		_exit(127);
	}
	close(fds[1]);
	p->pipe_fd = fds[0];
	p->worker_pid = pid;
	p->read_len = 0;
	p->busy = true;
	p->pipe_source = wl_event_loop_add_fd(p->server->wl_event_loop,
			p->pipe_fd, WL_EVENT_READABLE, on_worker_pipe, p);
}

static void spawn_wpctl_vol(uint32_t id, int pct)
{
	char id_s[16], vol_s[16];
	snprintf(id_s, sizeof(id_s), "%u", id);
	snprintf(vol_s, sizeof(vol_s), "%.2f", (double)pct / 100.0);
	char *const argv[] = { "wpctl", "set-volume", id_s, vol_s, NULL };
	il_spawn_detached_argv(argv);
}

static void spawn_wpctl_mute(uint32_t id, bool muted)
{
	char id_s[16];
	snprintf(id_s, sizeof(id_s), "%u", id);
	char *const argv[] = { "wpctl", "set-mute", id_s, muted ? "1" : "0", NULL };
	il_spawn_detached_argv(argv);
}

static void spawn_wpctl_default(uint32_t id)
{
	char id_s[16];
	snprintf(id_s, sizeof(id_s), "%u", id);
	char *const argv[] = { "wpctl", "set-default", id_s, NULL };
	il_spawn_detached_argv(argv);
}

static int on_poll_timer(void *data)
{
	struct il_mixer_panel *p = data;
	if (p->open) {
		if (p->drag_kind < 0) {
			start_poll_worker(p);
		}
		wl_event_source_timer_update(p->poll_timer, MIXER_POLL_MS);
	}
	return 0;
}

void il_mixer_panel_init(struct il_mixer_panel *p, struct il_server *server)
{
	memset(p, 0, sizeof(*p));
	p->server = server;
	p->pipe_fd = -1;
	p->worker_pid = -1;
	p->drag_kind = -1;
	p->drag_idx = -1;
	p->poll_timer = wl_event_loop_add_timer(server->wl_event_loop, on_poll_timer, p);
}

void il_mixer_panel_fini(struct il_mixer_panel *p)
{
	if (!p) return;
	if (p->poll_timer) {
		wl_event_source_remove(p->poll_timer);
		p->poll_timer = NULL;
	}
	cleanup_worker(p);
}

void il_mixer_panel_open(struct il_server *server)
{
	struct il_mixer_panel *p = &server->mixer_panel;
	il_launcher_close(server);
	il_power_panel_close(server);
	il_network_panel_close(server);
	il_bluetooth_panel_close(server);
	p->open = true;
	p->drag_kind = -1;
	if (!server->config.polish_animations) {
		p->open_anim = 1.0;
	}
	start_poll_worker(p);
	if (p->poll_timer) {
		wl_event_source_timer_update(p->poll_timer, MIXER_POLL_MS);
	}
	il_outputs_damage_all(server);
}

void il_mixer_panel_close(struct il_server *server)
{
	struct il_mixer_panel *p = &server->mixer_panel;
	if (!p->open) return;
	p->open = false;
	p->drag_kind = -1;
	if (!server->config.polish_animations) {
		p->open_anim = 0.0;
	}
	if (p->poll_timer) {
		wl_event_source_timer_update(p->poll_timer, 0);
	}
	il_outputs_damage_all(server);
}

void il_mixer_panel_toggle(struct il_server *server)
{
	if (server->mixer_panel.open) {
		il_mixer_panel_close(server);
	} else {
		il_mixer_panel_open(server);
	}
}

bool il_mixer_panel_tick(struct il_server *server, double dt)
{
	struct il_mixer_panel *p = &server->mixer_panel;
	double target = p->open ? 1.0 : 0.0;
	if (!server->config.polish_animations) {
		p->open_anim = target;
		return false;
	}
	double diff = target - p->open_anim;
	if (fabs(diff) < 0.004) {
		p->open_anim = target;
		return false;
	}
	p->open_anim += diff * fmin(1.0, dt * 12.0);
	return true;
}

static struct il_mixer_item *item_at(struct il_mixer_panel *p, int kind, int idx)
{
	if (idx < 0) return NULL;
	if (kind == IL_MIXER_SINK && idx < p->sink_count) return &p->sinks[idx];
	if (kind == IL_MIXER_SOURCE && idx < p->source_count) return &p->sources[idx];
	if (kind == IL_MIXER_STREAM && idx < p->stream_count) return &p->streams[idx];
	return NULL;
}

static void apply_drag(struct il_mixer_panel *p, int vp_w, int vp_h, double sx, bool commit)
{
	struct il_mixer_item *it = item_at(p, p->drag_kind, p->drag_idx);
	if (!it) return;
	struct wlr_box panel, dev_box, str_box;
	bool split = false;
	panel_geometry(vp_w, vp_h, &panel, &split, &dev_box, &str_box);
	struct wlr_box *box = (p->drag_kind == IL_MIXER_STREAM) ? &str_box : &dev_box;
	double tx = (double)box->x + 48.0;
	double tw = (double)box->width - 102.0;
	if (tw < 40.0) tw = 40.0;
	double frac = il_clampd((sx - tx) / tw, 0.0, 1.0);
	it->percent = (int)llround(frac * 100.0);
	if (commit) {
		spawn_wpctl_vol(it->id, it->percent);
	}
	il_outputs_damage_all(p->server);
}

bool il_mixer_panel_handle_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_mixer_panel *p = &server->mixer_panel;
	if (!p->open) return false;

	struct wlr_box panel, dev_box, str_box;
	bool split = false;
	panel_geometry(vp_w, vp_h, &panel, &split, &dev_box, &str_box);

	/* Outside tap closes modal */
	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_mixer_panel_close(server);
		return true;
	}
	/* Close [×] button */
	double hy = (double)panel.y + 12.0;
	double close_x = (double)panel.x + (double)panel.width - 42.0;
	if (sx >= close_x && sx <= close_x + 28.0 && sy >= hy && sy <= hy + 28.0) {
		il_mixer_panel_close(server);
		return true;
	}

	/* Left column: Sinks then Sources */
	double ry = (double)dev_box.y;
	for (int pass_k = 0; pass_k < 2; pass_k++) {
		int kind = (pass_k == 0) ? IL_MIXER_SINK : IL_MIXER_SOURCE;
		int count = (pass_k == 0) ? p->sink_count : p->source_count;
		struct il_mixer_item *arr = (pass_k == 0) ? p->sinks : p->sources;
		for (int i = 0; i < count; i++) {
			if (ry + 52.0 > (double)(dev_box.y + dev_box.height)) break;
			if (sx >= dev_box.x && sx <= dev_box.x + dev_box.width &&
			    sy >= ry && sy <= ry + 48.0) {
				if (sy < ry + 24.0) {
					for (int j = 0; j < count; j++) arr[j].is_default = (j == i);
					spawn_wpctl_default(arr[i].id);
					il_outputs_damage_all(server);
					return true;
				}
				if (sx <= dev_box.x + 42.0) {
					arr[i].muted = !arr[i].muted;
					spawn_wpctl_mute(arr[i].id, arr[i].muted);
					il_outputs_damage_all(server);
					return true;
				}
				p->drag_kind = kind;
				p->drag_idx = i;
				apply_drag(p, vp_w, vp_h, sx, false);
				return true;
			}
			ry += 54.0;
		}
		ry += 16.0;
	}

	/* Right column: App Streams */
	double sry = (double)str_box.y;
	for (int i = 0; i < p->stream_count; i++) {
		if (sry + 52.0 > (double)(str_box.y + str_box.height)) break;
		if (sx >= str_box.x && sx <= str_box.x + str_box.width &&
		    sy >= sry && sy <= sry + 48.0) {
			if (sy >= sry + 24.0 && sx <= str_box.x + 42.0) {
				p->streams[i].muted = !p->streams[i].muted;
				spawn_wpctl_mute(p->streams[i].id, p->streams[i].muted);
				il_outputs_damage_all(server);
				return true;
			}
			p->drag_kind = IL_MIXER_STREAM;
			p->drag_idx = i;
			apply_drag(p, vp_w, vp_h, sx, false);
			return true;
		}
		sry += 54.0;
	}
	return true;
}

bool il_mixer_panel_handle_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	(void)sy;
	struct il_mixer_panel *p = &server->mixer_panel;
	if (!p->open || p->drag_kind < 0) return false;
	apply_drag(p, vp_w, vp_h, sx, false);
	return true;
}

bool il_mixer_panel_handle_up(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	(void)sy;
	struct il_mixer_panel *p = &server->mixer_panel;
	if (p->drag_kind < 0) return false;
	apply_drag(p, vp_w, vp_h, sx, true);
	p->drag_kind = -1;
	p->drag_idx = -1;
	return true;
}

static void render_mixer_row(struct wlr_render_pass *pass, struct wlr_output *wo,
		const struct il_theme *th, const struct il_mixer_item *it,
		double x, double y, double w, float a)
{
	il_render_add_rounded_rect(pass, wo, x, y, w, 48.0, 8.0, il_wlr_col_a(th->surface_alt, a));
	if (it->is_default) {
		il_render_add_rounded_rect(pass, wo, x + 2.0, y + 8.0, 3.0, 32.0, 1.5,
				il_wlr_col_a(th->accent, a));
	}
	const char *tag = (it->kind == IL_MIXER_SINK) ? "OUT"
		: (it->kind == IL_MIXER_SOURCE) ? "IN" : "APP";
	il_font_draw_bold(pass, wo, it->name, x + 12.0, y + 6.0, 1.35, w - 62.0,
			il_wlr_col_a(th->fg, a));
	il_font_draw(pass, wo, it->is_default ? "DEFAULT" : tag,
			x + w - 50.0, y + 7.0, 1.05, 44.0,
			il_wlr_col_a(it->is_default ? th->accent : th->fg_muted, a));

	/* Mute toggle button */
	il_render_add_rounded_rect(pass, wo, x + 10.0, y + 25.0, 28.0, 18.0, 5.0,
			il_wlr_col_a(it->muted ? th->danger_soft : th->surface, a));
	il_font_draw_bold(pass, wo, it->muted ? "M" : "V", x + 19.0, y + 28.0, 1.15, 18.0,
			il_wlr_col_a(it->muted ? th->danger : th->fg, a));

	/* Volume slider */
	double tx = x + 48.0;
	double tw = w - 102.0;
	if (tw < 40.0) tw = 40.0;
	double ty = y + 31.0;
	il_render_add_rounded_rect(pass, wo, tx, ty, tw, 6.0, 3.0,
			il_wlr_col_a(th->border_strong, 0.55f * a));
	double frac = il_clampd((double)it->percent / 100.0, 0.0, 1.0);
	if (frac > 0.005) {
		il_render_add_rounded_rect(pass, wo, tx, ty, tw * frac, 6.0, 3.0,
				il_wlr_col_a(it->muted ? th->danger : th->accent, a));
	}
	double kx = tx + tw * frac - 4.0;
	il_render_add_rounded_rect(pass, wo, kx, ty - 4.0, 8.0, 14.0, 4.0,
			il_wlr_col_a(th->fg, a));

	char pct[12];
	snprintf(pct, sizeof(pct), "%d%%", it->percent);
	il_font_draw(pass, wo, pct, tx + tw + 8.0, y + 27.5, 1.2, 42.0,
			il_wlr_col_a(th->fg_muted, a));
}

void il_mixer_panel_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	struct il_mixer_panel *p = &server->mixer_panel;
	float a = (float)fmax(0.0, fmin(1.0, p->open ? (server->config.polish_animations ? p->open_anim : 1.0) : p->open_anim));
	if (a <= 0.01f) return;

	const struct il_theme *th = &server->config.theme;
	struct wlr_output *wo = output->wlr_output;

	il_render_add_rect(pass, wo, 0.0, 0.0, (double)vp_w, (double)vp_h,
			il_wlr_col_a(th->scrim, a));

	struct wlr_box panel, dev_box, str_box;
	bool split = false;
	panel_geometry(vp_w, vp_h, &panel, &split, &dev_box, &str_box);
	double py = (double)panel.y + (1.0 - (double)a) * 14.0;
	double pr = fmin(server->config.corner_radius + 2.0, 18.0);

	il_render_add_shadow(pass, wo, panel.x, py, panel.width, panel.height, pr, 1.0f * a);
	il_render_add_rounded_rect(pass, wo, panel.x, py, panel.width, panel.height, pr,
			il_wlr_col_a(th->surface, a));
	il_render_add_rounded_outline(pass, wo, panel.x, py, panel.width, panel.height, pr, 1.5,
			il_wlr_col_a(th->border_strong, a));

	il_font_draw_bold(pass, wo, "VOLUME MIXER", panel.x + 18.0, py + 18.0, 1.9, 220.0,
			il_wlr_col_a(th->fg, a));

	double hy = py + 12.0;
	double close_x = (double)panel.x + (double)panel.width - 42.0;
	il_render_add_rounded_rect(pass, wo, close_x, hy, 28.0, 28.0, 7.0,
			il_wlr_col_a(th->danger_soft, a));
	il_font_draw_bold(pass, wo, "×", close_x + 8.5, hy + 5.5, 1.6, 16.0,
			il_wlr_col_a(th->danger, a));

	double off = py - (double)panel.y;
	il_font_draw(pass, wo, "OUTPUT & INPUT DEVICES", dev_box.x, dev_box.y + off - 18.0,
			1.25, (double)dev_box.width, il_wlr_col_a(th->fg_muted, a));
	il_font_draw(pass, wo, "APP STREAMS", str_box.x, str_box.y + off - 18.0,
			1.25, (double)str_box.width, il_wlr_col_a(th->fg_muted, a));

	double ry = (double)dev_box.y + off;
	for (int i = 0; i < p->sink_count; i++) {
		if (ry + 52.0 > (double)(dev_box.y + dev_box.height) + off) break;
		render_mixer_row(pass, wo, th, &p->sinks[i], dev_box.x, ry, dev_box.width, a);
		ry += 54.0;
	}
	ry += 16.0;
	for (int i = 0; i < p->source_count; i++) {
		if (ry + 52.0 > (double)(dev_box.y + dev_box.height) + off) break;
		render_mixer_row(pass, wo, th, &p->sources[i], dev_box.x, ry, dev_box.width, a);
		ry += 54.0;
	}

	if (p->stream_count == 0) {
		il_font_draw(pass, wo, "No active app streams", str_box.x + 8.0, str_box.y + off + 14.0,
				1.35, (double)str_box.width - 16.0, il_wlr_col_a(th->fg_muted, a));
	} else {
		double sry = (double)str_box.y + off;
		for (int i = 0; i < p->stream_count; i++) {
			if (sry + 52.0 > (double)(str_box.y + str_box.height) + off) break;
			render_mixer_row(pass, wo, th, &p->streams[i], str_box.x, sry, str_box.width, a);
			sry += 54.0;
		}
	}
}
