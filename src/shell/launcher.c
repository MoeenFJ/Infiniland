#include "infiniland/launcher.h"
#include "infiniland/font.h"
#include "infiniland/output.h"
#include "infiniland/persistence.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/view.h"

#include <cairo/cairo.h>
#include <ctype.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include <librsvg/rsvg.h>
#include <math.h>
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>

#define LAUNCHER_ICON_PX 64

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

static bool semicolon_list_contains(const char *list, const char *token)
{
	size_t tlen = strlen(token);
	const char *p = list;
	while (*p) {
		const char *semi = strchr(p, ';');
		size_t len = semi ? (size_t)(semi - p) : strlen(p);
		if (len == tlen && strncmp(p, token, len) == 0) {
			return true;
		}
		if (!semi) break;
		p = semi + 1;
	}
	return false;
}

static bool try_exec_exists(const char *exe)
{
	if (!exe || exe[0] == '\0') {
		return true;
	}
	if (strchr(exe, '/')) {
		return access(exe, X_OK) == 0;
	}
	const char *path_env = getenv("PATH");
	if (!path_env) {
		return true;
	}
	char buf[512];
	const char *p = path_env;
	while (*p) {
		const char *colon = strchr(p, ':');
		size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
		if (dlen > 0 && dlen + strlen(exe) + 2 < sizeof(buf)) {
			memcpy(buf, p, dlen);
			buf[dlen] = '/';
			snprintf(buf + dlen + 1, sizeof(buf) - dlen - 1, "%s", exe);
			if (access(buf, X_OK) == 0) {
				return true;
			}
		}
		if (!colon) break;
		p = colon + 1;
	}
	return false;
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
	char icon[128] = {0};
	char only_show_in[128] = {0};
	char not_show_in[128] = {0};
	char try_exec[128] = {0};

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
		} else if (strncmp(line, "Icon=", 5) == 0 && icon[0] == '\0') {
			snprintf(icon, sizeof(icon), "%.127s", line + 5);
		} else if (strncmp(line, "OnlyShowIn=", 11) == 0) {
			snprintf(only_show_in, sizeof(only_show_in), "%.127s", line + 11);
		} else if (strncmp(line, "NotShowIn=", 10) == 0) {
			snprintf(not_show_in, sizeof(not_show_in), "%.127s", line + 10);
		} else if (strncmp(line, "TryExec=", 8) == 0) {
			snprintf(try_exec, sizeof(try_exec), "%.127s", line + 8);
		}
	}
	fclose(fp);

	if (!is_app || hidden || name[0] == '\0' || raw_exec[0] == '\0') {
		return;
	}
	/* Match GNOME Shell app grid visibility rules */
	if (only_show_in[0] != '\0' && !semicolon_list_contains(only_show_in, "GNOME")) {
		return;
	}
	if (not_show_in[0] != '\0' && semicolon_list_contains(not_show_in, "GNOME")) {
		return;
	}
	if (!try_exec_exists(try_exec)) {
		return;
	}

	for (size_t i = 0; i < launcher->count; i++) {
		if (strcasecmp(launcher->entries[i].name, name) == 0) {
			return;
		}
	}

	struct il_app_entry *e = &launcher->entries[launcher->count++];
	memset(e, 0, sizeof(*e));
	const char *base = strrchr(path, '/');
	base = base ? (base + 1) : path;
	snprintf(e->desktop_id, sizeof(e->desktop_id), "%.63s", base);
	size_t dlen = strlen(e->desktop_id);
	if (dlen > 8 && strcmp(e->desktop_id + dlen - 8, ".desktop") == 0) {
		e->desktop_id[dlen - 8] = '\0';
	}
	snprintf(e->name, sizeof(e->name), "%s", name);
	strip_exec_placeholders(raw_exec, e->exec_cmd, sizeof(e->exec_cmd));
	snprintf(e->icon_name, sizeof(e->icon_name), "%s", icon);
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

static bool find_icon_file(const char *icon_name, char *out_path, size_t sz)
{
	if (!icon_name || icon_name[0] == '\0') {
		return false;
	}
	if (icon_name[0] == '/') {
		if (access(icon_name, R_OK) == 0) {
			snprintf(out_path, sz, "%s", icon_name);
			return true;
		}
		return false;
	}

	static const char *sizes[] = {
		"128x128", "192x192", "96x96", "64x64", "48x48", "scalable", "256x256", "32x32"
	};
	static const char *cats[] = {
		"apps", "places", "mimetypes", "devices", "categories", "actions"
	};
	static const char *exts[] = { "png", "svg" };

	const char *home = getenv("HOME");
	char base_dirs[4][256];
	int nbases = 0;
	if (home) {
		snprintf(base_dirs[nbases++], 256, "%s/.local/share/icons/hicolor", home);
	}
	snprintf(base_dirs[nbases++], 256, "/usr/share/icons/hicolor");
	snprintf(base_dirs[nbases++], 256, "/usr/share/icons/Adwaita");

	for (int b = 0; b < nbases; b++) {
		for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
			for (size_t c = 0; c < sizeof(cats) / sizeof(cats[0]); c++) {
				for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
					snprintf(out_path, sz, "%.255s/%.31s/%.31s/%.127s.%.7s",
							base_dirs[b], sizes[s], cats[c], icon_name, exts[e]);
					if (access(out_path, R_OK) == 0) {
						return true;
					}
				}
			}
		}
	}

	for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
		snprintf(out_path, sz, "/usr/share/pixmaps/%s.%s", icon_name, exts[e]);
		if (access(out_path, R_OK) == 0) {
			return true;
		}
	}
	return false;
}

static bool has_suffix_ci(const char *s, const char *suf)
{
	size_t sl = strlen(s), ul = strlen(suf);
	if (sl < ul) return false;
	return strcasecmp(s + sl - ul, suf) == 0;
}

static struct wlr_texture *load_icon_texture(struct il_server *server, const char *icon_name)
{
	char path[1024];
	if (!find_icon_file(icon_name, path, sizeof(path))) {
		return NULL;
	}

	cairo_surface_t *dst = cairo_image_surface_create(
			CAIRO_FORMAT_ARGB32, LAUNCHER_ICON_PX, LAUNCHER_ICON_PX);
	if (cairo_surface_status(dst) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(dst);
		return NULL;
	}
	cairo_t *cr = cairo_create(dst);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	bool rendered = false;
	if (has_suffix_ci(path, ".svg") || has_suffix_ci(path, ".svgz")) {
		GError *err = NULL;
		RsvgHandle *handle = rsvg_handle_new_from_file(path, &err);
		if (handle) {
			RsvgRectangle vp = {0, 0, LAUNCHER_ICON_PX, LAUNCHER_ICON_PX};
			rendered = rsvg_handle_render_document(handle, cr, &vp, &err);
			g_object_unref(handle);
		}
		if (err) g_error_free(err);
	} else {
		cairo_surface_t *png = cairo_image_surface_create_from_png(path);
		if (cairo_surface_status(png) == CAIRO_STATUS_SUCCESS) {
			int pw = cairo_image_surface_get_width(png);
			int ph = cairo_image_surface_get_height(png);
			if (pw > 0 && ph > 0) {
				cairo_scale(cr, (double)LAUNCHER_ICON_PX / pw,
						(double)LAUNCHER_ICON_PX / ph);
				cairo_set_source_surface(cr, png, 0, 0);
				cairo_paint(cr);
				rendered = true;
			}
		}
		cairo_surface_destroy(png);
	}

	cairo_destroy(cr);
	if (!rendered) {
		cairo_surface_destroy(dst);
		return NULL;
	}

	cairo_surface_flush(dst);
	unsigned char *pixels = cairo_image_surface_get_data(dst);
	int stride = cairo_image_surface_get_stride(dst);

	struct wlr_texture *tex = wlr_texture_from_pixels(server->renderer,
			DRM_FORMAT_ARGB8888, (uint32_t)stride,
			LAUNCHER_ICON_PX, LAUNCHER_ICON_PX, pixels);
	cairo_surface_destroy(dst);
	return tex;
}

static void clear_textures(struct il_launcher *launcher)
{
	for (size_t i = 0; i < launcher->count; i++) {
		if (launcher->entries[i].icon_tex) {
			wlr_texture_destroy(launcher->entries[i].icon_tex);
			launcher->entries[i].icon_tex = NULL;
		}
		launcher->entries[i].icon_loaded = false;
	}
}

static void refresh_apps(struct il_launcher *launcher)
{
	clear_textures(launcher);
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
	int pw = (vp_w > 860) ? 760 : (vp_w - 48);
	int ph = (vp_h > 640) ? 520 : (vp_h - 104);
	if (pw < 300) pw = vp_w - 16;
	if (ph < 240) ph = vp_h - 40;

	panel->x = (vp_w - pw) / 2;
	panel->y = (vp_h - ph) / 2 - 10;
	if (panel->y < 16) panel->y = 16;
	panel->width = pw;
	panel->height = ph;

	*cols = (pw >= 620) ? 5 : ((pw >= 440) ? 4 : 3);
	int gap = 12;
	int inner_w = pw - 36;
	*tile_w = (inner_w - gap * (*cols - 1)) / *cols;
	*tile_h = 104;
}

void il_launcher_init(struct il_launcher *launcher)
{
	memset(launcher, 0, sizeof(*launcher));
}

void il_launcher_fini(struct il_launcher *launcher)
{
	clear_textures(launcher);
}

static void preload_icons_batch(struct il_server *server, size_t max_load)
{
	struct il_launcher *l = &server->launcher;
	size_t loaded = 0;
	while (l->preload_idx < l->count && loaded < max_load) {
		struct il_app_entry *e = &l->entries[l->preload_idx++];
		if (!e->icon_loaded) {
			e->icon_loaded = true;
			e->icon_tex = load_icon_texture(server, e->icon_name);
			loaded++;
		}
	}
}

void il_launcher_ensure_populated(struct il_server *server)
{
	struct il_launcher *l = &server->launcher;
	if (!l->populated) {
		refresh_apps(l);
		l->populated = true;
		l->preload_idx = 0;
		preload_icons_batch(server, 15);
	}
}

static const char *entry_pin_key(const struct il_app_entry *e)
{
	return (e->desktop_id[0] != '\0') ? e->desktop_id : e->name;
}

static bool entry_matches_id(const struct il_app_entry *e, const char *id)
{
	if (!id || id[0] == '\0') {
		return false;
	}
	return (strcasecmp(e->desktop_id, id) == 0 || strcasecmp(e->name, id) == 0);
}

static int find_pin_slot(const struct il_launcher *l, const struct il_app_entry *e)
{
	for (size_t i = 0; i < l->pinned_count; i++) {
		if (entry_matches_id(e, l->pinned_ids[i])) {
			return (int)i;
		}
	}
	return -1;
}

static bool contains_icase(const char *hay, const char *needle)
{
	if (!hay || !needle || needle[0] == '\0') {
		return false;
	}
	size_t nlen = strlen(needle);
	for (size_t i = 0; hay[i] != '\0'; i++) {
		if (strncasecmp(hay + i, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

static struct il_app_entry *find_pinned_entry(struct il_launcher *l, const char *pin_id)
{
	for (size_t i = 0; i < l->count; i++) {
		if (entry_matches_id(&l->entries[i], pin_id)) {
			return &l->entries[i];
		}
	}
	for (size_t i = 0; i < l->count; i++) {
		if (contains_icase(l->entries[i].desktop_id, pin_id) ||
		    contains_icase(l->entries[i].name, pin_id)) {
			return &l->entries[i];
		}
	}
	return NULL;
}

bool il_launcher_pin_id(struct il_launcher *l, const char *id)
{
	if (!id || id[0] == '\0' || l->pinned_count >= IL_LAUNCHER_MAX_PINNED) {
		return false;
	}
	for (size_t i = 0; i < l->pinned_count; i++) {
		if (strcasecmp(l->pinned_ids[i], id) == 0) {
			return true;
		}
	}
	snprintf(l->pinned_ids[l->pinned_count++], sizeof(l->pinned_ids[0]), "%s", id);
	return true;
}

static void toggle_pin_entry(struct il_server *server, const struct il_app_entry *e)
{
	struct il_launcher *l = &server->launcher;
	int idx = find_pin_slot(l, e);
	if (idx >= 0) {
		for (size_t i = (size_t)idx; i + 1 < l->pinned_count; i++) {
			snprintf(l->pinned_ids[i], sizeof(l->pinned_ids[0]),
					"%s", l->pinned_ids[i + 1]);
		}
		l->pinned_count--;
	} else {
		il_launcher_pin_id(l, entry_pin_key(e));
	}
	l->pins_loaded = true;
	il_persistence_mark_dirty(server);
	il_persistence_save(server);
	il_outputs_damage_all(server);
}

static void ensure_default_pins(struct il_server *server)
{
	struct il_launcher *l = &server->launcher;
	il_launcher_ensure_populated(server);
	if (l->pins_loaded) {
		return;
	}
	l->pins_loaded = true;
	if (l->pinned_count > 0) {
		return;
	}
	static const char *const defaults[] = {
		"foot",
		"firefox",
		"com.github.xournalpp.xournalpp",
		"org.gnome.Nautilus",
		"org.gnome.TextEditor",
		"org.gnome.Settings",
		"chromium",
	};
	for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
		if (l->pinned_count >= 6) {
			break;
		}
		struct il_app_entry *e = find_pinned_entry(l, defaults[i]);
		if (e && find_pin_slot(l, e) < 0) {
			il_launcher_pin_id(l, entry_pin_key(e));
		}
	}
	/* Fallback: if none matched cleanly, pin first up to 5 installed apps */
	for (size_t i = 0; i < l->count && l->pinned_count < 5 && l->pinned_count == 0; i++) {
		il_launcher_pin_id(l, entry_pin_key(&l->entries[i]));
	}
	if (l->pinned_count > 0) {
		il_persistence_mark_dirty(server);
	}
}

void il_launcher_toggle(struct il_server *server)
{
	struct il_launcher *l = &server->launcher;
	l->open = !l->open;
	l->inertia_active = false;
	l->scroll_vel = 0.0;
	if (l->open) {
		l->scroll_y = 0.0;
		l->anim_t = 0.0;
		il_launcher_ensure_populated(server);
	}
	il_outputs_damage_all(server);
}

void il_launcher_close(struct il_server *server)
{
	if (server->launcher.open) {
		server->launcher.open = false;
		server->launcher.inertia_active = false;
		server->launcher.scroll_vel = 0.0;
		il_outputs_damage_all(server);
	}
}

void il_launcher_scroll(struct il_server *server, double dy)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open) {
		return;
	}
	l->inertia_active = false;
	l->scroll_vel = 0.0;
	l->scroll_y -= dy;
	if (l->scroll_y < 0.0) l->scroll_y = 0.0;
	if (l->scroll_y > l->max_scroll_y) l->scroll_y = l->max_scroll_y;
	il_outputs_damage_all(server);
}

void il_launcher_start_inertia(struct il_server *server, double vy)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open || fabs(vy) < 90.0 || l->max_scroll_y <= 1.0) {
		return;
	}
	if (vy > 3600.0) vy = 3600.0;
	if (vy < -3600.0) vy = -3600.0;
	l->scroll_vel = vy;
	l->inertia_active = true;
	il_outputs_damage_all(server);
}

bool il_launcher_tick(struct il_server *server, double dt)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open || dt <= 0.0) {
		return false;
	}

	bool active = false;
	if (l->anim_t < 1.0) {
		l->anim_t += dt / 0.16;
		if (l->anim_t >= 1.0) {
			l->anim_t = 1.0;
		} else {
			active = true;
		}
	}

	if (l->inertia_active) {
		l->scroll_y += l->scroll_vel * dt;
		if (l->scroll_y <= 0.0) {
			l->scroll_y = 0.0;
			l->scroll_vel = 0.0;
			l->inertia_active = false;
		} else if (l->scroll_y >= l->max_scroll_y) {
			l->scroll_y = l->max_scroll_y;
			l->scroll_vel = 0.0;
			l->inertia_active = false;
		} else {
			l->scroll_vel *= exp(-dt * 6.5);
			if (fabs(l->scroll_vel) < 15.0) {
				l->scroll_vel = 0.0;
				l->inertia_active = false;
			} else {
				active = true;
			}
		}
	}

	if (l->preload_idx < l->count) {
		preload_icons_batch(server, 3);
		active = true;
	}

	return active;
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

	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_launcher_close(server);
		return true;
	}

	double list_top = (double)(panel.y + 52);
	double list_bot = (double)(panel.y + panel.height - 16);
	if (sy < list_top || sy > list_bot) {
		return true;
	}

	int gap = 12;
	for (size_t i = 0; i < l->count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 18 + col * (tile_w + gap));
		double ty = list_top + (double)(row * (tile_h + gap)) - l->scroll_y;
		if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
			/* Tapping top-right corner badge toggles pin state */
			if (sx >= tx + (double)tile_w - 26.0 && sy <= ty + 26.0) {
				toggle_pin_entry(server, &l->entries[i]);
				return true;
			}
			launch_app_entry(&l->entries[i]);
			il_launcher_close(server);
			return true;
		}
	}

	return true;
}

bool il_launcher_toggle_pin_at(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open) {
		return false;
	}
	struct wlr_box panel;
	int cols, tile_w, tile_h;
	panel_geometry(vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);
	double list_top = (double)(panel.y + 52);
	double list_bot = (double)(panel.y + panel.height - 16);
	if (sy < list_top || sy > list_bot) {
		return false;
	}
	int gap = 12;
	for (size_t i = 0; i < l->count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 18 + col * (tile_w + gap));
		double ty = list_top + (double)(row * (tile_h + gap)) - l->scroll_y;
		if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
			toggle_pin_entry(server, &l->entries[i]);
			return true;
		}
	}
	return false;
}

static void render_app_icon(struct wlr_render_pass *pass, struct wlr_output *wlr_output,
		struct il_server *server, struct il_app_entry *e,
		double ix, double iy, double icon_draw, float alpha)
{
	if (!e->icon_loaded) {
		e->icon_loaded = true;
		e->icon_tex = load_icon_texture(server, e->icon_name);
	}
	if (e->icon_tex) {
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = e->icon_tex,
			.dst_box = il_render_to_buffer_box(wlr_output, ix, iy, icon_draw, icon_draw),
			.clip = il_render_current_clip(),
			.transform = wlr_output->transform,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
			.alpha = &alpha,
		});
	} else {
		il_render_add_rect(pass, wlr_output, ix, iy, icon_draw, icon_draw,
				(struct wlr_render_color){e->r * 0.85f, e->g * 0.85f, e->b * 0.85f, 0.95f * alpha});
		char initial[2] = { e->name[0], '\0' };
		double fpx = fmax(2.0, icon_draw * 0.06);
		il_font_draw(pass, wlr_output, initial,
				ix + icon_draw * 0.36, iy + icon_draw * 0.27, fpx, icon_draw * 0.5,
				(struct wlr_render_color){1.0f, 1.0f, 1.0f, alpha});
	}
}

static size_t dock_layout(struct il_server *server, int vp_w, int vp_h,
		struct il_app_entry **out_entries,
		struct wlr_box *out_dock, int *out_slot_sz, int *out_gap)
{
	ensure_default_pins(server);
	struct il_launcher *l = &server->launcher;

	/* Left HUD ends at x=342, Minimap starts at vp_w - 184 */
	const int left_lim = 354;
	const int right_lim = vp_w - 196;
	int avail_w = right_lim - left_lim;
	if (avail_w < 62 || vp_h < 200) {
		return 0;
	}

	size_t resolved = 0;
	for (size_t i = 0; i < l->pinned_count && resolved < IL_LAUNCHER_MAX_PINNED; i++) {
		struct il_app_entry *e = find_pinned_entry(l, l->pinned_ids[i]);
		if (e) {
			out_entries[resolved++] = e;
		}
	}
	if (resolved == 0) {
		return 0;
	}

	int slot_sz = 42;
	int gap = 8;
	int max_fit = (avail_w - 14 + gap) / (slot_sz + gap);
	if (max_fit < 1) {
		return 0;
	}
	if (resolved > (size_t)max_fit) {
		resolved = (size_t)max_fit;
	}

	int dock_w = 14 + (int)resolved * slot_sz + (int)(resolved - 1) * gap;
	int dock_h = 50;
	int dock_x = left_lim + (avail_w - dock_w) / 2;
	int dock_y = vp_h - dock_h - 10;

	*out_dock = (struct wlr_box){
		.x = dock_x, .y = dock_y, .width = dock_w, .height = dock_h,
	};
	*out_slot_sz = slot_sz;
	*out_gap = gap;
	return resolved;
}

static bool app_has_open_view(struct il_server *server, const struct il_app_entry *e)
{
	struct il_view *v;
	wl_list_for_each(v, &server->views, link) {
		const char *aid = il_view_app_id(v);
		if (!il_view_is_visible(v) || !aid || aid[0] == '\0') {
			continue;
		}
		if (strcasecmp(aid, e->desktop_id) == 0 ||
		    strcasecmp(aid, e->name) == 0 ||
		    contains_icase(e->desktop_id, aid)) {
			return true;
		}
	}
	return false;
}

bool il_launcher_dock_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	if (!il_server_hud_visible(server) || server->osk.open ||
	    server->launcher.open || server->power_panel.open ||
	    server->network_panel.open || server->bluetooth_panel.open ||
	    server->whiteboard.ink_mode) {
		return false;
	}
	struct il_app_entry *entries[IL_LAUNCHER_MAX_PINNED];
	struct wlr_box dock;
	int slot_sz = 0, gap = 0;
	size_t count = dock_layout(server, vp_w, vp_h, entries, &dock, &slot_sz, &gap);
	if (count == 0) {
		return false;
	}
	if (sx < dock.x || sx > dock.x + dock.width ||
	    sy < dock.y || sy > dock.y + dock.height) {
		return false;
	}
	for (size_t i = 0; i < count; i++) {
		double x = (double)(dock.x + 7 + (int)i * (slot_sz + gap));
		double y = (double)(dock.y + 4);
		if (sx >= x && sx <= x + slot_sz && sy >= y && sy <= y + slot_sz) {
			launch_app_entry(entries[i]);
			il_outputs_damage_all(server);
			return true;
		}
	}
	return true;
}

void il_launcher_render_dock(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	if (server->osk.open || server->launcher.open ||
	    server->power_panel.open || server->network_panel.open ||
	    server->bluetooth_panel.open || server->whiteboard.ink_mode) {
		return;
	}
	struct il_app_entry *entries[IL_LAUNCHER_MAX_PINNED];
	struct wlr_box dock;
	int slot_sz = 0, gap = 0;
	size_t count = dock_layout(server, vp_w, vp_h, entries, &dock, &slot_sz, &gap);
	if (count == 0) {
		return;
	}

	il_render_add_rect(pass, output->wlr_output, dock.x, dock.y, dock.width, dock.height,
			(struct wlr_render_color){0.07f, 0.09f, 0.13f, 0.88f});
	il_render_add_outline(pass, output->wlr_output,
			dock.x, dock.y, dock.width, dock.height, 1.2,
			(struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.90f});

	for (size_t i = 0; i < count; i++) {
		double x = (double)(dock.x + 7 + (int)i * (slot_sz + gap));
		double y = (double)(dock.y + 3);
		il_render_add_rect(pass, output->wlr_output, x, y, slot_sz, slot_sz,
				(struct wlr_render_color){0.12f, 0.15f, 0.21f, 0.78f});
		render_app_icon(pass, output->wlr_output, server, entries[i],
				x + 5.0, y + 4.0, 32.0, 1.0f);
		if (app_has_open_view(server, entries[i])) {
			il_render_add_rect(pass, output->wlr_output,
					x + ((double)slot_sz - 14.0) * 0.5,
					y + (double)slot_sz - 1.0,
					14.0, 2.5,
					(struct wlr_render_color){0.35f, 0.88f, 0.86f, 0.96f});
		}
	}
}

void il_launcher_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	struct il_launcher *l = &server->launcher;
	if (!l->open) {
		return;
	}

	double t = l->anim_t;
	if (t < 0.0) t = 0.0;
	if (t > 1.0) t = 1.0;
	double ease = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
	float alpha = (float)(0.25 + 0.75 * ease);
	double slide_y = (1.0 - ease) * 18.0;

	il_render_add_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			(struct wlr_render_color){0.02f, 0.03f, 0.05f, 0.60f * (float)ease});

	struct wlr_box panel;
	int cols, tile_w, tile_h;
	panel_geometry(vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);
	double py = (double)panel.y + slide_y;

	int gap = 12;
	int rows = (int)((l->count + (size_t)cols - 1) / (size_t)cols);
	double content_h = (double)(rows * (tile_h + gap));
	double view_h = (double)(panel.height - 68);
	l->max_scroll_y = fmax(0.0, content_h - view_h);
	if (l->scroll_y > l->max_scroll_y) {
		l->scroll_y = l->max_scroll_y;
	}

	il_render_add_rect(pass, output->wlr_output, panel.x, py, panel.width, panel.height,
			(struct wlr_render_color){0.08f, 0.10f, 0.14f, 0.96f * alpha});
	il_render_add_outline(pass, output->wlr_output,
			panel.x, py, panel.width, panel.height, 1.5,
			(struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.95f * alpha});

	il_font_draw(pass, output->wlr_output, "APPLICATIONS",
			panel.x + 18, py + 18, 2.2, panel.width - 36,
			(struct wlr_render_color){0.82f, 0.88f, 0.98f, alpha});

	double list_top = py + 52.0;
	double list_bot = py + (double)panel.height - 16.0;

	pixman_region32_t list_clip;
	const pixman_region32_t *prev_clip = il_render_push_clip(
			output->wlr_output, &list_clip,
			(double)panel.x + 12.0, list_top,
			(double)panel.width - 24.0, list_bot - list_top);

	for (size_t i = 0; i < l->count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 18 + col * (tile_w + gap));
		double ty = list_top + (double)(row * (tile_h + gap)) - l->scroll_y;

		if (ty + tile_h <= list_top || ty >= list_bot) {
			continue;
		}

		struct il_app_entry *e = &l->entries[i];

		/* Subtle GNOME-like tile card */
		il_render_add_rect(pass, output->wlr_output, tx, ty, tile_w, tile_h,
				(struct wlr_render_color){0.12f, 0.15f, 0.21f, 0.82f * alpha});

		bool pinned = (find_pin_slot(l, e) >= 0);
		double bx = tx + (double)tile_w - 18.0;
		double by = ty + 6.0;
		if (pinned) {
			il_render_add_rect(pass, output->wlr_output, bx, by, 10.0, 10.0,
					(struct wlr_render_color){0.35f, 0.88f, 0.86f, 0.92f * alpha});
		} else {
			il_render_add_outline(pass, output->wlr_output, bx, by, 10.0, 10.0, 1.2,
					(struct wlr_render_color){0.42f, 0.49f, 0.62f, 0.45f * alpha});
		}

		const double icon_draw = 52.0;
		double ix = tx + ((double)tile_w - icon_draw) * 0.5;
		double iy = ty + 10.0;
		render_app_icon(pass, output->wlr_output, server, e, ix, iy, icon_draw, alpha);

		/* Truncated centered label under icon */
		char lbl[16];
		snprintf(lbl, sizeof(lbl), "%.14s", e->name);
		double fpx = 1.5;
		double tw = il_font_measure_width(lbl, fpx);
		double lx = tx + fmax(6.0, ((double)tile_w - tw) * 0.5);
		il_font_draw(pass, output->wlr_output, lbl,
				lx, ty + 74.0, fpx, (double)tile_w - 12.0,
				(struct wlr_render_color){0.92f, 0.95f, 1.0f, alpha});
	}

	il_render_pop_clip(&list_clip, prev_clip);

	/* Slim scrollbar track + thumb when list is scrollable */
	if (l->max_scroll_y > 1.0 && content_h > view_h) {
		double track_h = list_bot - list_top;
		double thumb_h = fmax(28.0, track_h * (view_h / content_h));
		double thumb_y = list_top + (track_h - thumb_h) * (l->scroll_y / l->max_scroll_y);
		double track_x = (double)panel.x + (double)panel.width - 9.0;
		il_render_add_rect(pass, output->wlr_output, track_x, list_top, 3.0, track_h,
				(struct wlr_render_color){0.20f, 0.25f, 0.34f, 0.45f * alpha});
		il_render_add_rect(pass, output->wlr_output, track_x, thumb_y, 3.0, thumb_h,
				(struct wlr_render_color){0.55f, 0.72f, 0.96f, 0.85f * alpha});
	}
}
