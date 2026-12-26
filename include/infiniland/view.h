#ifndef INFINILAND_VIEW_H
#define INFINILAND_VIEW_H

#include <stdbool.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

#define IL_VIEW_TITLEBAR_H 34.0
#define IL_VIEW_BTN_W      34.0
#define IL_VIEW_RESIZE_GRIP 28.0
#define IL_VIEW_CORNER_PX  24.0

struct il_output;
struct il_server;
struct wlr_render_pass;
struct wlr_surface;
struct wlr_xdg_toplevel;
struct wlr_xdg_toplevel_decoration_v1;
struct wlr_xwayland_surface;

/*
 * Modular view kind supporting both Wayland xdg-shell and XWayland views
 * uniformly across canvas, input, persistence, and rendering code.
 */
enum il_view_type {
	IL_VIEW_XDG = 0,
	IL_VIEW_XWAYLAND,
};

enum il_chrome_hit {
	IL_CHROME_NONE = 0,
	IL_CHROME_SURFACE,
	IL_CHROME_DRAG,
	IL_CHROME_MAXIMIZE,
	IL_CHROME_CLOSE,
	IL_CHROME_RESIZE_TL,
	IL_CHROME_RESIZE_TR,
	IL_CHROME_RESIZE_BL,
	IL_CHROME_RESIZE_BR,
};

struct il_view {
	struct wl_list link; /* il_server.views (head = topmost) */
	struct il_server *server;
	enum il_view_type type;

	struct wlr_xdg_toplevel *xdg_toplevel;
	struct wlr_xdg_toplevel_decoration_v1 *decoration;
	struct wlr_xwayland_surface *xwayland_surface;

	/* World-space top-left position and logical size */
	double wx;
	double wy;
	int width;
	int height;
	bool mapped;
	/* Keep minimized XWayland fullscreen/game windows as clickable canvas cards */
	bool minimized_on_canvas;

	/* Saved pre-maximize world geometry */
	bool maximized;
	bool client_fullscreen;
	double saved_wx, saved_wy;
	int saved_w, saved_h;

	/* Corner resize anchor (keeps opposite edge pinned on commit) */
	bool pin_right;
	bool pin_bottom;
	double pinned_right_wx;
	double pinned_bottom_wy;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;

	/* XWayland-specific listeners */
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener request_configure;
	struct wl_listener request_minimize;
	struct wl_listener request_activate;
	struct wl_listener set_title;
	struct wl_listener set_class;
	struct wl_event_source *restore_activate_timer;
};

void il_xdg_shell_init(struct il_server *server);
void il_xwayland_init(struct il_server *server);
void il_xwayland_fini(struct il_server *server);

struct il_view *il_xwayland_or_at(struct il_server *server,
		double wx, double wy, struct wlr_surface **out_surface,
		double *out_sx, double *out_sy);
void il_xwayland_render_or(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h, const struct timespec *now);
void il_xwayland_sync_geometry(struct il_view *view);
void il_xwayland_set_activated(struct il_view *view, bool activated);

struct wlr_surface *il_view_surface(const struct il_view *view);
static inline bool il_view_is_visible(const struct il_view *view)
{
	return view && (view->mapped || view->minimized_on_canvas);
}
struct il_view *il_view_parent(const struct il_view *view);
struct il_view *il_view_from_wlr_surface(struct il_server *server,
		struct wlr_surface *surface);
const char *il_view_title(const struct il_view *view);
const char *il_view_app_id(const struct il_view *view);
void il_view_send_close(struct il_view *view);
void il_view_set_size(struct il_view *view, int width, int height);
void il_view_set_activated(struct il_view *view, bool activated);
void il_view_place_initial(struct il_view *view);
void il_view_apply_resize_commit(struct il_view *view,
		int new_w, int new_h, int geo_x, int geo_y);
void il_view_clear_focus_refs(struct il_view *view);

void il_view_focus(struct il_view *view);
/* Activate view and smoothly zoom/pan camera so the full window fits the screen. */
bool il_view_focus_frame(struct il_view *view);
/* Resize view minimally (expand shorter axis only) to match screen aspect ratio, then focus/frame it. */
bool il_view_fit_and_focus(struct il_view *view);
void il_view_move_world(struct il_view *view, double wx, double wy);

/* Move view with magnetic edge-to-edge snapping against neighboring views. */
void il_view_move_snapped(struct il_view *view, double cand_wx, double cand_wy);
void il_view_clear_snap_guides(struct il_server *server);

void il_view_toggle_maximize(struct il_view *view);
void il_view_get_world_box(const struct il_view *view,
		double *wx, double *wy, double *ww, double *wh);

enum il_chrome_hit il_view_chrome_hit_test(const struct il_view *view,
		double wx, double wy);

/*
 * Hit-test views in top-to-bottom stacking order at world point (wx, wy).
 * When unfocused (!snap_focused && zoom < 60%), window body clicks/touches
 * return IL_CHROME_DRAG so users manage windows rather than forwarding to apps.
 */
struct il_view *il_view_hit_test(struct il_server *server, double wx, double wy,
		enum il_chrome_hit *out_hit, struct wlr_surface **out_surface,
		double *sx, double *sy);

struct il_view *il_view_at(struct il_server *server, double wx, double wy,
		struct wlr_surface **out_surface, double *sx, double *sy);

/*
 * Check if any mapped view nearly covers the primary viewport; if so,
 * smoothly fly the camera to frame it edge-to-edge ("magnetic fullscreen").
 */
bool il_view_snap_magnetic(struct il_server *server);

#endif
