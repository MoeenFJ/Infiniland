#include "infiniland/config.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/server.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

static double clampd(double v, double lo, double hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static int clampi(int v, int lo, int hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static bool parse_hex_color(const char *s, struct il_color *out)
{
	if (!s) {
		return false;
	}
	if (*s == '#') {
		s++;
	}
	size_t n = strlen(s);
	unsigned int r = 0, g = 0, b = 0, a = 255;
	if (n == 6 && sscanf(s, "%02x%02x%02x", &r, &g, &b) == 3) {
		out->r = (float)r / 255.0f;
		out->g = (float)g / 255.0f;
		out->b = (float)b / 255.0f;
		return true;
	}
	if (n == 8 && sscanf(s, "%02x%02x%02x%02x", &r, &g, &b, &a) == 4) {
		out->r = (float)r / 255.0f;
		out->g = (float)g / 255.0f;
		out->b = (float)b / 255.0f;
		out->a = (float)a / 255.0f;
		return true;
	}
	return false;
}

static void format_hex_rgb(const struct il_color *c, char *buf, size_t sz)
{
	unsigned int r = (unsigned int)clampi((int)(c->r * 255.0f + 0.5f), 0, 255);
	unsigned int g = (unsigned int)clampi((int)(c->g * 255.0f + 0.5f), 0, 255);
	unsigned int b = (unsigned int)clampi((int)(c->b * 255.0f + 0.5f), 0, 255);
	snprintf(buf, sz, "#%02x%02x%02x", r, g, b);
}

static bool parse_bool(const char *s, bool def)
{
	if (!s || !s[0]) return def;
	if (strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0 ||
	    strcasecmp(s, "yes") == 0 || strcasecmp(s, "on") == 0) {
		return true;
	}
	if (strcmp(s, "0") == 0 || strcasecmp(s, "false") == 0 ||
	    strcasecmp(s, "no") == 0 || strcasecmp(s, "off") == 0) {
		return false;
	}
	return def;
}

static char *trim(char *s)
{
	while (*s && isspace((unsigned char)*s)) s++;
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
	return s;
}

static void mkdir_p(const char *dir)
{
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s", dir);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	mkdir(tmp, 0755);
}

static bool resolve_paths(struct il_config *cfg)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	if (xdg && xdg[0]) {
		snprintf(cfg->config_dir, sizeof(cfg->config_dir), "%.480s/infiniland", xdg);
	} else {
		const char *home = getenv("HOME");
		if (!home || !home[0]) {
			return false;
		}
		snprintf(cfg->config_dir, sizeof(cfg->config_dir), "%.450s/.config/infiniland", home);
	}
	snprintf(cfg->config_path, sizeof(cfg->config_path), "%.510s/config.conf", cfg->config_dir);
	return true;
}

void il_config_set_defaults(struct il_config *cfg)
{
	snprintf(cfg->font_family, sizeof(cfg->font_family), "Sans");
	cfg->font_scale = 1.0;

	cfg->bg_color = (struct il_color){0.085f, 0.098f, 0.125f, 1.0f};
	cfg->grid_color = (struct il_color){0.17f, 0.21f, 0.28f, 0.45f};
	cfg->accent_color = (struct il_color){0.35f, 0.88f, 0.86f, 1.0f};
	cfg->hud_bg_color = (struct il_color){0.09f, 0.11f, 0.16f, 0.90f};
	cfg->border_active_w = 2.0;
	cfg->border_idle_w = 1.0;

	cfg->zoom_unfocus_threshold = 0.60;
	cfg->zoom_min = 0.12;
	cfg->zoom_max = 4.00;
	cfg->edge_swipe_zone = 26.0;
	cfg->edge_swipe_dist = 42.0;
	cfg->pill_unfocus_swipe = 55.0;
	cfg->pill_overview_swipe = 220.0;
	cfg->palm_reject_ms = 300;

	cfg->stylus_swap_buttons = true;
	cfg->osk_floating = false;
	cfg->osk_x = -1.0;
	cfg->osk_y = -1.0;
	cfg->osk_width_frac = 0.96;
	cfg->osk_height_px = 290.0;
	cfg->osk_width_frac_portrait = 0.98;
	cfg->osk_height_px_portrait = 320.0;
	cfg->osk_opacity = 0.96;
	cfg->osk_show_fn_row = true;
	cfg->osk_show_num_row = true;
	cfg->osk_show_arrows = true;
	cfg->osk_key_preview = true;
	cfg->osk_lang = 0;
	cfg->osk_bg_color = (struct il_color){0.07f, 0.085f, 0.12f, 0.96f};
	cfg->osk_key_color = (struct il_color){0.13f, 0.16f, 0.22f, 0.98f};

	cfg->launcher_sort = 0;
	cfg->launcher_cols = 6;
	cfg->launcher_auto_osk = true;
	cfg->launcher_show_pinned = true;
}

void il_config_apply(struct il_config *cfg)
{
	il_font_set_family(cfg->font_family);
	il_font_set_size_scale(cfg->font_scale);
	if (cfg->server) {
		cfg->server->canvas.unfocus_threshold = cfg->zoom_unfocus_threshold;
		cfg->server->canvas.min_zoom = cfg->zoom_min;
		cfg->server->canvas.max_zoom = cfg->zoom_max;
		cfg->server->osk.lang = cfg->osk_lang;
		cfg->server->launcher.sort_mode = cfg->launcher_sort;
		il_outputs_damage_all(cfg->server);
	}
}

bool il_config_load(struct il_config *cfg)
{
	if (!cfg->config_path[0] && !resolve_paths(cfg)) {
		return false;
	}
	FILE *fp = fopen(cfg->config_path, "r");
	if (!fp) {
		return false;
	}

	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		char *s = trim(line);
		if (!s[0] || s[0] == '#' || s[0] == ';' || s[0] == '[') {
			continue;
		}
		char *eq = strchr(s, '=');
		if (!eq) {
			continue;
		}
		*eq = '\0';
		char *k = trim(s);
		char *v = trim(eq + 1);

		if (strcmp(k, "font_family") == 0) {
			snprintf(cfg->font_family, sizeof(cfg->font_family), "%s", v[0] ? v : "Sans");
		} else if (strcmp(k, "font_scale") == 0) {
			cfg->font_scale = clampd(atof(v), 0.7, 2.0);
		} else if (strcmp(k, "bg_color") == 0) {
			parse_hex_color(v, &cfg->bg_color);
		} else if (strcmp(k, "grid_color") == 0) {
			parse_hex_color(v, &cfg->grid_color);
		} else if (strcmp(k, "grid_alpha") == 0) {
			cfg->grid_color.a = (float)clampd(atof(v), 0.0, 1.0);
		} else if (strcmp(k, "accent_color") == 0) {
			parse_hex_color(v, &cfg->accent_color);
		} else if (strcmp(k, "hud_bg_color") == 0) {
			parse_hex_color(v, &cfg->hud_bg_color);
		} else if (strcmp(k, "hud_bg_alpha") == 0) {
			cfg->hud_bg_color.a = (float)clampd(atof(v), 0.1, 1.0);
		} else if (strcmp(k, "border_active_w") == 0) {
			cfg->border_active_w = clampd(atof(v), 1.0, 6.0);
		} else if (strcmp(k, "border_idle_w") == 0) {
			cfg->border_idle_w = clampd(atof(v), 0.0, 4.0);
		} else if (strcmp(k, "zoom_unfocus_threshold") == 0) {
			cfg->zoom_unfocus_threshold = clampd(atof(v), 0.25, 0.95);
		} else if (strcmp(k, "zoom_min") == 0) {
			cfg->zoom_min = clampd(atof(v), 0.05, 0.50);
		} else if (strcmp(k, "zoom_max") == 0) {
			cfg->zoom_max = clampd(atof(v), 1.50, 8.00);
		} else if (strcmp(k, "edge_swipe_zone") == 0) {
			cfg->edge_swipe_zone = clampd(atof(v), 10.0, 64.0);
		} else if (strcmp(k, "edge_swipe_dist") == 0) {
			cfg->edge_swipe_dist = clampd(atof(v), 20.0, 140.0);
		} else if (strcmp(k, "pill_unfocus_swipe") == 0) {
			cfg->pill_unfocus_swipe = clampd(atof(v), 16.0, 160.0);
		} else if (strcmp(k, "pill_overview_swipe") == 0) {
			cfg->pill_overview_swipe = clampd(atof(v), 80.0, 480.0);
		} else if (strcmp(k, "palm_reject_ms") == 0) {
			cfg->palm_reject_ms = (uint32_t)clampi(atoi(v), 0, 1500);
		} else if (strcmp(k, "stylus_swap_buttons") == 0) {
			cfg->stylus_swap_buttons = parse_bool(v, cfg->stylus_swap_buttons);
		} else if (strcmp(k, "osk_floating") == 0) {
			cfg->osk_floating = parse_bool(v, cfg->osk_floating);
		} else if (strcmp(k, "osk_x") == 0) {
			cfg->osk_x = atof(v);
		} else if (strcmp(k, "osk_y") == 0) {
			cfg->osk_y = atof(v);
		} else if (strcmp(k, "osk_width_frac") == 0) {
			cfg->osk_width_frac = clampd(atof(v), 0.35, 1.0);
		} else if (strcmp(k, "osk_height_px") == 0) {
			cfg->osk_height_px = clampd(atof(v), 160.0, 600.0);
		} else if (strcmp(k, "osk_width_frac_portrait") == 0) {
			cfg->osk_width_frac_portrait = clampd(atof(v), 0.45, 1.0);
		} else if (strcmp(k, "osk_height_px_portrait") == 0) {
			cfg->osk_height_px_portrait = clampd(atof(v), 180.0, 700.0);
		} else if (strcmp(k, "osk_opacity") == 0) {
			cfg->osk_opacity = clampd(atof(v), 0.40, 1.0);
		} else if (strcmp(k, "osk_show_fn_row") == 0) {
			cfg->osk_show_fn_row = parse_bool(v, cfg->osk_show_fn_row);
		} else if (strcmp(k, "osk_show_num_row") == 0) {
			cfg->osk_show_num_row = parse_bool(v, cfg->osk_show_num_row);
		} else if (strcmp(k, "osk_show_arrows") == 0) {
			cfg->osk_show_arrows = parse_bool(v, cfg->osk_show_arrows);
		} else if (strcmp(k, "osk_key_preview") == 0) {
			cfg->osk_key_preview = parse_bool(v, cfg->osk_key_preview);
		} else if (strcmp(k, "osk_lang") == 0) {
			cfg->osk_lang = clampi(atoi(v), 0, 1);
		} else if (strcmp(k, "osk_bg_color") == 0) {
			parse_hex_color(v, &cfg->osk_bg_color);
		} else if (strcmp(k, "osk_key_color") == 0) {
			parse_hex_color(v, &cfg->osk_key_color);
		} else if (strcmp(k, "launcher_sort") == 0) {
			cfg->launcher_sort = clampi(atoi(v), 0, 2);
		} else if (strcmp(k, "launcher_cols") == 0) {
			cfg->launcher_cols = clampi(atoi(v), 3, 10);
		} else if (strcmp(k, "launcher_auto_osk") == 0) {
			cfg->launcher_auto_osk = parse_bool(v, cfg->launcher_auto_osk);
		} else if (strcmp(k, "launcher_show_pinned") == 0) {
			cfg->launcher_show_pinned = parse_bool(v, cfg->launcher_show_pinned);
		}
	}

	fclose(fp);
	if (cfg->pill_overview_swipe < cfg->pill_unfocus_swipe + 30.0) {
		cfg->pill_overview_swipe = cfg->pill_unfocus_swipe + 30.0;
	}
	wlr_log(WLR_INFO, "Loaded config from %s (font=%s, unfocus=%.2f)",
			cfg->config_path, cfg->font_family, cfg->zoom_unfocus_threshold);
	return true;
}

bool il_config_save(const struct il_config *cfg)
{
	if (!cfg->config_dir[0] || !cfg->config_path[0]) {
		return false;
	}
	mkdir_p(cfg->config_dir);

	char tmp[580];
	snprintf(tmp, sizeof(tmp), "%s.tmp", cfg->config_path);
	FILE *fp = fopen(tmp, "w");
	if (!fp) {
		return false;
	}

	char bg[16], grid[16], acc[16], hud[16], obg[16], okey[16];
	format_hex_rgb(&cfg->bg_color, bg, sizeof(bg));
	format_hex_rgb(&cfg->grid_color, grid, sizeof(grid));
	format_hex_rgb(&cfg->accent_color, acc, sizeof(acc));
	format_hex_rgb(&cfg->hud_bg_color, hud, sizeof(hud));
	format_hex_rgb(&cfg->osk_bg_color, obg, sizeof(obg));
	format_hex_rgb(&cfg->osk_key_color, okey, sizeof(okey));

	fprintf(fp, "# Infiniland configuration (live-reloaded automatically)\n\n");
	fprintf(fp, "[appearance]\n");
	fprintf(fp, "font_family=%s\n", cfg->font_family);
	fprintf(fp, "font_scale=%.2f\n", cfg->font_scale);
	fprintf(fp, "bg_color=%s\n", bg);
	fprintf(fp, "grid_color=%s\n", grid);
	fprintf(fp, "grid_alpha=%.2f\n", cfg->grid_color.a);
	fprintf(fp, "accent_color=%s\n", acc);
	fprintf(fp, "hud_bg_color=%s\n", hud);
	fprintf(fp, "hud_bg_alpha=%.2f\n", cfg->hud_bg_color.a);
	fprintf(fp, "border_active_w=%.1f\n", cfg->border_active_w);
	fprintf(fp, "border_idle_w=%.1f\n\n", cfg->border_idle_w);

	fprintf(fp, "[canvas]\n");
	fprintf(fp, "zoom_unfocus_threshold=%.2f\n", cfg->zoom_unfocus_threshold);
	fprintf(fp, "zoom_min=%.2f\n", cfg->zoom_min);
	fprintf(fp, "zoom_max=%.2f\n", cfg->zoom_max);
	fprintf(fp, "edge_swipe_zone=%.0f\n", cfg->edge_swipe_zone);
	fprintf(fp, "edge_swipe_dist=%.0f\n", cfg->edge_swipe_dist);
	fprintf(fp, "pill_unfocus_swipe=%.0f\n", cfg->pill_unfocus_swipe);
	fprintf(fp, "pill_overview_swipe=%.0f\n", cfg->pill_overview_swipe);
	fprintf(fp, "palm_reject_ms=%u\n", cfg->palm_reject_ms);
	fprintf(fp, "stylus_swap_buttons=%d\n\n", cfg->stylus_swap_buttons ? 1 : 0);

	fprintf(fp, "[osk]\n");
	fprintf(fp, "osk_floating=%d\n", cfg->osk_floating ? 1 : 0);
	fprintf(fp, "osk_x=%.0f\n", cfg->osk_x);
	fprintf(fp, "osk_y=%.0f\n", cfg->osk_y);
	fprintf(fp, "osk_width_frac=%.2f\n", cfg->osk_width_frac);
	fprintf(fp, "osk_height_px=%.0f\n", cfg->osk_height_px);
	fprintf(fp, "osk_width_frac_portrait=%.2f\n", cfg->osk_width_frac_portrait);
	fprintf(fp, "osk_height_px_portrait=%.0f\n", cfg->osk_height_px_portrait);
	fprintf(fp, "osk_opacity=%.2f\n", cfg->osk_opacity);
	fprintf(fp, "osk_show_fn_row=%d\n", cfg->osk_show_fn_row ? 1 : 0);
	fprintf(fp, "osk_show_num_row=%d\n", cfg->osk_show_num_row ? 1 : 0);
	fprintf(fp, "osk_show_arrows=%d\n", cfg->osk_show_arrows ? 1 : 0);
	fprintf(fp, "osk_key_preview=%d\n", cfg->osk_key_preview ? 1 : 0);
	fprintf(fp, "osk_lang=%d\n", cfg->osk_lang);
	fprintf(fp, "osk_bg_color=%s\n", obg);
	fprintf(fp, "osk_key_color=%s\n\n", okey);

	fprintf(fp, "[launcher]\n");
	fprintf(fp, "launcher_sort=%d\n", cfg->launcher_sort);
	fprintf(fp, "launcher_cols=%d\n", cfg->launcher_cols);
	fprintf(fp, "launcher_auto_osk=%d\n", cfg->launcher_auto_osk ? 1 : 0);
	fprintf(fp, "launcher_show_pinned=%d\n", cfg->launcher_show_pinned ? 1 : 0);

	if (fclose(fp) != 0) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, cfg->config_path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

static int on_inotify(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_config *cfg = data;
	char buf[4096];
	bool changed = false;

	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		size_t off = 0;
		while (off + sizeof(struct inotify_event) <= (size_t)n) {
			const struct inotify_event *ev = (const struct inotify_event *)(buf + off);
			if (ev->len > 0 && strcmp(ev->name, "config.conf") == 0) {
				changed = true;
			}
			off += sizeof(struct inotify_event) + ev->len;
		}
	}

	if (changed) {
		il_config_load(cfg);
		il_config_apply(cfg);
	}
	return 0;
}

void il_config_init(struct il_config *cfg, struct il_server *server)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->server = server;
	cfg->inotify_fd = -1;
	cfg->watch_dir_wd = -1;
	il_config_set_defaults(cfg);

	if (resolve_paths(cfg)) {
		mkdir_p(cfg->config_dir);
		if (!il_config_load(cfg)) {
			il_config_save(cfg);
		}
		cfg->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		if (cfg->inotify_fd >= 0) {
			cfg->watch_dir_wd = inotify_add_watch(cfg->inotify_fd, cfg->config_dir,
					IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
			cfg->inotify_ev = wl_event_loop_add_fd(server->wl_event_loop,
					cfg->inotify_fd, WL_EVENT_READABLE, on_inotify, cfg);
		}
	}
}

void il_config_fini(struct il_config *cfg)
{
	if (cfg->inotify_ev) {
		wl_event_source_remove(cfg->inotify_ev);
		cfg->inotify_ev = NULL;
	}
	if (cfg->inotify_fd >= 0) {
		close(cfg->inotify_fd);
		cfg->inotify_fd = -1;
	}
	cfg->watch_dir_wd = -1;
}
