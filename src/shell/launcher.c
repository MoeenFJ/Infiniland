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
#include <glib.h>
#include <librsvg/rsvg.h>
#include <math.h>
#include <pixman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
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
	char name[96] = {0};
	char generic_name[64] = {0};
	char keywords[160] = {0};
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
			snprintf(name, sizeof(name), "%.95s", line + 5);
		} else if (strncmp(line, "GenericName=", 12) == 0 && generic_name[0] == '\0') {
			snprintf(generic_name, sizeof(generic_name), "%.63s", line + 12);
		} else if (strncmp(line, "Keywords=", 9) == 0 && keywords[0] == '\0') {
			snprintf(keywords, sizeof(keywords), "%.159s", line + 9);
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
	struct stat st;
	int64_t mtime = 0;
	if (stat(path, &st) == 0) {
		mtime = (int64_t)st.st_mtime;
	}

	snprintf(e->name, sizeof(e->name), "%s", name);
	snprintf(e->generic_name, sizeof(e->generic_name), "%s", generic_name);
	snprintf(e->keywords, sizeof(e->keywords), "%s", keywords);
	strip_exec_placeholders(raw_exec, e->exec_cmd, sizeof(e->exec_cmd));
	snprintf(e->icon_name, sizeof(e->icon_name), "%s", icon);
	e->mtime = mtime;
	e->terminal = terminal;
	color_from_name(e->name, &e->r, &e->g, &e->b);
	for (size_t u = 0; u < launcher->usage_count; u++) {
		if (strcasecmp(launcher->usage[u].id, e->desktop_id) == 0) {
			e->usage_count = launcher->usage[u].count;
			break;
		}
	}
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
	il_launcher_rebuild_filter(launcher);
}

static void panel_geometry(struct il_server *server, int vp_w, int vp_h,
		struct wlr_box *panel, int *cols, int *tile_w, int *tile_h)
{
	int pw = (int)(vp_w * 0.86);
	if (pw > 1180) pw = 1180;
	if (pw < 340) pw = vp_w - 20;
	int ph = (int)(vp_h * 0.84);
	if (ph > 760) ph = 760;
	if (ph < 280) ph = vp_h - 32;

	/* Keep clear of OSK when typing into launcher search bar */
	if (server && server->osk.open) {
		int osk_h = il_osk_height(vp_w, vp_h);
		int max_h = vp_h - osk_h - 32;
		if (max_h >= 240 && ph > max_h) {
			ph = max_h;
		}
		panel->y = 16;
	} else {
		panel->y = (vp_h - ph) / 2 - 8;
		if (panel->y < 16) panel->y = 16;
	}
	panel->x = (vp_w - pw) / 2;
	panel->width = pw;
	panel->height = ph;

	int want_cols = server ? server->config.launcher_cols : 6;
	if (want_cols < 3) want_cols = 3;
	if (want_cols > 10) want_cols = 10;
	int fit_cols = (pw >= 920) ? want_cols : ((pw >= 700) ? 5 : ((pw >= 480) ? 4 : 3));
	if (fit_cols < 3) fit_cols = 3;
	*cols = fit_cols;

	int gap = 14;
	int inner_w = pw - 56;
	*tile_w = (inner_w - gap * (*cols - 1)) / *cols;
	*tile_h = 114;
}

static void launcher_header_boxes(const struct wlr_box *panel,
		struct wlr_box *search_box, struct wlr_box sort_boxes[3])
{
	int hy = panel->y + 18;
	int hh = 40;
	int sort_w = 228;
	int sort_x = panel->x + panel->width - 28 - sort_w;
	int sw = 72;
	for (int i = 0; i < 3; i++) {
		sort_boxes[i] = (struct wlr_box){
			.x = sort_x + i * (sw + 6),
			.y = hy,
			.width = sw,
			.height = hh,
		};
	}
	int sx = panel->x + 195;
	int sw_box = sort_x - sx - 18;
	if (sw_box < 160) {
		sx = panel->x + 28;
		sw_box = panel->width - 56;
	}
	*search_box = (struct wlr_box){
		.x = sx, .y = hy, .width = sw_box, .height = hh,
	};
}

static bool utf8_icontains(const char *hay, const char *needle_folded)
{
	if (!hay || !hay[0] || !needle_folded || !needle_folded[0]) {
		return false;
	}
	char *hfold = g_utf8_casefold(hay, -1);
	bool hit = (hfold && strstr(hfold, needle_folded) != NULL);
	g_free(hfold);
	return hit;
}

static const struct il_launcher *g_sort_launcher = NULL;

static int cmp_filtered_idx(const void *pa, const void *pb)
{
	const struct il_launcher *l = g_sort_launcher;
	const struct il_app_entry *a = &l->entries[*(const size_t *)pa];
	const struct il_app_entry *b = &l->entries[*(const size_t *)pb];
	if (l->sort_mode == IL_SORT_USAGE) {
		if (a->usage_count != b->usage_count) {
			return (a->usage_count > b->usage_count) ? -1 : 1;
		}
	} else if (l->sort_mode == IL_SORT_NEWEST) {
		if (a->mtime != b->mtime) {
			return (a->mtime > b->mtime) ? -1 : 1;
		}
	}
	return strcasecmp(a->name, b->name);
}

void il_launcher_rebuild_filter(struct il_launcher *l)
{
	l->filtered_count = 0;
	char *qfold = (l->search_query[0] != '\0')
		? g_utf8_casefold(l->search_query, -1)
		: NULL;

	for (size_t i = 0; i < l->count; i++) {
		const struct il_app_entry *e = &l->entries[i];
		if (qfold && qfold[0] != '\0') {
			if (!utf8_icontains(e->name, qfold) &&
			    !utf8_icontains(e->generic_name, qfold) &&
			    !utf8_icontains(e->keywords, qfold) &&
			    !utf8_icontains(e->desktop_id, qfold) &&
			    !utf8_icontains(e->exec_cmd, qfold)) {
				continue;
			}
		}
		l->filtered[l->filtered_count++] = i;
	}
	g_free(qfold);

	if (l->filtered_count > 1) {
		g_sort_launcher = l;
		qsort(l->filtered, l->filtered_count, sizeof(l->filtered[0]), cmp_filtered_idx);
		g_sort_launcher = NULL;
	}
}

void il_launcher_record_usage(struct il_launcher *l, const char *id, uint32_t count)
{
	if (!id || !id[0]) {
		return;
	}
	for (size_t i = 0; i < l->usage_count; i++) {
		if (strcasecmp(l->usage[i].id, id) == 0) {
			l->usage[i].count = count;
			for (size_t e = 0; e < l->count; e++) {
				if (strcasecmp(l->entries[e].desktop_id, id) == 0) {
					l->entries[e].usage_count = count;
				}
			}
			return;
		}
	}
	if (l->usage_count < IL_LAUNCHER_MAX_USAGE) {
		snprintf(l->usage[l->usage_count].id, sizeof(l->usage[0].id), "%s", id);
		l->usage[l->usage_count].count = count;
		l->usage_count++;
	}
	for (size_t e = 0; e < l->count; e++) {
		if (strcasecmp(l->entries[e].desktop_id, id) == 0) {
			l->entries[e].usage_count = count;
		}
	}
}

static const char *entry_pin_key(const struct il_app_entry *e);
static void launch_app_entry(const struct il_app_entry *e);

static void bump_entry_usage(struct il_server *server, struct il_app_entry *e)
{
	struct il_launcher *l = &server->launcher;
	const char *id = entry_pin_key(e);
	e->usage_count++;
	il_launcher_record_usage(l, id, e->usage_count);
	il_persistence_mark_dirty(server);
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
		l->search_query[0] = '\0';
		l->search_focused = false;
		l->sort_mode = server->config.launcher_sort;
		il_launcher_ensure_populated(server);
		ensure_default_pins(server);
		il_launcher_rebuild_filter(l);
	} else {
		l->search_focused = false;
	}
	il_outputs_damage_all(server);
}

void il_launcher_close(struct il_server *server)
{
	if (server->launcher.open) {
		server->launcher.open = false;
		server->launcher.search_focused = false;
		server->launcher.inertia_active = false;
		server->launcher.scroll_vel = 0.0;
		il_outputs_damage_all(server);
	}
}

bool il_launcher_handle_key(struct il_server *server, uint32_t keysym,
		const char *utf8, size_t utf8_len)
{
	struct il_launcher *l = &server->launcher;
	if (!l->open) {
		return false;
	}
	if (keysym == XKB_KEY_Escape) {
		if (l->search_query[0] != '\0') {
			l->search_query[0] = '\0';
			l->scroll_y = 0.0;
			il_launcher_rebuild_filter(l);
			il_outputs_damage_all(server);
		} else {
			il_launcher_close(server);
		}
		return true;
	}
	if (keysym == XKB_KEY_Return || keysym == XKB_KEY_KP_Enter) {
		if (l->filtered_count > 0) {
			struct il_app_entry *e = &l->entries[l->filtered[0]];
			bump_entry_usage(server, e);
			launch_app_entry(e);
			il_launcher_close(server);
		}
		return true;
	}
	if (keysym == XKB_KEY_BackSpace) {
		size_t len = strlen(l->search_query);
		while (len > 0 && ((unsigned char)l->search_query[len - 1] & 0xc0) == 0x80) {
			len--;
		}
		if (len > 0) {
			len--;
		}
		l->search_query[len] = '\0';
		l->scroll_y = 0.0;
		il_launcher_rebuild_filter(l);
		il_outputs_damage_all(server);
		return true;
	}
	if (utf8 && utf8_len > 0 && (unsigned char)utf8[0] >= 0x20) {
		size_t cur = strlen(l->search_query);
		if (cur + utf8_len < sizeof(l->search_query)) {
			memcpy(l->search_query + cur, utf8, utf8_len);
			l->search_query[cur + utf8_len] = '\0';
			l->search_focused = true;
			l->scroll_y = 0.0;
			il_launcher_rebuild_filter(l);
			il_outputs_damage_all(server);
		}
		return true;
	}
	return false;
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

static size_t resolve_pinned_list(struct il_server *server,
		struct il_app_entry **out_entries)
{
	ensure_default_pins(server);
	struct il_launcher *l = &server->launcher;
	size_t resolved = 0;
	for (size_t i = 0; i < l->pinned_count && resolved < IL_LAUNCHER_MAX_PINNED; i++) {
		struct il_app_entry *e = find_pinned_entry(l, l->pinned_ids[i]);
		if (e) {
			out_entries[resolved++] = e;
		}
	}
	return resolved;
}

static bool show_pinned_section(struct il_server *server)
{
	return server->config.launcher_show_pinned &&
	       server->launcher.search_query[0] == '\0' &&
	       server->launcher.pinned_count > 0;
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
	panel_geometry(server, vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);

	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_launcher_close(server);
		return true;
	}

	struct wlr_box search_box, sort_boxes[3];
	launcher_header_boxes(&panel, &search_box, sort_boxes);
	if (sx >= search_box.x && sx <= search_box.x + search_box.width &&
	    sy >= search_box.y && sy <= search_box.y + search_box.height) {
		if (l->search_query[0] != '\0' && sx >= search_box.x + search_box.width - 34) {
			l->search_query[0] = '\0';
			l->scroll_y = 0.0;
			il_launcher_rebuild_filter(l);
			il_outputs_damage_all(server);
			return true;
		}
		l->search_focused = true;
		if (server->config.launcher_auto_osk && !server->osk.open) {
			il_osk_builtin_toggle(server);
		}
		il_outputs_damage_all(server);
		return true;
	}
	for (int i = 0; i < 3; i++) {
		if (sx >= sort_boxes[i].x && sx <= sort_boxes[i].x + sort_boxes[i].width &&
		    sy >= sort_boxes[i].y && sy <= sort_boxes[i].y + sort_boxes[i].height) {
			l->sort_mode = i;
			server->config.launcher_sort = i;
			l->scroll_y = 0.0;
			il_launcher_rebuild_filter(l);
			il_outputs_damage_all(server);
			return true;
		}
	}

	double list_top = (double)(panel.y + 74);
	double list_bot = (double)(panel.y + panel.height - 18);
	if (sy < list_top || sy > list_bot) {
		return true;
	}

	int gap = 14;
	double cur_y = list_top - l->scroll_y;
	if (show_pinned_section(server)) {
		struct il_app_entry *pinned[IL_LAUNCHER_MAX_PINNED];
		size_t pcount = resolve_pinned_list(server, pinned);
		if (pcount > 0) {
			cur_y += 28.0;
			for (size_t i = 0; i < pcount; i++) {
				int row = (int)(i / (size_t)cols);
				int col = (int)(i % (size_t)cols);
				double tx = (double)(panel.x + 28 + col * (tile_w + gap));
				double ty = cur_y + (double)(row * (tile_h + gap));
				if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
					if (sx >= tx + (double)tile_w - 28.0 && sy <= ty + 28.0) {
						toggle_pin_entry(server, pinned[i]);
						return true;
					}
					bump_entry_usage(server, pinned[i]);
					launch_app_entry(pinned[i]);
					il_launcher_close(server);
					return true;
				}
			}
			int prows = (int)((pcount + (size_t)cols - 1) / (size_t)cols);
			cur_y += (double)(prows * (tile_h + gap)) + 34.0;
		}
	}

	for (size_t i = 0; i < l->filtered_count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 28 + col * (tile_w + gap));
		double ty = cur_y + (double)(row * (tile_h + gap));
		if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
			struct il_app_entry *e = &l->entries[l->filtered[i]];
			if (sx >= tx + (double)tile_w - 28.0 && sy <= ty + 28.0) {
				toggle_pin_entry(server, e);
				return true;
			}
			bump_entry_usage(server, e);
			launch_app_entry(e);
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
	panel_geometry(server, vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);
	double list_top = (double)(panel.y + 74);
	double list_bot = (double)(panel.y + panel.height - 18);
	if (sy < list_top || sy > list_bot) {
		return false;
	}
	int gap = 14;
	double cur_y = list_top - l->scroll_y;
	if (show_pinned_section(server)) {
		struct il_app_entry *pinned[IL_LAUNCHER_MAX_PINNED];
		size_t pcount = resolve_pinned_list(server, pinned);
		if (pcount > 0) {
			cur_y += 28.0;
			for (size_t i = 0; i < pcount; i++) {
				int row = (int)(i / (size_t)cols);
				int col = (int)(i % (size_t)cols);
				double tx = (double)(panel.x + 28 + col * (tile_w + gap));
				double ty = cur_y + (double)(row * (tile_h + gap));
				if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
					toggle_pin_entry(server, pinned[i]);
					return true;
				}
			}
			int prows = (int)((pcount + (size_t)cols - 1) / (size_t)cols);
			cur_y += (double)(prows * (tile_h + gap)) + 34.0;
		}
	}
	for (size_t i = 0; i < l->filtered_count; i++) {
		int row = (int)(i / (size_t)cols);
		int col = (int)(i % (size_t)cols);
		double tx = (double)(panel.x + 28 + col * (tile_w + gap));
		double ty = cur_y + (double)(row * (tile_h + gap));
		if (sx >= tx && sx <= tx + tile_w && sy >= ty && sy <= ty + tile_h) {
			toggle_pin_entry(server, &l->entries[l->filtered[i]]);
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
	/* True screen center, clamping only when colliding with left HUD or right minimap. */
	int dock_x = (vp_w - dock_w) / 2;
	if (dock_x < left_lim) {
		dock_x = left_lim;
	}
	if (dock_x + dock_w > right_lim) {
		dock_x = right_lim - dock_w;
		if (dock_x < left_lim) {
			dock_x = left_lim;
		}
	}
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
			bump_entry_usage(server, entries[i]);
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

	struct il_color hbg = server->config.hud_bg_color;
	struct il_color acc = server->config.accent_color;
	bool light = (0.299f * hbg.r + 0.587f * hbg.g + 0.114f * hbg.b) > 0.55f;
	struct wlr_render_color border = light
		? (struct wlr_render_color){0.35f, 0.34f, 0.30f, 0.42f}
		: (struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.90f};
	struct wlr_render_color slot_bg = light
		? (struct wlr_render_color){fmaxf(0.0f, hbg.r - 0.06f), fmaxf(0.0f, hbg.g - 0.06f), fmaxf(0.0f, hbg.b - 0.06f), 0.72f}
		: (struct wlr_render_color){fminf(1.0f, hbg.r + 0.05f), fminf(1.0f, hbg.g + 0.05f), fminf(1.0f, hbg.b + 0.06f), 0.80f};
	il_render_add_rect(pass, output->wlr_output, dock.x, dock.y, dock.width, dock.height,
			(struct wlr_render_color){hbg.r, hbg.g, hbg.b, hbg.a});
	il_render_add_outline(pass, output->wlr_output,
			dock.x, dock.y, dock.width, dock.height, 1.2, border);

	for (size_t i = 0; i < count; i++) {
		double x = (double)(dock.x + 7 + (int)i * (slot_sz + gap));
		double y = (double)(dock.y + 3);
		il_render_add_rect(pass, output->wlr_output, x, y, slot_sz, slot_sz, slot_bg);
		render_app_icon(pass, output->wlr_output, server, entries[i],
				x + 5.0, y + 4.0, 32.0, 1.0f);
		if (app_has_open_view(server, entries[i])) {
			il_render_add_rect(pass, output->wlr_output,
					x + ((double)slot_sz - 14.0) * 0.5,
					y + (double)slot_sz - 1.0,
					14.0, 2.5,
					(struct wlr_render_color){acc.r, acc.g, acc.b, 0.96f});
		}
	}
}

static void render_launcher_tile(struct wlr_render_pass *pass,
		struct il_output *output, struct il_server *server,
		struct il_app_entry *e, double tx, double ty,
		int tile_w, int tile_h, float alpha, bool pinned)
{
	struct il_color acc = server->config.accent_color;
	struct il_color hbg = server->config.hud_bg_color;
	bool light = (0.299f * hbg.r + 0.587f * hbg.g + 0.114f * hbg.b) > 0.55f;
	struct wlr_render_color tile_bg = light
		? (struct wlr_render_color){fminf(1.0f, hbg.r + 0.05f), fminf(1.0f, hbg.g + 0.05f), fminf(1.0f, hbg.b + 0.05f), 0.90f * alpha}
		: (struct wlr_render_color){fminf(1.0f, hbg.r + 0.045f), fminf(1.0f, hbg.g + 0.05f), fminf(1.0f, hbg.b + 0.06f), 0.82f * alpha};
	struct wlr_render_color fg = light
		? (struct wlr_render_color){0.14f, 0.14f, 0.16f, alpha}
		: (struct wlr_render_color){0.93f, 0.96f, 1.0f, alpha};
	struct wlr_render_color border_idle = light
		? (struct wlr_render_color){0.35f, 0.34f, 0.30f, 0.30f * alpha}
		: (struct wlr_render_color){0.24f, 0.29f, 0.40f, 0.45f * alpha};
	il_render_add_rect(pass, output->wlr_output, tx, ty, tile_w, tile_h, tile_bg);
	il_render_add_outline(pass, output->wlr_output, tx, ty, tile_w, tile_h, 1.0,
			pinned
				? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.55f * alpha}
				: border_idle);

	double bx = tx + (double)tile_w - 18.0;
	double by = ty + 8.0;
	if (pinned) {
		il_render_add_rect(pass, output->wlr_output, bx, by, 10.0, 10.0,
				(struct wlr_render_color){acc.r, acc.g, acc.b, 0.94f * alpha});
	} else {
		il_render_add_outline(pass, output->wlr_output, bx, by, 10.0, 10.0, 1.2, border_idle);
	}

	const double icon_draw = 54.0;
	double ix = tx + ((double)tile_w - icon_draw) * 0.5;
	double iy = ty + 14.0;
	render_app_icon(pass, output->wlr_output, server, e, ix, iy, icon_draw, alpha);

	double fpx = 1.5;
	double max_lbl = (double)tile_w - 16.0;
	double tw = il_font_measure_width(e->name, fpx);
	if (tw > max_lbl) tw = max_lbl;
	double lx = tx + ((double)tile_w - tw) * 0.5;
	il_font_draw(pass, output->wlr_output, e->name,
			lx, ty + 80.0, fpx, max_lbl, fg);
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
			(struct wlr_render_color){0.02f, 0.03f, 0.05f, 0.65f * (float)ease});

	struct wlr_box panel;
	int cols, tile_w, tile_h;
	panel_geometry(server, vp_w, vp_h, &panel, &cols, &tile_w, &tile_h);
	double py = (double)panel.y + slide_y;

	struct il_color acc = server->config.accent_color;
	struct il_color hbg = server->config.hud_bg_color;
	bool light = (0.299f * hbg.r + 0.587f * hbg.g + 0.114f * hbg.b) > 0.55f;
	struct wlr_render_color fg = light
		? (struct wlr_render_color){0.14f, 0.14f, 0.16f, alpha}
		: (struct wlr_render_color){0.94f, 0.96f, 1.0f, alpha};
	struct wlr_render_color muted = light
		? (struct wlr_render_color){0.36f, 0.34f, 0.30f, 0.92f * alpha}
		: (struct wlr_render_color){0.64f, 0.72f, 0.84f, 0.92f * alpha};
	struct wlr_render_color pborder = light
		? (struct wlr_render_color){0.35f, 0.34f, 0.30f, 0.45f * alpha}
		: (struct wlr_render_color){0.28f, 0.35f, 0.48f, 0.95f * alpha};
	struct wlr_render_color ctrl_bg = light
		? (struct wlr_render_color){fmaxf(0.0f, hbg.r - 0.05f), fmaxf(0.0f, hbg.g - 0.05f), fmaxf(0.0f, hbg.b - 0.05f), 0.94f * alpha}
		: (struct wlr_render_color){fminf(1.0f, hbg.r + 0.04f), fminf(1.0f, hbg.g + 0.04f), fminf(1.0f, hbg.b + 0.05f), 0.95f * alpha};

	il_render_add_rect(pass, output->wlr_output, panel.x, py, panel.width, panel.height,
			(struct wlr_render_color){hbg.r, hbg.g, hbg.b, 0.97f * alpha});
	il_render_add_outline(pass, output->wlr_output,
			panel.x, py, panel.width, panel.height, 1.5, pborder);

	il_font_draw_bold(pass, output->wlr_output, "Applications",
			panel.x + 28, py + 24, 2.2, 165.0, fg);

	struct wlr_box search_box, sort_boxes[3];
	launcher_header_boxes(&panel, &search_box, sort_boxes);
	double sy_off = slide_y;

	il_render_add_rect(pass, output->wlr_output,
			search_box.x, search_box.y + sy_off, search_box.width, search_box.height,
			ctrl_bg);
	il_render_add_outline(pass, output->wlr_output,
			search_box.x, search_box.y + sy_off, search_box.width, search_box.height,
			l->search_focused ? 1.8 : 1.1,
			l->search_focused
				? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.95f * alpha}
				: pborder);

	if (l->search_query[0] != '\0') {
		il_font_draw(pass, output->wlr_output, l->search_query,
				search_box.x + 14.0, search_box.y + sy_off + 12.0, 1.65,
				search_box.width - 48.0, fg);
		il_font_draw(pass, output->wlr_output, "×",
				search_box.x + search_box.width - 24.0, search_box.y + sy_off + 11.0,
				1.7, 20.0, (struct wlr_render_color){0.85f, 0.42f, 0.46f, alpha});
	} else {
		il_font_draw(pass, output->wlr_output, "Search apps...",
				search_box.x + 14.0, search_box.y + sy_off + 12.0, 1.6,
				search_box.width - 28.0, muted);
	}

	static const char *const sort_lbls[3] = { "Name", "Usage", "Newest" };
	for (int i = 0; i < 3; i++) {
		bool active = (l->sort_mode == i);
		il_render_add_rect(pass, output->wlr_output,
				sort_boxes[i].x, sort_boxes[i].y + sy_off,
				sort_boxes[i].width, sort_boxes[i].height,
				active
					? (struct wlr_render_color){acc.r, acc.g, acc.b, (light ? 0.25f : 0.35f) * alpha}
					: ctrl_bg);
		il_render_add_outline(pass, output->wlr_output,
				sort_boxes[i].x, sort_boxes[i].y + sy_off,
				sort_boxes[i].width, sort_boxes[i].height, 1.2,
				active
					? (struct wlr_render_color){acc.r, acc.g, acc.b, 0.95f * alpha}
					: pborder);
		double tw = il_font_measure_width(sort_lbls[i], 1.45);
		il_font_draw(pass, output->wlr_output, sort_lbls[i],
				sort_boxes[i].x + (sort_boxes[i].width - tw) * 0.5,
				sort_boxes[i].y + sy_off + 13.0, 1.45, sort_boxes[i].width - 8.0,
				active ? fg : muted);
	}

	double list_top = py + 74.0;
	double list_bot = py + (double)panel.height - 18.0;
	double view_h = list_bot - list_top;
	int gap = 14;

	struct il_app_entry *pinned[IL_LAUNCHER_MAX_PINNED];
	size_t pcount = show_pinned_section(server) ? resolve_pinned_list(server, pinned) : 0;
	double content_h = 0.0;
	if (pcount > 0) {
		int prows = (int)((pcount + (size_t)cols - 1) / (size_t)cols);
		content_h += 28.0 + (double)(prows * (tile_h + gap)) + 34.0;
	}
	int rows = (int)((l->filtered_count + (size_t)cols - 1) / (size_t)cols);
	content_h += (double)(rows * (tile_h + gap));
	l->max_scroll_y = fmax(0.0, content_h - view_h);
	if (l->scroll_y > l->max_scroll_y) {
		l->scroll_y = l->max_scroll_y;
	}

	pixman_region32_t list_clip;
	const pixman_region32_t *prev_clip = il_render_push_clip(
			output->wlr_output, &list_clip,
			(double)panel.x + 16.0, list_top,
			(double)panel.width - 32.0, view_h);

	double cur_y = list_top - l->scroll_y;
	if (pcount > 0) {
		il_font_draw_bold(pass, output->wlr_output, "PINNED",
				panel.x + 28, cur_y + 4.0, 1.35, 160.0,
				(struct wlr_render_color){acc.r, acc.g, acc.b, 0.95f * alpha});
		cur_y += 28.0;
		for (size_t i = 0; i < pcount; i++) {
			int row = (int)(i / (size_t)cols);
			int col = (int)(i % (size_t)cols);
			double tx = (double)(panel.x + 28 + col * (tile_w + gap));
			double ty = cur_y + (double)(row * (tile_h + gap));
			if (ty + tile_h > list_top && ty < list_bot) {
				render_launcher_tile(pass, output, server, pinned[i], tx, ty, tile_w, tile_h, alpha, true);
			}
		}
		int prows = (int)((pcount + (size_t)cols - 1) / (size_t)cols);
		cur_y += (double)(prows * (tile_h + gap));
		il_render_add_rect(pass, output->wlr_output,
				panel.x + 28, cur_y + 6.0, panel.width - 56, 1.0, pborder);
		il_font_draw_bold(pass, output->wlr_output, "ALL APPS",
				panel.x + 28, cur_y + 14.0, 1.35, 160.0, muted);
		cur_y += 34.0;
	}

	if (l->filtered_count == 0) {
		const char *empty = "No matching applications";
		double ew = il_font_measure_width(empty, 1.7);
		il_font_draw(pass, output->wlr_output, empty,
				panel.x + (panel.width - ew) * 0.5, cur_y + 48.0, 1.7,
				panel.width - 40.0, muted);
	} else {
		for (size_t i = 0; i < l->filtered_count; i++) {
			int row = (int)(i / (size_t)cols);
			int col = (int)(i % (size_t)cols);
			double tx = (double)(panel.x + 28 + col * (tile_w + gap));
			double ty = cur_y + (double)(row * (tile_h + gap));
			if (ty + tile_h <= list_top || ty >= list_bot) {
				continue;
			}
			struct il_app_entry *e = &l->entries[l->filtered[i]];
			render_launcher_tile(pass, output, server, e, tx, ty, tile_w, tile_h, alpha,
					find_pin_slot(l, e) >= 0);
		}
	}

	il_render_pop_clip(&list_clip, prev_clip);

	if (l->max_scroll_y > 1.0 && content_h > view_h) {
		double track_h = view_h;
		double thumb_h = fmax(32.0, track_h * (view_h / content_h));
		double thumb_y = list_top + (track_h - thumb_h) * (l->scroll_y / l->max_scroll_y);
		double track_x = (double)panel.x + (double)panel.width - 11.0;
		il_render_add_rect(pass, output->wlr_output, track_x, list_top, 4.0, track_h,
				(struct wlr_render_color){0.20f, 0.25f, 0.34f, 0.45f * alpha});
		il_render_add_rect(pass, output->wlr_output, track_x, thumb_y, 4.0, thumb_h,
				(struct wlr_render_color){acc.r, acc.g, acc.b, 0.85f * alpha});
	}
}
