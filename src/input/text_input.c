#include "infiniland/text_input.h"
#include "infiniland/canvas.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/view.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

static struct il_text_input *find_text_input_for_surface(
		struct il_text_input_relay *relay, struct wlr_surface *surface)
{
	if (!surface) {
		return NULL;
	}
	struct il_text_input *ti;
	wl_list_for_each(ti, &relay->text_inputs, link) {
		if (ti->wlr_text_input->focused_surface == surface) {
			return ti;
		}
	}
	/* Also match any text-input belonging to the same wl_client */
	struct wl_client *client = wl_resource_get_client(surface->resource);
	wl_list_for_each(ti, &relay->text_inputs, link) {
		if (wl_resource_get_client(ti->wlr_text_input->resource) == client) {
			return ti;
		}
	}
	return NULL;
}

static void relay_state_to_im(struct il_text_input_relay *relay)
{
	struct wlr_input_method_v2 *im = relay->input_method;
	struct il_text_input *ti = relay->active_text_input;
	if (!im || !ti) {
		return;
	}
	struct wlr_text_input_v3 *wti = ti->wlr_text_input;

	if (wti->active_features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT) {
		wlr_input_method_v2_send_surrounding_text(im,
				wti->current.surrounding.text ? wti->current.surrounding.text : "",
				wti->current.surrounding.cursor,
				wti->current.surrounding.anchor);
	}
	wlr_input_method_v2_send_text_change_cause(im, wti->current.text_change_cause);
	if (wti->active_features & WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE) {
		wlr_input_method_v2_send_content_type(im,
				wti->current.content_type.hint,
				wti->current.content_type.purpose);
	}
	wlr_input_method_v2_send_done(im);
}

static void update_im_active(struct il_text_input_relay *relay)
{
	struct wlr_input_method_v2 *im = relay->input_method;
	if (!im) {
		return;
	}
	bool want_active = relay->active_text_input &&
	                   relay->active_text_input->wlr_text_input->current_enabled;

	if (want_active) {
		if (!im->active) {
			wlr_input_method_v2_send_activate(im);
		}
		relay_state_to_im(relay);
	} else if (im->active) {
		wlr_input_method_v2_send_deactivate(im);
		wlr_input_method_v2_send_done(im);
	}
}

static void apply_osk_auto_pan(struct il_server *server)
{
	struct il_text_input_relay *relay = &server->text_input_relay;
	struct il_output *output = il_output_primary(server);
	if (!output) {
		return;
	}

	int vp_w, vp_h;
	il_output_logical_size(output, &vp_w, &vp_h);

	if (!relay->osk_visible || relay->osk_height <= 0) {
		if (relay->saved_cam_valid) {
			relay->saved_cam_valid = false;
			il_canvas_fly_to(&server->canvas,
					server->canvas.cam_x, relay->saved_cam_y, server->canvas.zoom);
			il_outputs_damage_all(server);
		}
		return;
	}

	struct wlr_surface *focused = server->seat->keyboard_state.focused_surface;
	if (!focused) {
		return;
	}
	struct il_view *view = il_view_from_wlr_surface(server, focused);
	if (!view || !view->mapped) {
		return;
	}

	double vx, vy, vw, vh;
	il_view_get_world_box(view, &vx, &vy, &vw, &vh);

	double target_wy = vy + vh;
	if (relay->active_text_input &&
	    (relay->active_text_input->wlr_text_input->active_features &
	     WLR_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE)) {
		struct wlr_box cr = relay->active_text_input->wlr_text_input->current.cursor_rectangle;
		target_wy = view->wy + (double)(cr.y + cr.height);
	}

	double sx, sy;
	il_canvas_world_to_screen(&server->canvas, vp_w, vp_h, vx, target_wy, &sx, &sy);
	struct wlr_box kb_box;
	il_osk_get_box(server, vp_w, vp_h, &kb_box);
	/* Only auto-pan if the OSK actually horizontally overlaps the active window. */
	double vsx, vsy;
	il_canvas_world_to_screen(&server->canvas, vp_w, vp_h, vx, vy, &vsx, &vsy);
	double vsw = vw * server->canvas.zoom;
	if (kb_box.width <= 0 || kb_box.x + kb_box.width < vsx || kb_box.x > vsx + vsw) {
		return;
	}
	/* Skip auto-pan if user floated OSK above the middle of the screen. */
	if (kb_box.y < vp_h / 3) {
		return;
	}
	double osk_top = (double)kb_box.y;
	double margin = 20.0;

	if (sy > osk_top - margin) {
		double shift_px = sy - (osk_top - margin);
		/* Never push the window's titlebar off the top of the screen */
		double top_sx, top_sy;
		il_canvas_world_to_screen(&server->canvas, vp_w, vp_h,
				vx, vy - IL_VIEW_TITLEBAR_H, &top_sx, &top_sy);
		if (top_sy - shift_px < 12.0) {
			shift_px = fmax(0.0, top_sy - 12.0);
		}
		if (shift_px > 4.0) {
			if (!relay->saved_cam_valid) {
				relay->saved_cam_valid = true;
				relay->saved_cam_y = server->canvas.cam_y;
			}
			double shift_world = shift_px / server->canvas.zoom;
			il_canvas_fly_to(&server->canvas,
					server->canvas.cam_x,
					server->canvas.cam_y + shift_world,
					server->canvas.zoom);
			il_outputs_damage_all(server);
		}
	}
}

void il_osk_notify_visibility(struct il_server *server, bool visible, int height)
{
	struct il_text_input_relay *relay = &server->text_input_relay;
	relay->osk_visible = visible;
	relay->osk_height = visible ? height : 0;
	apply_osk_auto_pan(server);
}

bool il_text_input_commit_string(struct il_server *server, const char *utf8)
{
	if (!server || !utf8 || utf8[0] == '\0') {
		return false;
	}
	struct il_text_input *ti = server->text_input_relay.active_text_input;
	if (!ti || !ti->wlr_text_input || !ti->wlr_text_input->current_enabled) {
		return false;
	}
	wlr_text_input_v3_send_commit_string(ti->wlr_text_input, utf8);
	wlr_text_input_v3_send_done(ti->wlr_text_input);
	return true;
}

void il_osk_toggle(struct il_server *server)
{
	/* Toggle built-in Infiniland touch keyboard (works universally with zero external deps). */
	il_osk_builtin_toggle(server);
}

void il_text_input_focus_surface(struct il_server *server, struct wlr_surface *surface)
{
	struct il_text_input_relay *relay = &server->text_input_relay;
	if (relay->active_text_input) {
		struct wlr_text_input_v3 *cur = relay->active_text_input->wlr_text_input;
		if (surface && cur->focused_surface == surface) {
			update_im_active(relay);
			return;
		}
		if (cur->focused_surface != NULL) {
			wlr_text_input_v3_send_leave(cur);
		}
		relay->active_text_input = NULL;
	}

	if (surface) {
		struct il_text_input *ti = find_text_input_for_surface(relay, surface);
		if (ti) {
			struct wlr_text_input_v3 *wti = ti->wlr_text_input;
			if (wti->focused_surface == surface) {
				relay->active_text_input = ti;
			} else {
				if (wti->focused_surface != NULL) {
					wlr_text_input_v3_send_leave(wti);
				}
				relay->active_text_input = ti;
				wlr_text_input_v3_send_enter(wti, surface);
			}
		}
	}
	update_im_active(relay);
	if (relay->active_text_input &&
	    relay->active_text_input->wlr_text_input &&
	    relay->active_text_input->wlr_text_input->current_enabled) {
		il_osk_auto_show(server);
	} else {
		il_osk_auto_hide(server);
	}
}

static void on_ti_enable(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_text_input *ti = wl_container_of(listener, ti, enable);
	struct il_text_input_relay *relay = &ti->server->text_input_relay;
	if (relay->active_text_input == ti) {
		update_im_active(relay);
		il_osk_auto_show(ti->server);
		apply_osk_auto_pan(ti->server);
	}
}

static void on_ti_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_text_input *ti = wl_container_of(listener, ti, commit);
	struct il_text_input_relay *relay = &ti->server->text_input_relay;
	if (relay->active_text_input == ti) {
		relay_state_to_im(relay);
		if (relay->osk_visible) {
			apply_osk_auto_pan(ti->server);
		}
	}
}

static void on_ti_disable(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_text_input *ti = wl_container_of(listener, ti, disable);
	struct il_text_input_relay *relay = &ti->server->text_input_relay;
	if (relay->active_text_input == ti) {
		update_im_active(relay);
		il_osk_auto_hide(ti->server);
	}
}

static void on_ti_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_text_input *ti = wl_container_of(listener, ti, destroy);
	struct il_text_input_relay *relay = &ti->server->text_input_relay;
	if (relay->active_text_input == ti) {
		relay->active_text_input = NULL;
		update_im_active(relay);
		il_osk_auto_hide(ti->server);
	}
	wl_list_remove(&ti->enable.link);
	wl_list_remove(&ti->commit.link);
	wl_list_remove(&ti->disable.link);
	wl_list_remove(&ti->destroy.link);
	wl_list_remove(&ti->link);
	free(ti);
}

static void on_new_text_input(struct wl_listener *listener, void *data)
{
	struct il_text_input_relay *relay = wl_container_of(listener, relay, new_text_input);
	struct wlr_text_input_v3 *wti = data;

	struct il_text_input *ti = calloc(1, sizeof(*ti));
	ti->server = relay->server;
	ti->wlr_text_input = wti;

	wl_list_insert(&relay->text_inputs, &ti->link);

	ti->enable.notify = on_ti_enable;
	wl_signal_add(&wti->events.enable, &ti->enable);

	ti->commit.notify = on_ti_commit;
	wl_signal_add(&wti->events.commit, &ti->commit);

	ti->disable.notify = on_ti_disable;
	wl_signal_add(&wti->events.disable, &ti->disable);

	ti->destroy.notify = on_ti_destroy;
	wl_signal_add(&wti->events.destroy, &ti->destroy);
}

static void on_im_commit(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_text_input_relay *relay = wl_container_of(listener, relay, im_commit);
	struct wlr_input_method_v2 *im = relay->input_method;
	struct il_text_input *ti = relay->active_text_input;
	if (!im || !ti || !ti->wlr_text_input->current_enabled) {
		return;
	}
	struct wlr_text_input_v3 *wti = ti->wlr_text_input;

	if (im->current.preedit.text) {
		wlr_text_input_v3_send_preedit_string(wti,
				im->current.preedit.text,
				im->current.preedit.cursor_begin,
				im->current.preedit.cursor_end);
	}
	if (im->current.commit_text) {
		wlr_text_input_v3_send_commit_string(wti, im->current.commit_text);
	}
	if (im->current.delete.before_length || im->current.delete.after_length) {
		wlr_text_input_v3_send_delete_surrounding_text(wti,
				im->current.delete.before_length,
				im->current.delete.after_length);
	}
	wlr_text_input_v3_send_done(wti);
}

static void on_im_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_text_input_relay *relay = wl_container_of(listener, relay, im_destroy);
	wl_list_remove(&relay->im_commit.link);
	wl_list_remove(&relay->im_destroy.link);
	relay->input_method = NULL;
}

static void on_new_input_method(struct wl_listener *listener, void *data)
{
	struct il_text_input_relay *relay = wl_container_of(listener, relay, new_input_method);
	struct wlr_input_method_v2 *im = data;

	if (relay->input_method) {
		wlr_input_method_v2_send_unavailable(im);
		return;
	}

	relay->input_method = im;

	relay->im_commit.notify = on_im_commit;
	wl_signal_add(&im->events.commit, &relay->im_commit);

	relay->im_destroy.notify = on_im_destroy;
	wl_signal_add(&im->events.destroy, &relay->im_destroy);

	update_im_active(relay);
}

void il_text_input_init(struct il_server *server)
{
	struct il_text_input_relay *relay = &server->text_input_relay;
	relay->server = server;
	wl_list_init(&relay->text_inputs);

	relay->new_text_input.notify = on_new_text_input;
	wl_signal_add(&server->text_input_mgr->events.new_text_input, &relay->new_text_input);

	relay->new_input_method.notify = on_new_input_method;
	wl_signal_add(&server->input_method_mgr->events.new_input_method,
			&relay->new_input_method);
}
