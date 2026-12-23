#include "infiniland/output.h"
#include "infiniland/canvas.h"
#include "infiniland/input.h"
#include "infiniland/layer.h"
#include "infiniland/overview.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/view.h"

#include <math.h>
#include <stdlib.h>
#include <time.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>

static double timespec_diff_sec(const struct timespec *a, const struct timespec *b)
{
	return (double)(a->tv_sec - b->tv_sec) +
	       (double)(a->tv_nsec - b->tv_nsec) * 1e-9;
}

void il_output_schedule_frame(struct il_output *output)
{
	output->needs_frame = true;
	wlr_damage_ring_add_whole(&output->damage_ring);
	wlr_output_schedule_frame(output->wlr_output);
}

void il_outputs_damage_all(struct il_server *server)
{
	struct il_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		il_output_schedule_frame(output);
	}
}

void il_output_damage_box(struct il_output *output,
		double lx, double ly, double lw, double lh)
{
	if (!output || !output->wlr_output || lw <= 0.0 || lh <= 0.0) {
		return;
	}
	int vp_w = 0, vp_h = 0;
	il_output_logical_size(output, &vp_w, &vp_h);
	if (lx + lw < 0.0 || ly + lh < 0.0 || lx > (double)vp_w || ly > (double)vp_h) {
		return;
	}
	struct wlr_box box = il_render_to_buffer_box(output->wlr_output, lx, ly, lw, lh);
	wlr_damage_ring_add_box(&output->damage_ring, &box);
	output->needs_frame = true;
	wlr_output_schedule_frame(output->wlr_output);
}

void il_outputs_damage_box(struct il_server *server,
		double lx, double ly, double lw, double lh)
{
	struct il_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		il_output_damage_box(output, lx, ly, lw, lh);
	}
}

struct il_output *il_output_primary(struct il_server *server)
{
	if (wl_list_empty(&server->outputs)) {
		return NULL;
	}
	struct il_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		return output;
	}
	return NULL;
}

void il_output_logical_size(struct il_output *output, int *w, int *h)
{
	wlr_output_effective_resolution(output->wlr_output, w, h);
}

void il_output_set_transform(struct il_output *output, enum wl_output_transform transform)
{
	if (!output || !output->wlr_output) {
		return;
	}
	enum wl_output_transform cur = output->has_pending_transform
		? output->pending_transform
		: output->wlr_output->transform;
	if (cur == transform) {
		return;
	}
	/* Queue onto next output frame to avoid mid-flip DRM EBUSY atomic errors. */
	output->pending_transform = transform;
	output->has_pending_transform = true;
	if (output->server && output->server->config.polish_animations) {
		output->rot_fade = 0.85;
	}
	il_output_schedule_frame(output);
}

void il_output_rotate_cw(struct il_output *output)
{
	if (!output || !output->wlr_output) {
		return;
	}
	enum wl_output_transform cur = output->has_pending_transform
		? output->pending_transform
		: output->wlr_output->transform;
	enum wl_output_transform next;
	switch (cur) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		next = WL_OUTPUT_TRANSFORM_270;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		next = WL_OUTPUT_TRANSFORM_180;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		next = WL_OUTPUT_TRANSFORM_90;
		break;
	case WL_OUTPUT_TRANSFORM_90:
	default:
		next = WL_OUTPUT_TRANSFORM_NORMAL;
		break;
	}
	il_output_set_transform(output, next);
}

static void on_output_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_output *output = wl_container_of(listener, output, frame);
	struct il_server *server = output->server;

	if (output->has_pending_transform) {
		output->has_pending_transform = false;
		struct wlr_output_state tstate;
		wlr_output_state_init(&tstate);
		wlr_output_state_set_transform(&tstate, output->pending_transform);
		if (wlr_output_commit_state(output->wlr_output, &tstate)) {
			il_layer_arrange_output(output);
			wlr_damage_ring_add_whole(&output->damage_ring);
			output->needs_frame = true;
		}
		wlr_output_state_finish(&tstate);
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double dt = timespec_diff_sec(&now, &output->last_frame);
	output->last_frame = now;

	bool was_inertia = server->canvas.inertia_active;
	bool moved = il_canvas_tick(&server->canvas, dt);
	if (was_inertia && !server->canvas.inertia_active) {
		il_view_snap_magnetic(server);
	}

	int vp_w = 1280, vp_h = 800;
	il_output_logical_size(output, &vp_w, &vp_h);
	uint32_t msec = (uint32_t)((now.tv_sec * 1000LL) + (now.tv_nsec / 1000000LL));
	bool edge_panning = il_input_edge_pan_step(server, vp_w, vp_h, dt, msec);

	double anim_dt = (dt > 0.0 && dt < 0.1) ? dt : 0.016;
	bool launcher_active = il_launcher_tick(server, anim_dt);
	bool overview_active = il_overview_tick(server, anim_dt);
	bool widgets_active = il_widgets_tick(server, anim_dt);
	bool mixer_active = il_mixer_panel_tick(server, anim_dt);
	bool rot_active = false;
	if (output->rot_fade > 0.005) {
		output->rot_fade -= anim_dt * 6.5;
		if (output->rot_fade <= 0.005) {
			output->rot_fade = 0.0;
		} else {
			rot_active = true;
		}
	}

	bool any_anim = moved || edge_panning || launcher_active || overview_active ||
	                widgets_active || mixer_active || rot_active || server->bg_pending;
	if (any_anim) {
		wlr_damage_ring_add_whole(&output->damage_ring);
	}

	if (output->wlr_output->needs_frame && !output->needs_frame && !any_anim) {
		wlr_damage_ring_add_whole(&output->damage_ring);
	}

	if (output->needs_frame || output->wlr_output->needs_frame || any_anim) {
		output->needs_frame = false;
		il_render_output(output);
	}

	if (server->canvas.animating || server->canvas.inertia_active ||
	    edge_panning || launcher_active || overview_active ||
	    widgets_active || mixer_active || rot_active || server->bg_pending) {
		wlr_output_schedule_frame(output->wlr_output);
	}
}

static void on_output_request_state(struct wl_listener *listener, void *data)
{
	struct il_output *output = wl_container_of(listener, output, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(output->wlr_output, event->state);
	il_layer_arrange_output(output);
	il_output_schedule_frame(output);
}

static void on_output_damage(struct wl_listener *listener, void *data)
{
	struct il_output *output = wl_container_of(listener, output, damage);
	const struct wlr_output_event_damage *ev = data;
	wlr_damage_ring_add(&output->damage_ring, ev->damage);
	output->needs_frame = true;
	wlr_output_schedule_frame(output->wlr_output);
}

static void on_output_needs_frame(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_output *output = wl_container_of(listener, output, wlr_needs_frame);
	output->needs_frame = true;
	wlr_output_schedule_frame(output->wlr_output);
}

static void on_output_destroy(struct wl_listener *listener, void *data)
{
	(void)data;
	struct il_output *output = wl_container_of(listener, output, destroy);
	wlr_damage_ring_finish(&output->damage_ring);
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->damage.link);
	wl_list_remove(&output->wlr_needs_frame.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->link);
	free(output);
}

static void on_new_output(struct wl_listener *listener, void *data)
{
	struct il_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	wlr_output_init_render(wlr_output, server->allocator, server->renderer);

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);

	struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
	if (mode) {
		wlr_output_state_set_mode(&state, mode);
	}

	/* Apply configured scale, or auto-select 1.5x HiDPI for tablet panels (>=150 DPI). */
	int phys_w = wlr_output->phys_width;
	int px_w = mode ? mode->width : wlr_output->width;
	int px_h = mode ? mode->height : wlr_output->height;
	if (server->config.output_scale > 0.1) {
		wlr_output_state_set_scale(&state, (float)server->config.output_scale);
	} else if (phys_w > 0 && px_w > 0) {
		double dpi = ((double)px_w * 25.4) / (double)phys_w;
		if (dpi >= 150.0) {
			wlr_output_state_set_scale(&state, 1.5f);
		}
	}

	/* Default naturally portrait tablet panels to landscape orientation. */
	if (px_w > 0 && px_h > px_w) {
		wlr_output_state_set_transform(&state, WL_OUTPUT_TRANSFORM_270);
	}

	wlr_output_commit_state(wlr_output, &state);
	wlr_output_state_finish(&state);

	struct il_output *output = calloc(1, sizeof(*output));
	output->wlr_output = wlr_output;
	output->server = server;
	wlr_output->data = output;
	wlr_damage_ring_init(&output->damage_ring);
	clock_gettime(CLOCK_MONOTONIC, &output->last_frame);

	for (size_t i = 0; i < 4; i++) {
		wl_list_init(&output->layers[i]);
	}

	output->frame.notify = on_output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);

	output->damage.notify = on_output_damage;
	wl_signal_add(&wlr_output->events.damage, &output->damage);

	output->wlr_needs_frame.notify = on_output_needs_frame;
	wl_signal_add(&wlr_output->events.needs_frame, &output->wlr_needs_frame);

	output->request_state.notify = on_output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);

	output->destroy.notify = on_output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);

	wl_list_insert(&server->outputs, &output->link);
	wlr_output_layout_add_auto(server->output_layout, wlr_output);

	wlr_log(WLR_INFO, "Configured output %s (%dx%d, scale=%.2f)",
			wlr_output->name, wlr_output->width, wlr_output->height,
			wlr_output->scale);

	il_output_schedule_frame(output);
}

void il_output_init(struct il_server *server)
{
	server->new_output.notify = on_new_output;
	wl_signal_add(&server->backend->events.new_output, &server->new_output);
}
