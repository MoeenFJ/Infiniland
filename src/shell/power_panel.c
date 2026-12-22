#include "infiniland/power_panel.h"
#include "infiniland/font.h"
#include "infiniland/lockscreen.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>

#define POWER_ARM_TIMEOUT_MS 3500
#define POWER_TICK_MS 50

static void panel_geometry(int vp_w, int vp_h, struct wlr_box *panel,
		int *btn_w, int *btn_h)
{
	int pw = (vp_w > 720) ? 680 : (vp_w - 32);
	if (pw < 360) pw = vp_w - 16;
	int ph = 132;

	panel->x = (vp_w - pw) / 2;
	panel->y = vp_h - ph - 74; /* Sit cleanly above the bottom HUD buttons */
	if (panel->y < 16) panel->y = 16;
	panel->width = pw;
	panel->height = ph;

	int gap = 10;
	*btn_w = (pw - 32 - gap * 4) / 5;
	*btn_h = 66;
}

static struct wlr_box action_button_box(const struct wlr_box *panel,
		int btn_w, int btn_h, int index)
{
	int gap = 10;
	return (struct wlr_box){
		.x = panel->x + 16 + index * (btn_w + gap),
		.y = panel->y + 46,
		.width = btn_w,
		.height = btn_h,
	};
}

static double armed_remaining_frac(const struct il_power_panel *panel)
{
	if (panel->armed == IL_POWER_NONE) {
		return 0.0;
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double elapsed_ms = (double)(now.tv_sec - panel->armed_at.tv_sec) * 1000.0 +
	                    (double)(now.tv_nsec - panel->armed_at.tv_nsec) * 1e-6;
	double rem = 1.0 - (elapsed_ms / (double)POWER_ARM_TIMEOUT_MS);
	return (rem > 0.0) ? rem : 0.0;
}

static int on_arm_timer(void *data)
{
	struct il_power_panel *panel = data;
	if (!panel->open || panel->armed == IL_POWER_NONE) {
		return 0;
	}
	if (armed_remaining_frac(panel) <= 0.0) {
		panel->armed = IL_POWER_NONE;
		il_outputs_damage_all(panel->server);
		return 0;
	}
	il_outputs_damage_all(panel->server);
	wl_event_source_timer_update(panel->timer, POWER_TICK_MS);
	return 0;
}

static void disarm(struct il_power_panel *panel)
{
	panel->armed = IL_POWER_NONE;
	if (panel->timer) {
		wl_event_source_timer_update(panel->timer, 0);
	}
}

void il_power_panel_init(struct il_power_panel *panel, struct il_server *server)
{
	memset(panel, 0, sizeof(*panel));
	panel->server = server;
	panel->timer = wl_event_loop_add_timer(server->wl_event_loop, on_arm_timer, panel);
}

void il_power_panel_fini(struct il_power_panel *panel)
{
	if (panel->timer) {
		wl_event_source_remove(panel->timer);
		panel->timer = NULL;
	}
}

void il_power_panel_toggle(struct il_server *server)
{
	struct il_power_panel *p = &server->power_panel;
	p->open = !p->open;
	disarm(p);
	il_outputs_damage_all(server);
}

void il_power_panel_close(struct il_server *server)
{
	struct il_power_panel *p = &server->power_panel;
	if (p->open || p->armed != IL_POWER_NONE) {
		p->open = false;
		disarm(p);
		il_outputs_damage_all(server);
	}
}

static void spawn_power_cmd(const char *cmd)
{
	char *const argv[] = { "/bin/sh", "-c", (char *)cmd, NULL };
	il_spawn_detached_argv(argv);
}

static void execute_power_action(struct il_server *server, enum il_power_action action)
{
	il_power_panel_close(server);
	switch (action) {
	case IL_POWER_LOCK:
		il_lockscreen_lock(server);
		break;
	case IL_POWER_LOGOUT:
		server->restart_requested = false;
		wl_display_terminate(server->wl_display);
		break;
	case IL_POWER_RESTART:
		server->restart_requested = true;
		wl_display_terminate(server->wl_display);
		break;
	case IL_POWER_REBOOT:
		spawn_power_cmd("systemctl reboot");
		break;
	case IL_POWER_SHUTDOWN:
		spawn_power_cmd("systemctl poweroff");
		break;
	default:
		break;
	}
}

bool il_power_panel_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_power_panel *p = &server->power_panel;
	if (!p->open) {
		return false;
	}

	struct wlr_box panel;
	int btn_w, btn_h;
	panel_geometry(vp_w, vp_h, &panel, &btn_w, &btn_h);

	/* Tapping outside the panel safely cancels and closes it */
	if (sx < panel.x || sx > panel.x + panel.width ||
	    sy < panel.y || sy > panel.y + panel.height) {
		il_power_panel_close(server);
		return true;
	}

	const enum il_power_action actions[5] = {
		IL_POWER_LOCK,
		IL_POWER_LOGOUT,
		IL_POWER_RESTART,
		IL_POWER_REBOOT,
		IL_POWER_SHUTDOWN,
	};

	for (int i = 0; i < 5; i++) {
		struct wlr_box b = action_button_box(&panel, btn_w, btn_h, i);
		if (sx >= b.x && sx <= b.x + b.width &&
		    sy >= b.y && sy <= b.y + b.height) {
			if (actions[i] == IL_POWER_LOCK ||
			    (p->armed == actions[i] && armed_remaining_frac(p) > 0.0)) {
				execute_power_action(server, actions[i]);
			} else {
				p->armed = actions[i];
				clock_gettime(CLOCK_MONOTONIC, &p->armed_at);
				if (p->timer) {
					wl_event_source_timer_update(p->timer, POWER_TICK_MS);
				}
				il_outputs_damage_all(server);
			}
			return true;
		}
	}

	/* Tapping empty area inside panel disarms without triggering */
	if (p->armed != IL_POWER_NONE) {
		disarm(p);
		il_outputs_damage_all(server);
	}
	return true;
}

void il_power_panel_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_power_panel *p = &output->server->power_panel;
	if (!p->open) {
		return;
	}

	const struct il_theme *th = &output->server->config.theme;
	struct wlr_box panel;
	int btn_w, btn_h;
	panel_geometry(vp_w, vp_h, &panel, &btn_w, &btn_h);

	/* Modal scrim + backdrop panel */
	il_render_add_rect(pass, output->wlr_output, 0.0, 0.0, (double)vp_w, (double)vp_h,
			il_wlr_col(th->scrim));
	il_render_add_shadow(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height, 12.0, 1.0f);
	il_render_add_rounded_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height, 12.0,
			il_wlr_col_a(th->surface, 1.0f));
	il_render_add_rounded_outline(pass, output->wlr_output,
			panel.x, panel.y, panel.width, panel.height, 12.0, 1.5,
			il_wlr_col(th->border_strong));

	const char *header = (p->armed == IL_POWER_NONE)
		? "SESSION & POWER  (TAP TO ARM)"
		: "TAP ARMED BUTTON AGAIN TO CONFIRM";
	struct wlr_render_color hcol = (p->armed == IL_POWER_NONE)
		? il_wlr_col(th->fg_muted)
		: il_wlr_col(th->warn);
	il_font_draw(pass, output->wlr_output, header,
			panel.x + 16, panel.y + 15, 1.8, panel.width - 32, hcol);

	struct {
		enum il_power_action action;
		const char *label;
		struct il_color col;
	} items[5] = {
		{IL_POWER_LOCK,     "LOCK",     th->success},
		{IL_POWER_LOGOUT,   "LOGOUT",   th->info},
		{IL_POWER_RESTART,  "RESTART",  th->accent},
		{IL_POWER_REBOOT,   "REBOOT",   th->warn},
		{IL_POWER_SHUTDOWN, "SHUTDOWN", th->danger},
	};

	double rem = armed_remaining_frac(p);

	for (int i = 0; i < 5; i++) {
		struct wlr_box b = action_button_box(&panel, btn_w, btn_h, i);
		bool armed = (p->armed == items[i].action && rem > 0.0);

		struct wlr_render_color fill = armed
			? (struct wlr_render_color){
				th->surface.r + (items[i].col.r - th->surface.r) * (th->is_light ? 0.24f : 0.34f),
				th->surface.g + (items[i].col.g - th->surface.g) * (th->is_light ? 0.24f : 0.34f),
				th->surface.b + (items[i].col.b - th->surface.b) * (th->is_light ? 0.24f : 0.34f),
				0.98f,
			}
			: il_wlr_col(th->surface_alt);
		struct wlr_render_color bc = armed
			? il_wlr_col(items[i].col)
			: il_wlr_col(th->border);

		double br = output->server->config.polish_rounded_corners
			? fmin(output->server->config.corner_radius, fmin(b.width, b.height) * 0.28)
			: 0.0;
		il_render_add_rounded_rect(pass, output->wlr_output, b.x, b.y, b.width, b.height, br, fill);
		il_render_add_rounded_outline(pass, output->wlr_output,
				b.x, b.y, b.width, b.height, br, armed ? 2.5 : 1.5, bc);

		/* Top accent stripe clipped cleanly to rounded top corners */
		if (br >= 2.0) {
			pixman_region32_t sclip;
			const pixman_region32_t *prev = il_render_push_clip(output->wlr_output, &sclip,
					b.x, b.y, b.width, 4.5);
			il_render_add_rounded_rect(pass, output->wlr_output, b.x, b.y, b.width, br * 2.0, br,
					il_wlr_col_a(items[i].col, 0.95f));
			il_render_pop_clip(&sclip, prev);
		} else {
			il_render_add_rect(pass, output->wlr_output, b.x, b.y, b.width, 4.0,
					il_wlr_col_a(items[i].col, 0.95f));
		}

		const char *text = armed ? "CONFIRM?" : items[i].label;
		double fpx = 1.7;
		double tw = il_font_measure_width(text, fpx);
		double tx = b.x + fmax(6.0, ((double)b.width - tw) * 0.5);
		double ty = b.y + ((double)b.height - il_font_line_height(fpx)) * 0.5 + 1.5;
		il_font_draw(pass, output->wlr_output, text, tx, ty, fpx,
				(double)b.width - 12.0, il_wlr_col(th->fg));

		if (armed) {
			/* Shrinking countdown bar at bottom of armed button */
			il_render_add_rounded_rect(pass, output->wlr_output,
					b.x + 8, b.y + b.height - 9,
					((double)b.width - 16.0) * rem, 4.0, 2.0,
					il_wlr_col(items[i].col));
		}
	}
}
