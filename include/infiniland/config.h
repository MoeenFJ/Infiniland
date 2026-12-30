#ifndef INFINILAND_CONFIG_H
#define INFINILAND_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

struct il_server;
struct wl_event_source;

struct il_color {
	float r, g, b, a;
};

/*
 * Semantic theme palette derived from il_config.
 * Every compositor UI surface (HUD, panels, dock, launcher, overview, OSK,
 * window chrome, controls, minimap) reads from cfg->theme so changing a theme
 * updates the entire DE consistently with readable light/dark contrast.
 */
struct il_theme {
	bool is_light;

	/* Canvas */
	struct il_color bg;
	struct il_color grid;
	struct il_color grid_major;
	struct il_color origin;

	/* Brand / active accent */
	struct il_color accent;
	struct il_color accent_soft;
	struct il_color accent_border;
	struct il_color accent_fg;

	/* Surfaces & borders */
	struct il_color surface;        /* HUD pills, panels, dock, minimap, launcher */
	struct il_color surface_alt;    /* buttons, cards, inputs, list rows */
	struct il_color surface_active; /* active/selected rows & chips */
	struct il_color scrim;          /* modal backdrop dim */
	struct il_color border;
	struct il_color border_strong;

	/* Typography */
	struct il_color fg;
	struct il_color fg_muted;

	/* Harmonized status colors */
	struct il_color danger;
	struct il_color danger_soft;
	struct il_color danger_fg;
	struct il_color warn;
	struct il_color warn_soft;
	struct il_color success;
	struct il_color success_soft;
	struct il_color success_fg;
	struct il_color info;

	/* On-screen keyboard */
	struct il_color osk_bg;
	struct il_color osk_bar;
	struct il_color osk_key;
	struct il_color osk_key_mod;
	struct il_color osk_key_fg;
};

struct il_config {
	struct il_server *server;
	int inotify_fd;
	int watch_dir_wd;
	struct wl_event_source *inotify_ev;
	char config_dir[512];
	char config_path[560];

	/* Appearance */
	char font_family[128];
	double font_scale;
	struct il_color bg_color;
	struct il_color grid_color;
	struct il_color accent_color;
	struct il_color hud_bg_color;
	double border_active_w;
	double border_idle_w;
	double corner_radius;       /* unified UI corner rounding (px) */
	double resize_handle_size;  /* corner resize bracket length (px) */
	double output_scale;        /* 0 = auto HiDPI, else 1.0 .. 2.5 */

	/* Background (patterns & procedural infinite chunks) */
	int bg_style;         /* enum il_bg_style */
	double bg_strength;   /* 0.05 .. 1.0 */
	int bg_seed;          /* procedural world seed */
	bool bg_show_grid;    /* adaptive world dot/major grid overlay */

	/* Visual polish (all on by default, toggleable in Settings) */
	bool polish_rounded_corners;
	bool polish_shadows;
	bool polish_titlebar_icons;
	bool polish_refined_origin;
	bool polish_focus_glow;
	bool polish_animations;

	/* Sensors (iio-sensor-proxy) */
	bool sensor_auto_rotate;
	bool sensor_rotation_lock;
	bool sensor_auto_brightness;

	/* Canvas & Gestures */
	double zoom_unfocus_threshold;
	double zoom_min;
	double zoom_max;
	double edge_swipe_zone;
	double edge_swipe_dist;
	double pill_unfocus_swipe;
	double pill_overview_swipe;
	double pill_width;          /* bottom gesture pill width (px) */
	double pill_height;         /* bottom gesture pill height (px) */
	double bottom_edge_zone;    /* bottom-edge swipe zone when unfocused (px) */
	double window_snap_px;      /* window-to-window magnetic snap distance (px) */
	bool magnetic_focus_snap;   /* snap camera onto nearly-fullscreen window */
	uint32_t palm_reject_ms;

	/* Input & OSK */
	bool stylus_swap_buttons;
	bool osk_floating;
	double osk_x;
	double osk_y;
	double osk_width_frac;
	double osk_height_px;
	double osk_width_frac_portrait;
	double osk_height_px_portrait;
	double osk_opacity;
	bool osk_show_fn_row;
	bool osk_show_num_row;
	bool osk_show_arrows;
	bool osk_key_preview;
	bool osk_auto_show;
	int osk_lang; /* 0 = EN, 1 = FA */
	struct il_color osk_bg_color;
	struct il_color osk_key_color;

	/* Launcher */
	int launcher_sort; /* 0 = name, 1 = usage, 2 = newest */
	int launcher_cols;
	bool launcher_auto_osk;
	bool launcher_show_pinned;

	/* Security, Idle & Power */
	int screen_timeout_sec;    /* 0 = never, else seconds before screen blanks */
	int lock_grace_sec;        /* seconds after blank before lock engages (0 = immediate) */
	int suspend_timeout_sec;   /* 0 = never, else seconds after blank before suspend */
	bool lock_on_suspend;      /* auto-lock before PrepareForSleep / power button */
	int lock_method;           /* 0 = swipe sequence, 1 = knock code, 2 = password only */
	int caffeine_mode;         /* 0 = off, 1 = on, 2 = 30m, 3 = 1h, 4 = 2h */
	double widget_grid_px;     /* fine snap grid size in widget edit mode (px) */

	/* Experimental Tweaks */
	bool tweak_force_fullscreen_state; /* advertise fullscreen state so apps hide internal titlebars */

	/* Derived runtime palette (rebuilt by il_config_apply / il_theme_rebuild) */
	struct il_theme theme;
};

void il_theme_rebuild(struct il_config *cfg);
void il_config_set_defaults(struct il_config *cfg);
void il_config_init(struct il_config *cfg, struct il_server *server);
void il_config_fini(struct il_config *cfg);
bool il_config_load(struct il_config *cfg);
bool il_config_save(const struct il_config *cfg);
void il_config_apply(struct il_config *cfg);

#endif
