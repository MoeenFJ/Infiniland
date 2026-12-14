#include "infiniland/layer.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/text_input.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>

static bool ci_contains(const char *haystack, const char *needle)
{
	if (!haystack || !needle) {
		return false;
	}
	size_t nlen = strlen(needle);
	for (const char *p = haystack; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nlen) {
			return true;
		}
	}
	return false;
}

static bool is_osk_layer_surface(const struct il_layer_surface *ls)
{
	if (!ls || !ls->layer_surface) {
		return false;
	}
	const struct wlr_layer_surface_v1_state *st = &ls->layer_surface->current;
	if ((st->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) == 0) {
		return false;
	}
	const char *ns = ls->layer_surface->namespace;
	if (ns && (ci_contains(ns, "osk") || ci_contains(ns, "keyboard") ||
	           ci_contains(ns, "squeekboard") || ci_contains(ns, "wvkbd") ||
	           ci_contains(ns, "onscreen"))) {
		return true;
	}
	return (st->layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP && ls->geo.height >= 120);
}

static void arrange_layer(struct il_output *output, struct wl_list *list,
		struct wlr_box *usable_area, bool exclusive)
{
	int full_w, full_h;
	il_output_logical_size(output, &full_w, &full_h);

	struct il_layer_surface *ls;
	wl_list_for_each(ls, list, link) {
		struct wlr_layer_surface_v1 *wlr_ls = ls->layer_surface;
		struct wlr_layer_surface_v1_state *state = &wlr_ls->current;

		if (exclusive != (state->exclusive_zone > 0)) {
			continue;
		}

		struct wlr_box bounds = (state->exclusive_zone == -1)
			? (struct wlr_box){0, 0, full_w, full_h}
			: *usable_area;

		uint32_t w = state->desired_width;
		uint32_t h = state->desired_height;
		uint32_t anchor = state->anchor;

		const uint32_t horiz = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		                       ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
		const uint32_t vert = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		                      ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;

		if (w == 0 && (anchor & horiz) == horiz) {
			w = (uint32_t)(bounds.width - state->margin.left - state->margin.right);
		}
		if (h == 0 && (anchor & vert) == vert) {
			h = (uint32_t)(bounds.height - state->margin.top - state->margin.bottom);
		}

		struct wlr_box geo = {
			.width = (int)w,
			.height = (int)h,
		};

		if ((anchor & horiz) == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) {
			geo.x = bounds.x + (int)state->margin.left;
		} else if ((anchor & horiz) == ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) {
			geo.x = bounds.x + bounds.width - geo.width - (int)state->margin.right;
		} else {
			geo.x = bounds.x + (bounds.width - geo.width) / 2;
		}

		if ((anchor & vert) == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) {
			geo.y = bounds.y + (int)state->margin.top;
		} else if ((anchor & vert) == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) {
			geo.y = bounds.y + bounds.height - geo.height - (int)state->margin.bottom;
		} else {
			geo.y = bounds.y + (bounds.height - geo.height) / 2;
		}

		ls->geo = geo;
		if (geo.width > 0 && geo.height > 0) {
			wlr_layer_surface_v1_configure(wlr_ls, (uint32_t)geo.width, (uint32_t)geo.height);
		}

		if (state->exclusive_zone > 0) {
			if ((anchor & vert) == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) {
				usable_area->y += state->exclusive_zone + (int)state->margin.top;
				usable_area->height -= state->exclusive_zone + (int)state->margin.top;
			} else if ((anchor & vert) == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) {
				usable_area->height -= state->exclusive_zone + (int)state->margin.bottom;
			} else if ((anchor & horiz) == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) {
				usable_area->x += state->exclusive_zone + (int)state->margin.left;
				usable_area->width -= state->exclusive_zone + (int)state->margin.left;
			} else if ((anchor & horiz) == ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) {
				usable_area->width -= state->exclusive_zone + (int)state->margin.right;
			}
		}
	}
}

void il_layer_arrange_output(struct il_output *output)
{
	int w, h;
	il_output_logical_size(output, &w, &h);
	struct wlr_box usable = {0, 0, w, h};

	for (int i = 3; i >= 0; i--) {
		arrange_layer(output, &output->layers[i], &usable, true);
	}
	for (int i = 3; i >= 0; i--) {
		arrange_layer(output, &output->layers[i], &usable, false);
	}
}

struct wlr_surface *il_layer_surface_at(struct il_output *output,
		double sx, double sy, double *sub_x, double *sub_y, bool overlay_only)
{
	int min_layer = overlay_only ? ZWLR_LAYER_SHELL_V1_LAYER_TOP : ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
	for (int layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; layer >= min_layer; layer--) {
		struct il_layer_surface *ls;
		wl_list_for_each(ls, &output->layers[layer], link) {
			if (!ls->mapped) {
				continue;
			}
			double lx = sx - (double)ls->geo.x;
			double ly = sy - (double)ls->geo.y;
			struct wlr_surface *found = wlr_layer_surface_v1_surface_at(
					ls->layer_surface, lx, ly, sub_x, sub_y);
			if (found) {
				return found;
			}
		}
	}
	return NULL;
}

static void on_layer_map(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_layer_surface *ls = wl_container_of(listener, ls, map);
	ls->mapped = true;
	il_layer_arrange_output(ls->output);
	if (is_osk_layer_surface(ls)) {
		il_osk_notify_visibility(ls->server, true, ls->geo.height);
	}
	il_output_schedule_frame(ls->output);
}

static void on_layer_unmap(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_layer_surface *ls = wl_container_of(listener, ls, unmap);
	ls->mapped = false;
	if (is_osk_layer_surface(ls)) {
		il_osk_notify_visibility(ls->server, false, 0);
	}
	il_layer_arrange_output(ls->output);
	il_output_schedule_frame(ls->output);
}

static void on_layer_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_layer_surface *ls = wl_container_of(listener, ls, commit);
	if (ls->layer_surface->initial_commit ||
	    ls->layer_surface->current.committed != 0) {
		il_layer_arrange_output(ls->output);
		if (ls->mapped && is_osk_layer_surface(ls)) {
			il_osk_notify_visibility(ls->server, true, ls->geo.height);
		}
	}
	il_output_schedule_frame(ls->output);
}

static void on_layer_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_layer_surface *ls = wl_container_of(listener, ls, destroy);
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->unmap.link);
	wl_list_remove(&ls->commit.link);
	wl_list_remove(&ls->destroy.link);
	wl_list_remove(&ls->link);
	il_layer_arrange_output(ls->output);
	il_output_schedule_frame(ls->output);
	free(ls);
}

static void on_new_layer_surface(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_layer_surface);
	struct wlr_layer_surface_v1 *wlr_ls = data;

	if (!wlr_ls->output) {
		struct il_output *primary = il_output_primary(server);
		if (!primary) {
			wlr_layer_surface_v1_destroy(wlr_ls);
			return;
		}
		wlr_ls->output = primary->wlr_output;
	}

	struct il_output *output = wlr_ls->output->data;
	if (!output) {
		wlr_layer_surface_v1_destroy(wlr_ls);
		return;
	}

	struct il_layer_surface *ls = calloc(1, sizeof(*ls));
	ls->server = server;
	ls->output = output;
	ls->layer_surface = wlr_ls;

	uint32_t layer_idx = wlr_ls->pending.layer;
	if (layer_idx > 3) {
		layer_idx = 2;
	}
	wl_list_insert(&output->layers[layer_idx], &ls->link);

	ls->map.notify = on_layer_map;
	wl_signal_add(&wlr_ls->surface->events.map, &ls->map);

	ls->unmap.notify = on_layer_unmap;
	wl_signal_add(&wlr_ls->surface->events.unmap, &ls->unmap);

	ls->commit.notify = on_layer_commit;
	wl_signal_add(&wlr_ls->surface->events.commit, &ls->commit);

	ls->destroy.notify = on_layer_destroy;
	wl_signal_add(&wlr_ls->events.destroy, &ls->destroy);
}

void il_layer_shell_init(struct il_server *server)
{
	server->layer_shell = wlr_layer_shell_v1_create(server->wl_display, 4);
	server->new_layer_surface.notify = on_new_layer_surface;
	wl_signal_add(&server->layer_shell->events.new_surface, &server->new_layer_surface);
}
