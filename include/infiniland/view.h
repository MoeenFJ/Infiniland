#ifndef INFINILAND_VIEW_H
#define INFINILAND_VIEW_H

#include <stdbool.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct il_server;
struct wlr_surface;
struct wlr_xdg_toplevel;

/*
 * Modular view kind so XWayland views can be integrated cleanly later without
 * refactoring canvas, input, or rendering code.
 */
enum il_view_type {
	IL_VIEW_XDG,
};

struct il_view {
	struct wl_list link; /* il_server.views (head = topmost) */
	struct il_server *server;
	enum il_view_type type;

	struct wlr_xdg_toplevel *xdg_toplevel;

	/* World-space top-left position and logical size */
	double wx;
	double wy;
	int width;
	int height;
	bool mapped;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
};

void il_xdg_shell_init(struct il_server *server);

struct wlr_surface *il_view_surface(const struct il_view *view);
void il_view_focus(struct il_view *view);
void il_view_move_world(struct il_view *view, double wx, double wy);
void il_view_get_world_box(const struct il_view *view,
		double *wx, double *wy, double *ww, double *wh);

/*
 * Hit-test views in top-to-bottom stacking order at world point (wx, wy).
 * Sets out_surface (may be a subsurface/popup) and surface-local (sx, sy).
 */
struct il_view *il_view_at(struct il_server *server, double wx, double wy,
		struct wlr_surface **out_surface, double *sx, double *sy);

#endif
