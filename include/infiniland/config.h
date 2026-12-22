#ifndef INFINILAND_CONFIG_H
#define INFINILAND_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

struct il_server;
struct wl_event_source;

struct il_color {
	float r, g, b, a;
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

	/* Canvas & Gestures */
	double zoom_unfocus_threshold;
	double zoom_min;
	double zoom_max;
	double edge_swipe_zone;
	double edge_swipe_dist;
	double pill_unfocus_swipe;
	double pill_overview_swipe;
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
	int osk_lang; /* 0 = EN, 1 = FA */
	struct il_color osk_bg_color;
	struct il_color osk_key_color;

	/* Launcher */
	int launcher_sort; /* 0 = name, 1 = usage, 2 = newest */
	int launcher_cols;
	bool launcher_auto_osk;
	bool launcher_show_pinned;
};

void il_config_set_defaults(struct il_config *cfg);
void il_config_init(struct il_config *cfg, struct il_server *server);
void il_config_fini(struct il_config *cfg);
bool il_config_load(struct il_config *cfg);
bool il_config_save(const struct il_config *cfg);
void il_config_apply(struct il_config *cfg);

#endif
