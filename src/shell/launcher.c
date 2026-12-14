#include "infiniland/launcher.h"
#include "infiniland/font.h"
#include "infiniland/output.h"
#include "infiniland/server.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

static struct wlr_box launcher_to_buf(struct wlr_output *output,
		double lx, double ly, double lw, double lh)
{
	float scale = output->scale;
	int x1 = (int)floor(lx * scale);
	int y1 = (int)floor(ly * scale);
	int x2 = (int)ceil((lx + lw) * scale);
	int y2 = (int)ceil((ly + lh) * scale);

	struct wlr_box box = {
		.x = x1,
		.y = y1,
		.width = (x2 > x1) ? (x2 - x1) : 1,
		.height = (y2 > y1) ? (y2 - y1) : 1,
	};

	int trans_w, trans_h;
	wlr_output_transformed_resolution(output, &trans_w, &trans_h);
	enum wl_output_transform inv = wlr_output_transform_invert(output->transform);

	struct wlr_box out_box;
	wlr_box_transform(&out_box, &box, inv, trans_w, trans_h);
	return out_box;
}

static void add_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, struct wlr_render_color col)
{
	if (lw <= 0.0 || lh <= 0.0) {
		return;
	}
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = launcher_to_buf(output, lx, ly, lw, lh),
		.color = col,
	});
}

static void strip_exec_placeholders(const char *src, char *dst, size_t dst_sz)
{
	size_t out = 0;
	for (size_t i = 0; src[i] != '\0' && out + 1 < dst_sz; i++) {
		if (src[i] == '%' && src[i + 1] != '\0') {
			if (src[i + 1] == '%') {
				dst[out++] = '%';
			}
			i++;
			continue;
		}
		dst[out++] = src[i];
	}
	while (out > 0 && isspace((unsigned char)dst[out - 1])) {
		out--;
	}
	dst[out] = '\0';
}

static void color_from_name(const char *name, float *r, float *g, float *b)
{
	uint32_t h = 2166136261u;
	for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
		h ^= *p;
		h *= 16777619u;
	}
	static const float palette[6][3] = {
		{0.31f, 0.56f, 0.96f},
		{0.25f, 0.78f, 0.72f},
		{0.92f, 0.58f, 0.24f},
		{0.76f, 0.44f, 0.90f},
		{0.38f, 0.78f, 0.44f},
		{0.90f, 0.40f, 0.48f},
	};
	size_t idx = h % 6;
	*r = palette[idx][0];
	*g = palette[idx][1];
	*b = palette[idx][2];
}

static void parse_desktop_file(struct il_launcher *launcher, const char *path)
{
	if (launcher->count >= IL_LAUNCHER_MAX_APPS) {
		return;
	}
	FILE *fp = fopen(path, "r");
	if (!fp) {
		return;
	}

	bool in_entry = false;
	bool is_app = false;
	bool hidden = false;
	bool terminal = false;
	char name[64] = {0};
	char raw_exec[256] = {0};

	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
			line[--len] = '\0';
		}
		if (len == 0 || line[0] == '#') {
			continue;
		}
		if (line[0] == '[') {
			in_entry = (strcmp(line, "[Desktop Entry]") == 0);
			continue;
		}
		if (!in_entry) {
			continue;
		}

		if (strncmp(line, "Type=", 5) == 0) {
			is_app = (strcmp(line + 5, "Application") == 0);
		} else if (strncmp(line, "NoDisplay=", 10) == 0) {
			if (strcmp(line + 10, "true") == 0) hidden = true;
		} else if (strncmp(line, "Hidden=", 7) == 0) {
			if (strcmp(line + 7, "true") == 0) hidden = true;
		} else if (strncmp(line, "Terminal=", 9) == 0) {
			terminal = (strcmp(line + 9, "true") == 0);
		} else if (strncmp(line, "Name=", 5) == 0 && name[0] == '\0') {
			snprintf(name, sizeof(name), "%.63s", line + 5);
		} else if (strncmp(line, "Exec=", 5) == 0 && raw_exec[0] == '\0') {
			snprintf(raw_exec, sizeof(raw_exec), "%.255s", line + 5);
		}
	}
	fclose(fp);

	if (!is_app || hidden || name[0] == '\0' || raw_exec[0] == '\0') {
		return;
	}

	for (size_t i = 0; i < launcher->count; i++) {
		if (strcasecmp(launcher->entries[i].name, name) == 0) {
			return;
		}
	}

	struct il_app_entry *e = &launcher->entries[launcher->count++];
	snprintf(e->name, sizeof(e->name), "%s", name);
	strip_exec_placeholders(raw_exec, e->exec_cmd, sizeof(e->exec_cmd));
	e->terminal = terminal;
	color_from_name(e->name, &e->r, &e->g, &e->b);
}

static void scan_dir(struct il_launcher *launcher, const char *dir_path)
{
	DIR *dir = opendir(dir_path);
	if (!dir) {
		return;
	}
	struct dirent *ent;
	char full_path[512];
	while ((ent = readdir(dir)) != NULL && launcher->count < IL_LAUNCHER_MAX_APPS) {
		size_t nlen = strlen(ent->d_name);
		if (nlen < 9 || strcmp(ent->d_name + nlen - 8, ".desktop") != 0) {
			continue;
		}
		snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, ent->d_name);
		parse_desktop_file(launcher, full_path);
	}
	closedir(dir);
}

static int cmp_app_entry(const void *a, const void *b)
{
	const struct il_app_entry *ea = a;
	const struct il_app_entry *eb = b;
	return strcasecmp(ea->name, eb->name);
}

static void refresh_apps(struct il_launcher *launcher)
{
	launcher->count = 0;
	const char *home = getenv("HOME");
	if (home) {
		char local_apps[512];
		snprintf(local_apps, sizeof(local_apps), "%s/.local/share/applications", home);
		scan_dir(launcher, local_apps);
	}
	scan_dir(launcher, "/usr/share/applications");

	if (launcher->count > 1) {
		qsort(launcher->entries, launcher->count, sizeof(launcher->entries[0]), cmp_app_entry);
	}
}

static void panel_geometry(int vp_w, int vp_h, struct wlr_box *panel,
		int *cols, int *tile_w, int *tile_h)
{
	int pw = (vp_w > 760) ? 700 : (vp_w - 48);
	int ph = (vp_h > 620) ? 480 : (vp_h - 110);
	if (pw < 280) pw = vp_w - 16;
	if (ph < 220) ph = vp_h - 40;

	panel->x = (vp_w - pw) / 2;
	panel->y = (vp_h - ph) / 2 - 12;
	if (panel->y < 16) panel->y = 16;
	panel->width = pw;
	panel->height = ph;

	*cols = (pw >= 560) ? 3 : 2;
	int gap = 12;
	int inner_w = pw - 32;
	*tile_w = (inner_w - gap * (*cols - 1)) / *cols;
	*tile_h = 54;
}

void il_launcher_init(struct il_launcher *launcher)
{
	memset(launcher, 0, sizeof(*launcher));
}

void il_launcher_toggle(struct il_server *server)
{
	struct il_launcher *l = &server->launcher;
	l->open = !l->open;
	if (l->open) {
		l->scroll_y = 0.0;
		refresh_apps(l);
	}
	il_outputs_damage_all(server);
}

void il_launcher_close(struct il_server *server)
{
	if (server->launcher.open) {
		server->launcher.open = false;
		il_outputs_damage_all(server);
	}
}

void il_launcher_scroll(struct il_server *server, double dy)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open) {
		return;
	}
	l->scroll_y -= dy;
	if (l->scroll_y < 0.0) l->scroll_y = 0.0;
	if (l->scroll_y > l->max_scroll_y) l->scroll_y = l->max_scroll_y;
	il_outputs_damage_all(server);
}

static void launch_app_entry(const struct il_app_entry *e)
{
	pid_t pid = fork();
	if (pid == 0) {
		if (e->terminal) {
			char cmd[320];
			snprintf(cmd, sizeof(cmd), "foot -e %s", e->exec_cmd);
			execl("/bin/sh", "/bin/sh", "-c", cmd, (void *)NULL);
		} else {
			execl("/bin/sh", "/bin/sh", "-c", e->exec_cmd, (void *)NULL);
		}
		_exit(127);
	}
}

bool il_launcher_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open) {
		return false;
	}

	struct wlr_box panel;
	int cols, tile_w, tile_h;
	panel_geometry(vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);

	/* Tap outside panel closes launcher */
	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_launcher_close(server);
		return true;
	}

	double list_top = (double)(panel.y + 48);
	double list_bot = (double)(panel.y + panel.height - 16);
	if (sy < list_top || sy > list_bot) {
		return true;
	}

	int gap = 12;
	for (size_t i = 0; i < l->count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 16 + col * (tile_w + gap));
		double ty = list_top + (double)(row * (tile_h + gap)) - l->scroll_y;
		if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
			launch_app_entry(&l->entries[i]);
			il_launcher_close(server);
			return true;
		}
	}

	return true;
}

void il_launcher_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_launcher *l = &output->server->launcher;
	if (!l->open) {
		return;
	}

	/* Dim backdrop */
	add_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			(struct wlr_render_color){0.02f, 0.03f, 0.05f, 0.55f});

	struct wlr_box panel;
	int cols, tile_w, tile_h;
	panel_geometry(vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);

	int gap = 12;
	int rows = (int)((l->count + (size_t)cols - 1) / (size_t)cols);
	double content_h = (double)(rows * (tile_h + gap));
	double view_h = (double)(panel.height - 64);
	l->max_scroll_y = fmax(0.0, content_h - view_h);
	if (l->scroll_y > l->max_scroll_y) {
		l->scroll_y = l->max_scroll_y;
	}

	/* Modal panel */
	add_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height,
			(struct wlr_render_color){0.08f, 0.10f, 0.14f, 0.96f});
	struct wlr_render_color pborder = {0.28f, 0.35f, 0.48f, 0.95f};
	add_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, 1.5, pborder);
	add_rect(pass, output->wlr_output, panel.x, panel.y + panel.height - 1.5, panel.width, 1.5, pborder);
	add_rect(pass, output->wlr_output, panel.x, panel.y, 1.5, panel.height, pborder);
	add_rect(pass, output->wlr_output, panel.x + panel.width - 1.5, panel.y, 1.5, panel.height, pborder);

	il_font_draw(pass, output->wlr_output, "APPLICATIONS",
			panel.x + 18, panel.y + 16, 2.2, panel.width - 36,
			(struct wlr_render_color){0.78f, 0.85f, 0.96f, 1.0f});

	double list_top = (double)(panel.y + 48);
	double list_bot = (double)(panel.y + panel.height - 16);

	for (size_t i = 0; i < l->count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 16 + col * (tile_w + gap));
		double ty = list_top + (double)(row * (tile_h + gap)) - l->scroll_y;

		if (ty + tile_h < list_top || ty > list_bot) {
			continue;
		}
		if (ty < list_top) continue;
		if (ty + tile_h > list_bot + 4.0) continue;

		const struct il_app_entry *e = &l->entries[i];
		add_rect(pass, output->wlr_output, tx, ty, tile_w, tile_h,
				(struct wlr_render_color){0.13f, 0.16f, 0.22f, 0.95f});
		add_rect(pass, output->wlr_output, tx, ty, 5.0, tile_h,
				(struct wlr_render_color){e->r, e->g, e->b, 0.95f});

		il_font_draw(pass, output->wlr_output, e->name,
				tx + 14.0, ty + 20.0, 2.0, (double)tile_w - 22.0,
				(struct wlr_render_color){0.92f, 0.95f, 1.0f, 1.0f});
	}
}
