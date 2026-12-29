#ifndef INFINILAND_WIDGETS_H
#define INFINILAND_WIDGETS_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "infiniland/config.h"

#define IL_WIDGET_API_VERSION 2
#define IL_WIDGET_MAX         32
#define IL_WIDGET_CENTER      (-9999.0)

struct il_output;
struct il_server;
struct sd_bus;
struct wl_event_source;
struct wlr_render_pass;
struct wlr_texture;

/*
 * Stable C helper table handed to every widget (built-in or external .so plugin
 * in ~/.config/infiniland/widgets/). External widgets only need this header and
 * export:  const struct il_widget_desc *il_widget_register(void);
 */
struct il_widget_api {
	void (*draw_rect)(struct wlr_render_pass *pass, struct il_output *out,
			double x, double y, double w, double h, struct il_color col);
	void (*draw_rounded_rect)(struct wlr_render_pass *pass, struct il_output *out,
			double x, double y, double w, double h, double r, struct il_color col);
	void (*draw_rounded_outline)(struct wlr_render_pass *pass, struct il_output *out,
			double x, double y, double w, double h, double r, double thick, struct il_color col);
	void (*draw_shadow)(struct wlr_render_pass *pass, struct il_output *out,
			double x, double y, double w, double h, double r, float strength);
	void (*draw_pill)(struct wlr_render_pass *pass, struct il_output *out,
			double x, double y, double w, double h);
	void (*draw_text)(struct wlr_render_pass *pass, struct il_output *out,
			const char *text, double x, double y, double size, double max_w, struct il_color col);
	void (*draw_text_bold)(struct wlr_render_pass *pass, struct il_output *out,
			const char *text, double x, double y, double size, double max_w, struct il_color col);
	double (*measure_text)(const char *text, double size);
	double (*measure_text_bold)(const char *text, double size);
	double (*line_height)(double size);
	void (*draw_texture)(struct wlr_render_pass *pass, struct il_output *out,
			struct wlr_texture *tex, double x, double y, double w, double h, float alpha);
};

struct il_widget_ctx {
	struct il_server *server;
	const struct il_theme *theme;
	const struct il_widget_api *api;
	void *user_data;
};

struct il_widget_desc {
	uint32_t api_version;
	const char *id;
	const char *name;
	bool default_enabled;
	double default_w;
	double default_h;
	/* >= 0: from left/top edge; < 0: from right/bottom edge; IL_WIDGET_CENTER: centered */
	double default_x;
	double default_y;

	void *(*init)(struct il_server *server);
	void (*fini)(void *user_data);
	void (*measure)(struct il_server *server, void *user_data,
			int vp_w, int vp_h, double *out_w, double *out_h);
	void (*render)(struct il_widget_ctx *ctx, struct wlr_render_pass *pass,
			struct il_output *output, double x, double y, double w, double h);
	bool (*on_tap)(struct il_server *server, void *user_data,
			double lx, double ly, double w, double h);
	bool (*on_drag)(struct il_server *server, void *user_data,
			double lx, double ly, double w, double h, bool final_commit);
};

typedef const struct il_widget_desc *(*il_widget_register_fn)(void);

struct il_widget_slot {
	const struct il_widget_desc *desc;
	void *dl_handle; /* non-NULL for external .so plugins */
	void *user_data;
	bool is_builtin;

	bool enabled;
	bool has_custom_pos;
	double x;
	double y;
	/* Last resolved screen rect (computed during layout/render for hit testing) */
	double rx, ry, rw, rh;
	bool visible_last;
};

/* Snapshot handed from MPRIS worker thread to compositor main thread */
struct il_media_snapshot {
	bool has_player;
	bool playing;
	char bus_name[192];
	char title[192];
	char artist[160];
	bool art_changed;
	uint32_t *art_pixels; /* premultiplied ARGB8888, owned by consumer */
	int art_w;
	int art_h;
};

/* MPRIS2 Media widget state */
struct il_media_state {
	/* Main-thread owned UI state (read without lock in render) */
	char bus_name[192];
	char title[192];
	char artist[160];
	struct wlr_texture *art_tex;
	bool playing;
	bool has_player;
	int poll_div;

	/* Wakeup pipe from background worker -> wl_event_loop */
	int wake_pipe_r;
	int wake_pipe_w;
	struct wl_event_source *wake_ev;

	/* Background worker synchronization */
	pthread_t worker_thread;
	pthread_mutex_t mu;
	pthread_cond_t cond;
	bool mu_inited;
	bool worker_started;
	bool stop;
	bool req_poll;
	char req_method[32];
	bool pending_ready;
	struct il_media_snapshot pending;
};

struct il_widgets {
	struct il_server *server;
	struct il_widget_slot slots[IL_WIDGET_MAX];
	size_t count;

	bool edit_mode;
	bool picker_open;
	double edit_anim; /* 0..1 smooth fade-in */
	int drag_idx;
	int resize_idx;      /* edit-mode corner resize widget index (e.g. weather) */
	int active_drag_idx; /* non-edit-mode interactive widget drag (e.g. weather hour scrub) */
	double drag_off_x;
	double drag_off_y;
	bool drag_moved;

	struct il_media_state media;
	struct wl_event_source *poll_timer;
	char conf_path[580];
};

void il_widgets_init(struct il_widgets *ws, struct il_server *server);
void il_widgets_fini(struct il_widgets *ws);

bool il_widgets_load_config(struct il_widgets *ws);
bool il_widgets_save_config(const struct il_widgets *ws);
void il_widgets_reset_layout(struct il_widgets *ws);

void il_widgets_set_edit_mode(struct il_server *server, bool active);
void il_widgets_toggle_edit_mode(struct il_server *server);
bool il_widgets_tick(struct il_server *server, double dt);

/* Compute resolved (x, y, w, h) for a widget slot on current viewport */
bool il_widgets_resolve_rect(struct il_widgets *ws, size_t idx,
		int vp_w, int vp_h, double *x, double *y, double *w, double *h);

/* Built-in helper exposed so render.c / launcher.c can ask whether a widget is enabled */
bool il_widgets_is_enabled(const struct il_widgets *ws, const char *id);
bool il_widgets_get_pos(struct il_widgets *ws, const char *id,
		int vp_w, int vp_h, double w, double h, double *out_x, double *out_y);

/* Input handlers (edit mode drag/hide + external/media widget tap/drag) */
bool il_widgets_handle_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_widgets_handle_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
bool il_widgets_handle_up(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

/* Render all enabled non-legacy widgets (external plugins + media) and edit-mode overlay */
void il_widgets_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);
void il_widgets_render_edit_overlay(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

/* Media widget quick poll trigger (called when media controls pressed) */
void il_widgets_media_action(struct il_server *server, const char *method);

#endif
