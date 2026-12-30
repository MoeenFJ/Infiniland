#include "infiniland/config.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/lockscreen.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/util.h"
#include "infiniland/view.h"
#include "infiniland/weather_widget.h"
#include "infiniland/widgets.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

static double clampd(double v, double lo, double hi)
{
	return il_clampd(v, lo, hi);
}

static int clampi(int v, int lo, int hi)
{
	return il_clampi(v, lo, hi);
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

static float clampf01(float v)
{
	if (v < 0.0f) return 0.0f;
	if (v > 1.0f) return 1.0f;
	return v;
}

static float lum_rgb(struct il_color c)
{
	return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
}

static struct il_color mix_col(struct il_color a, struct il_color b, float t, float alpha)
{
	return (struct il_color){
		clampf01(a.r + (b.r - a.r) * t),
		clampf01(a.g + (b.g - a.g) * t),
		clampf01(a.b + (b.b - a.b) * t),
		clampf01(alpha),
	};
}

static struct il_color shift_col(struct il_color c, float delta, float alpha)
{
	return (struct il_color){
		clampf01(c.r + delta),
		clampf01(c.g + delta),
		clampf01(c.b + delta),
		clampf01(alpha),
	};
}

void il_theme_rebuild(struct il_config *cfg)
{
	struct il_theme *th = &cfg->theme;
	struct il_color hbg = cfg->hud_bg_color;
	struct il_color acc = cfg->accent_color;
	struct il_color grd = cfg->grid_color;
	bool light = lum_rgb(hbg) > 0.55f;
	th->is_light = light;

	th->bg = (struct il_color){cfg->bg_color.r, cfg->bg_color.g, cfg->bg_color.b, 1.0f};
	th->grid = (struct il_color){grd.r, grd.g, grd.b, clampf01(grd.a)};
	th->grid_major = light
		? mix_col(th->bg, grd, 0.55f, 1.0f)
		: mix_col(th->bg, grd, 0.45f, 1.0f);
	th->origin = (struct il_color){acc.r, acc.g, acc.b, 0.85f};

	th->accent = (struct il_color){acc.r, acc.g, acc.b, 1.0f};
	th->accent_soft = mix_col(hbg, acc, light ? 0.22f : 0.30f, 0.96f);
	th->accent_border = (struct il_color){acc.r, acc.g, acc.b, 0.95f};
	th->accent_fg = (lum_rgb(acc) > 0.55f)
		? (struct il_color){0.10f, 0.11f, 0.13f, 1.0f}
		: (struct il_color){0.98f, 0.99f, 1.0f, 1.0f};

	th->surface = (struct il_color){hbg.r, hbg.g, hbg.b, clampf01(hbg.a)};
	th->surface_alt = light
		? shift_col(hbg, -0.055f, 0.94f)
		: shift_col(hbg, 0.055f, 0.92f);
	th->surface_active = light
		? mix_col(hbg, acc, 0.20f, 0.95f)
		: mix_col(hbg, acc, 0.24f, 0.95f);
	th->scrim = light
		? (struct il_color){0.12f, 0.11f, 0.10f, 0.42f}
		: (struct il_color){0.02f, 0.03f, 0.05f, 0.64f};

	th->border = light
		? mix_col(hbg, (struct il_color){0.20f, 0.18f, 0.15f, 1.0f}, 0.28f, 0.60f)
		: mix_col(hbg, (struct il_color){0.75f, 0.82f, 0.92f, 1.0f}, 0.24f, 0.72f);
	th->border_strong = light
		? mix_col(hbg, (struct il_color){0.18f, 0.16f, 0.14f, 1.0f}, 0.45f, 0.78f)
		: mix_col(hbg, (struct il_color){0.80f, 0.86f, 0.96f, 1.0f}, 0.36f, 0.85f);

	th->fg = light
		? (struct il_color){0.15f, 0.14f, 0.13f, 1.0f}
		: (struct il_color){0.93f, 0.95f, 0.99f, 1.0f};
	th->fg_muted = light
		? (struct il_color){0.38f, 0.36f, 0.32f, 0.92f}
		: (struct il_color){0.64f, 0.71f, 0.82f, 0.92f};

	/* Slightly deeper semantic tones on light themes for strong contrast */
	th->danger = light
		? (struct il_color){0.78f, 0.22f, 0.26f, 1.0f}
		: (struct il_color){0.94f, 0.40f, 0.44f, 1.0f};
	th->danger_soft = mix_col(hbg, th->danger, light ? 0.20f : 0.28f, 0.95f);
	th->danger_fg = th->fg;

	th->warn = light
		? (struct il_color){0.76f, 0.48f, 0.08f, 1.0f}
		: (struct il_color){0.96f, 0.72f, 0.26f, 1.0f};
	th->warn_soft = mix_col(hbg, th->warn, light ? 0.20f : 0.28f, 0.95f);

	th->success = light
		? (struct il_color){0.16f, 0.56f, 0.32f, 1.0f}
		: (struct il_color){0.34f, 0.88f, 0.58f, 1.0f};
	th->success_soft = mix_col(hbg, th->success, light ? 0.22f : 0.28f, 0.95f);
	th->success_fg = th->fg;

	th->info = th->accent;

	float osk_op = clampf01((float)cfg->osk_opacity);
	struct il_color obg = cfg->osk_bg_color;
	struct il_color okey = cfg->osk_key_color;
	bool osk_light = lum_rgb(obg) > 0.55f;
	bool key_light = lum_rgb(okey) > 0.55f;
	th->osk_bg = (struct il_color){obg.r, obg.g, obg.b, osk_op};
	th->osk_bar = osk_light
		? shift_col(obg, -0.05f, osk_op)
		: shift_col(obg, 0.035f, osk_op);
	th->osk_key = (struct il_color){okey.r, okey.g, okey.b, osk_op};
	th->osk_key_mod = key_light
		? shift_col(okey, -0.08f, osk_op)
		: shift_col(okey, -0.03f, osk_op);
	th->osk_key_fg = key_light
		? (struct il_color){0.15f, 0.14f, 0.13f, 1.0f}
		: (struct il_color){0.94f, 0.96f, 1.0f, 1.0f};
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
	cfg->corner_radius = 10.0;
	cfg->resize_handle_size = 22.0;
	cfg->output_scale = 0.0; /* auto (1.5x for >=150 DPI) */

	cfg->bg_style = 0; /* IL_BG_SOLID */
	cfg->bg_strength = 0.55;
	cfg->bg_seed = 42;
	cfg->bg_show_grid = true;

	cfg->polish_rounded_corners = true;
	cfg->polish_shadows = true;
	cfg->polish_titlebar_icons = true;
	cfg->polish_refined_origin = true;
	cfg->polish_focus_glow = true;
	cfg->polish_animations = true;
	cfg->sensor_auto_rotate = true;
	cfg->sensor_rotation_lock = false;
	cfg->sensor_auto_brightness = false;

	cfg->zoom_unfocus_threshold = 0.60;
	cfg->zoom_min = 0.12;
	cfg->zoom_max = 4.00;
	cfg->edge_swipe_zone = 26.0;
	cfg->edge_swipe_dist = 42.0;
	cfg->pill_unfocus_swipe = 55.0;
	cfg->pill_overview_swipe = 220.0;
	cfg->pill_width = 240.0;
	cfg->pill_height = 8.0;
	cfg->bottom_edge_zone = 24.0;
	cfg->window_snap_px = 16.0;
	cfg->magnetic_focus_snap = true;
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
	cfg->osk_auto_show = true;
	cfg->osk_lang = 0;
	cfg->osk_bg_color = (struct il_color){0.07f, 0.085f, 0.12f, 0.96f};
	cfg->osk_key_color = (struct il_color){0.13f, 0.16f, 0.22f, 0.98f};

	cfg->launcher_sort = 0;
	cfg->launcher_cols = 6;
	cfg->launcher_auto_osk = true;
	cfg->launcher_show_pinned = true;

	cfg->screen_timeout_sec = 120;  /* 2 min */
	cfg->lock_grace_sec = 300;      /* 5 min grace after screen off */
	cfg->suspend_timeout_sec = 600; /* 10 min after screen off */
	cfg->lock_on_suspend = true;
	cfg->lock_method = 0;           /* swipe sequence */
	cfg->caffeine_mode = 0;         /* off */
	cfg->widget_grid_px = 16.0;     /* fine grid snap */
	cfg->tweak_force_fullscreen_state = false;
	il_theme_rebuild(cfg);
}

void il_config_apply(struct il_config *cfg)
{
	il_theme_rebuild(cfg);
	il_font_set_family(cfg->font_family);
	il_font_set_size_scale(cfg->font_scale);
	if (cfg->server) {
		cfg->server->canvas.unfocus_threshold = cfg->zoom_unfocus_threshold;
		cfg->server->canvas.min_zoom = cfg->zoom_min;
		cfg->server->canvas.max_zoom = cfg->zoom_max;
		cfg->server->osk.lang = cfg->osk_lang;
		cfg->server->launcher.sort_mode = cfg->launcher_sort;
		if (cfg->server->system.caffeine_mode != cfg->caffeine_mode) {
			il_system_set_caffeine(cfg->server, cfg->caffeine_mode);
		}
		/* Live-apply display scale when configured */
		struct il_output *out;
		wl_list_for_each(out, &cfg->server->outputs, link) {
			if (!out->wlr_output) continue;
			float target = (float)cfg->output_scale;
			if (target <= 0.1f) {
				int phys_w = out->wlr_output->phys_width;
				int px_w = out->wlr_output->width;
				double dpi = (phys_w > 0 && px_w > 0)
					? ((double)px_w * 25.4) / (double)phys_w : 0.0;
				target = (dpi >= 150.0) ? 1.5f : 1.0f;
			}
			if (fabsf(out->wlr_output->scale - target) > 0.01f) {
				struct wlr_output_state st;
				wlr_output_state_init(&st);
				wlr_output_state_set_scale(&st, target);
				wlr_output_commit_state(out->wlr_output, &st);
				wlr_output_state_finish(&st);
			}
		}
		/* Live-apply experimental force-fullscreen state tweak */
		struct il_view *v;
		wl_list_for_each(v, &cfg->server->views, link) {
			if (v->type == IL_VIEW_XDG && v->xdg_toplevel &&
			    v->xdg_toplevel->base && v->xdg_toplevel->base->initialized &&
			    v->xdg_toplevel->parent == NULL) {
				bool want_fs = v->client_fullscreen || cfg->tweak_force_fullscreen_state;
				if (v->xdg_toplevel->current.fullscreen != want_fs) {
					wlr_xdg_toplevel_set_fullscreen(v->xdg_toplevel, want_fs);
				}
			}
		}
		il_sensors_update_claims(&cfg->server->sensors);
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
		} else if (strcmp(k, "corner_radius") == 0) {
			cfg->corner_radius = clampd(atof(v), 0.0, 20.0);
		} else if (strcmp(k, "resize_handle_size") == 0) {
			cfg->resize_handle_size = clampd(atof(v), 12.0, 40.0);
		} else if (strcmp(k, "output_scale") == 0) {
			double sc = atof(v);
			cfg->output_scale = (sc <= 0.05) ? 0.0 : clampd(sc, 1.0, 2.5);
		} else if (strcmp(k, "bg_style") == 0) {
			cfg->bg_style = clampi(atoi(v), 0, 10);
		} else if (strcmp(k, "bg_strength") == 0) {
			cfg->bg_strength = clampd(atof(v), 0.05, 1.0);
		} else if (strcmp(k, "bg_seed") == 0) {
			cfg->bg_seed = clampi(atoi(v), 0, 999999);
		} else if (strcmp(k, "bg_show_grid") == 0) {
			cfg->bg_show_grid = parse_bool(v, cfg->bg_show_grid);
		} else if (strcmp(k, "polish_rounded_corners") == 0) {
			cfg->polish_rounded_corners = parse_bool(v, cfg->polish_rounded_corners);
		} else if (strcmp(k, "polish_shadows") == 0) {
			cfg->polish_shadows = parse_bool(v, cfg->polish_shadows);
		} else if (strcmp(k, "polish_titlebar_icons") == 0) {
			cfg->polish_titlebar_icons = parse_bool(v, cfg->polish_titlebar_icons);
		} else if (strcmp(k, "polish_refined_origin") == 0) {
			cfg->polish_refined_origin = parse_bool(v, cfg->polish_refined_origin);
		} else if (strcmp(k, "polish_focus_glow") == 0) {
			cfg->polish_focus_glow = parse_bool(v, cfg->polish_focus_glow);
		} else if (strcmp(k, "polish_animations") == 0) {
			cfg->polish_animations = parse_bool(v, cfg->polish_animations);
		} else if (strcmp(k, "sensor_auto_rotate") == 0) {
			cfg->sensor_auto_rotate = parse_bool(v, cfg->sensor_auto_rotate);
		} else if (strcmp(k, "sensor_rotation_lock") == 0) {
			cfg->sensor_rotation_lock = parse_bool(v, cfg->sensor_rotation_lock);
		} else if (strcmp(k, "sensor_auto_brightness") == 0) {
			cfg->sensor_auto_brightness = parse_bool(v, cfg->sensor_auto_brightness);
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
		} else if (strcmp(k, "pill_width") == 0) {
			cfg->pill_width = clampd(atof(v), 100.0, 440.0);
		} else if (strcmp(k, "pill_height") == 0) {
			cfg->pill_height = clampd(atof(v), 4.0, 18.0);
		} else if (strcmp(k, "bottom_edge_zone") == 0) {
			cfg->bottom_edge_zone = clampd(atof(v), 12.0, 64.0);
		} else if (strcmp(k, "window_snap_px") == 0) {
			cfg->window_snap_px = clampd(atof(v), 0.0, 48.0);
		} else if (strcmp(k, "magnetic_focus_snap") == 0) {
			cfg->magnetic_focus_snap = parse_bool(v, cfg->magnetic_focus_snap);
		} else if (strcmp(k, "palm_reject_ms") == 0) {
			cfg->palm_reject_ms = (uint32_t)clampi(atoi(v), 0, 1500);
		} else if (strcmp(k, "stylus_swap_buttons") == 0) {
			cfg->stylus_swap_buttons = parse_bool(v, cfg->stylus_swap_buttons);
		} else if (strcmp(k, "osk_floating") == 0) {
			cfg->osk_floating = parse_bool(v, cfg->osk_floating);
		} else if (strcmp(k, "osk_x") == 0) {
			double ox = atof(v);
			cfg->osk_x = (!isfinite(ox) || ox < 0.0) ? -1.0 : il_clampd(ox, 0.0, 10000.0);
		} else if (strcmp(k, "osk_y") == 0) {
			double oy = atof(v);
			cfg->osk_y = (!isfinite(oy) || oy < 0.0) ? -1.0 : il_clampd(oy, 0.0, 10000.0);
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
		} else if (strcmp(k, "osk_auto_show") == 0) {
			cfg->osk_auto_show = parse_bool(v, cfg->osk_auto_show);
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
		} else if (strcmp(k, "screen_timeout_sec") == 0) {
			cfg->screen_timeout_sec = clampi(atoi(v), 0, 3600);
		} else if (strcmp(k, "lock_grace_sec") == 0) {
			cfg->lock_grace_sec = clampi(atoi(v), 0, 3600);
		} else if (strcmp(k, "suspend_timeout_sec") == 0) {
			cfg->suspend_timeout_sec = clampi(atoi(v), 0, 7200);
		} else if (strcmp(k, "lock_on_suspend") == 0) {
			cfg->lock_on_suspend = parse_bool(v, cfg->lock_on_suspend);
		} else if (strcmp(k, "lock_method") == 0) {
			cfg->lock_method = clampi(atoi(v), 0, 2);
		} else if (strcmp(k, "caffeine_mode") == 0) {
			cfg->caffeine_mode = clampi(atoi(v), 0, 4);
		} else if (strcmp(k, "widget_grid_px") == 0) {
			cfg->widget_grid_px = clampd(atof(v), 4.0, 48.0);
		} else if (strcmp(k, "tweak_force_fullscreen_state") == 0) {
			cfg->tweak_force_fullscreen_state = parse_bool(v, cfg->tweak_force_fullscreen_state);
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
	fprintf(fp, "border_idle_w=%.1f\n", cfg->border_idle_w);
	fprintf(fp, "corner_radius=%.1f\n", cfg->corner_radius);
	fprintf(fp, "resize_handle_size=%.0f\n", cfg->resize_handle_size);
	fprintf(fp, "output_scale=%.2f\n\n", cfg->output_scale);

	fprintf(fp, "[background]\n");
	fprintf(fp, "bg_style=%d\n", cfg->bg_style);
	fprintf(fp, "bg_strength=%.2f\n", cfg->bg_strength);
	fprintf(fp, "bg_seed=%d\n", cfg->bg_seed);
	fprintf(fp, "bg_show_grid=%d\n\n", cfg->bg_show_grid ? 1 : 0);

	fprintf(fp, "[polish]\n");
	fprintf(fp, "polish_rounded_corners=%d\n", cfg->polish_rounded_corners ? 1 : 0);
	fprintf(fp, "polish_shadows=%d\n", cfg->polish_shadows ? 1 : 0);
	fprintf(fp, "polish_titlebar_icons=%d\n", cfg->polish_titlebar_icons ? 1 : 0);
	fprintf(fp, "polish_refined_origin=%d\n", cfg->polish_refined_origin ? 1 : 0);
	fprintf(fp, "polish_focus_glow=%d\n", cfg->polish_focus_glow ? 1 : 0);
	fprintf(fp, "polish_animations=%d\n\n", cfg->polish_animations ? 1 : 0);

	fprintf(fp, "[sensors]\n");
	fprintf(fp, "sensor_auto_rotate=%d\n", cfg->sensor_auto_rotate ? 1 : 0);
	fprintf(fp, "sensor_rotation_lock=%d\n", cfg->sensor_rotation_lock ? 1 : 0);
	fprintf(fp, "sensor_auto_brightness=%d\n\n", cfg->sensor_auto_brightness ? 1 : 0);

	fprintf(fp, "[canvas]\n");
	fprintf(fp, "zoom_unfocus_threshold=%.2f\n", cfg->zoom_unfocus_threshold);
	fprintf(fp, "zoom_min=%.2f\n", cfg->zoom_min);
	fprintf(fp, "zoom_max=%.2f\n", cfg->zoom_max);
	fprintf(fp, "edge_swipe_zone=%.0f\n", cfg->edge_swipe_zone);
	fprintf(fp, "edge_swipe_dist=%.0f\n", cfg->edge_swipe_dist);
	fprintf(fp, "pill_unfocus_swipe=%.0f\n", cfg->pill_unfocus_swipe);
	fprintf(fp, "pill_overview_swipe=%.0f\n", cfg->pill_overview_swipe);
	fprintf(fp, "pill_width=%.0f\n", cfg->pill_width);
	fprintf(fp, "pill_height=%.1f\n", cfg->pill_height);
	fprintf(fp, "bottom_edge_zone=%.0f\n", cfg->bottom_edge_zone);
	fprintf(fp, "window_snap_px=%.0f\n", cfg->window_snap_px);
	fprintf(fp, "magnetic_focus_snap=%d\n", cfg->magnetic_focus_snap ? 1 : 0);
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
	fprintf(fp, "osk_auto_show=%d\n", cfg->osk_auto_show ? 1 : 0);
	fprintf(fp, "osk_lang=%d\n", cfg->osk_lang);
	fprintf(fp, "osk_bg_color=%s\n", obg);
	fprintf(fp, "osk_key_color=%s\n\n", okey);

	fprintf(fp, "[launcher]\n");
	fprintf(fp, "launcher_sort=%d\n", cfg->launcher_sort);
	fprintf(fp, "launcher_cols=%d\n", cfg->launcher_cols);
	fprintf(fp, "launcher_auto_osk=%d\n", cfg->launcher_auto_osk ? 1 : 0);
	fprintf(fp, "launcher_show_pinned=%d\n\n", cfg->launcher_show_pinned ? 1 : 0);

	fprintf(fp, "[security]\n");
	fprintf(fp, "screen_timeout_sec=%d\n", cfg->screen_timeout_sec);
	fprintf(fp, "lock_grace_sec=%d\n", cfg->lock_grace_sec);
	fprintf(fp, "suspend_timeout_sec=%d\n", cfg->suspend_timeout_sec);
	fprintf(fp, "lock_on_suspend=%d\n", cfg->lock_on_suspend ? 1 : 0);
	fprintf(fp, "lock_method=%d\n", cfg->lock_method);
	fprintf(fp, "caffeine_mode=%d\n\n", cfg->caffeine_mode);

	fprintf(fp, "[widgets]\n");
	fprintf(fp, "widget_grid_px=%.0f\n\n", cfg->widget_grid_px);

	fprintf(fp, "[tweaks]\n");
	fprintf(fp, "tweak_force_fullscreen_state=%d\n", cfg->tweak_force_fullscreen_state ? 1 : 0);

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
	bool widgets_changed = false;
	bool weather_changed = false;
	bool lock_cmd = false;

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
			} else if (ev->len > 0 && strcmp(ev->name, "widgets.conf") == 0) {
				widgets_changed = true;
			} else if (ev->len > 0 && strcmp(ev->name, "weather.conf") == 0) {
				weather_changed = true;
			} else if (ev->len > 0 && strcmp(ev->name, "lock.cmd") == 0) {
				lock_cmd = true;
			}
			off += sizeof(struct inotify_event) + ev->len;
		}
	}

	if (changed) {
		il_config_load(cfg);
		il_config_apply(cfg);
	}
	if (widgets_changed && cfg->server) {
		il_widgets_load_config(&cfg->server->widgets);
		il_sensors_update_claims(&cfg->server->sensors);
		il_outputs_damage_all(cfg->server);
	}
	if (weather_changed && cfg->server) {
		il_weather_widget_reload_config(cfg->server);
	}
	if (lock_cmd && cfg->server) {
		char cpath[580];
		snprintf(cpath, sizeof(cpath), "%s/lock.cmd", cfg->config_dir);
		FILE *cf = fopen(cpath, "r");
		if (cf) {
			char cmd[64] = {0};
			if (fgets(cmd, sizeof(cmd), cf)) {
				char *c = trim(cmd);
				if (strcmp(c, "lock") == 0) {
					il_lockscreen_lock(cfg->server);
				} else if (strcmp(c, "enroll_swipe") == 0) {
					il_lockscreen_start_enroll(cfg->server, 1);
				} else if (strcmp(c, "enroll_knock") == 0) {
					il_lockscreen_start_enroll(cfg->server, 2);
				} else if (strcmp(c, "clear_swipe") == 0) {
					il_lockscreen_clear_secrets(&cfg->server->lockscreen, 1);
				} else if (strcmp(c, "clear_knock") == 0) {
					il_lockscreen_clear_secrets(&cfg->server->lockscreen, 2);
				} else if (strcmp(c, "clear_all") == 0) {
					il_lockscreen_clear_secrets(&cfg->server->lockscreen, 0);
				} else if (strcmp(c, "edit_widgets") == 0) {
					il_widgets_set_edit_mode(cfg->server, true);
				} else if (strcmp(c, "reset_widgets") == 0) {
					il_widgets_reset_layout(&cfg->server->widgets);
				}
			}
			fclose(cf);
			unlink(cpath);
		}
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
