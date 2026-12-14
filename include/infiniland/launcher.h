#ifndef INFINILAND_LAUNCHER_H
#define INFINILAND_LAUNCHER_H

#include <stdbool.h>
#include <stddef.h>

#define IL_LAUNCHER_MAX_APPS 160
#define IL_LAUNCHER_MAX_PINNED 8

struct il_output;
struct il_server;
struct wlr_render_pass;
struct wlr_texture;

struct il_app_entry {
	char desktop_id[64];
	char name[64];
	char exec_cmd[256];
	char icon_name[128];
	bool terminal;
	float r, g, b;
	struct wlr_texture *icon_tex;
	bool icon_loaded;
};

struct il_launcher {
	bool open;
	bool populated;
	bool pins_loaded;
	double anim_t;
	double scroll_y;
	double max_scroll_y;
	double scroll_vel;
	bool inertia_active;
	size_t preload_idx;
	char pinned_ids[IL_LAUNCHER_MAX_PINNED][64];
	size_t pinned_count;
	struct il_app_entry entries[IL_LAUNCHER_MAX_APPS];
	size_t count;
};

void il_launcher_init(struct il_launcher *launcher);
void il_launcher_fini(struct il_launcher *launcher);
void il_launcher_toggle(struct il_server *server);
void il_launcher_close(struct il_server *server);
void il_launcher_scroll(struct il_server *server, double dy);
void il_launcher_start_inertia(struct il_server *server, double vy);
bool il_launcher_tick(struct il_server *server, double dt);

/* Returns true if the tap at (sx, sy) was consumed by the launcher overlay. */
bool il_launcher_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_launcher_toggle_pin_at(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_launcher_pin_id(struct il_launcher *launcher, const char *id);
void il_launcher_ensure_populated(struct il_server *server);

bool il_launcher_dock_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
void il_launcher_render_dock(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

void il_launcher_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
