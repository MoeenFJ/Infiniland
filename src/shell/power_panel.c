#include "infiniland/power_panel.h"
#include "infiniland/font.h"
#include "infiniland/output.h"
#include "infiniland/server.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>

#define POWER_ARM_TIMEOUT_MS 3500
#define POWER_TICK_MS 50

static struct wlr_box panel_to_buf(struct wlr_output *output,
		double lx, double ly, double lw, double lh)
{
	float scale = output->scale;
	int x1 = (int)floor(lx * scale);
	int y1 = (int)floor(ly * scale);
	int x2 = (int)ceil((lx + lw) * scale);
	int y2 = (int)ceil((ly + lh) * scale);

	struct wlr_box box = {
		.x = x1,
		.y = y1,
		.width = (x2 > x1) ? (x2 - x1) : 1,
		.height = (y2 > y1) ? (y2 - y1) : 1,
	};

	int trans_w, trans_h;
	wlr_output_transformed_resolution(output, &trans_w, &trans_h);
	enum wl_output_transform inv = wlr_output_transform_invert(output->transform);

	struct wlr_box out_box;
	wlr_box_transform(&out_box, &box, inv, trans_w, trans_h);
	return out_box;
}

static void add_rect(struct wlr_render_pass *pass, struct wlr_output *output,
		double lx, double ly, double lw, double lh, struct wlr_render_color col)
{
	if (lw <= 0.0 || lh <= 0.0) {
		return;
	}
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = panel_to_buf(output, lx, ly, lw, lh),
		.color = col,
	});
}

static void panel_geometry(int vp_w, int vp_h, struct wlr_box *panel,
		int *btn_w, int *btn_h)
{
	int pw = (vp_w > 640) ? 580 : (vp_w - 32);
	if (pw < 320) pw = vp_w - 16;
	int ph = 132;

	panel->x = (vp_w - pw) / 2;
	panel->y = vp_h - ph - 74; /* Sit cleanly above the bottom HUD buttons */
	if (panel->y < 16) panel->y = 16;
	panel->width = pw;
	panel->height = ph;

	int gap = 10;
	*btn_w = (pw - 32 - gap * 3) / 4;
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
	pid_t pid = fork();
	if (pid == 0) {
		execl("/bin/sh", "/bin/sh", "-c", cmd, (void *)NULL);
		_exit(127);
	}
}

static void execute_power_action(struct il_server *server, enum il_power_action action)
{
	il_power_panel_close(server);
	switch (action) {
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

	const enum il_power_action actions[4] = {
		IL_POWER_LOGOUT,
		IL_POWER_RESTART,
		IL_POWER_REBOOT,
		IL_POWER_SHUTDOWN,
	};

	for (int i = 0; i < 4; i++) {
		struct wlr_box b = action_button_box(&panel, btn_w, btn_h, i);
		if (sx >= b.x && sx <= b.x + b.width &&
		    sy >= b.y && sy <= b.y + b.height) {
			if (p->armed == actions[i] && armed_remaining_frac(p) > 0.0) {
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

	struct wlr_box panel;
	int btn_w, btn_h;
	panel_geometry(vp_w, vp_h, &panel, &btn_w, &btn_h);

	/* Backdrop panel */
	add_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, panel.height,
			(struct wlr_render_color){0.06f, 0.08f, 0.12f, 0.96f});
	struct wlr_render_color pborder = {0.30f, 0.36f, 0.48f, 0.95f};
	add_rect(pass, output->wlr_output, panel.x, panel.y, panel.width, 1.5, pborder);
	add_rect(pass, output->wlr_output, panel.x, panel.y + panel.height - 1.5, panel.width, 1.5, pborder);
	add_rect(pass, output->wlr_output, panel.x, panel.y, 1.5, panel.height, pborder);
	add_rect(pass, output->wlr_output, panel.x + panel.width - 1.5, panel.y, 1.5, panel.height, pborder);

	const char *header = (p->armed == IL_POWER_NONE)
		? "SESSION & POWER  (TAP TO ARM)"
		: "TAP ARMED BUTTON AGAIN TO CONFIRM";
	struct wlr_render_color hcol = (p->armed == IL_POWER_NONE)
		? (struct wlr_render_color){0.74f, 0.82f, 0.94f, 1.0f}
		: (struct wlr_render_color){0.98f, 0.72f, 0.28f, 1.0f};
	il_font_draw(pass, output->wlr_output, header,
			panel.x + 16, panel.y + 15, 1.8, panel.width - 32, hcol);

	struct {
		enum il_power_action action;
		const char *label;
		float r, g, b;
	} items[4] = {
		{IL_POWER_LOGOUT,   "LOGOUT",   0.38f, 0.62f, 0.96f},
		{IL_POWER_RESTART,  "RESTART",  0.30f, 0.82f, 0.76f},
		{IL_POWER_REBOOT,   "REBOOT",   0.95f, 0.64f, 0.24f},
		{IL_POWER_SHUTDOWN, "SHUTDOWN", 0.92f, 0.34f, 0.40f},
	};

	double rem = armed_remaining_frac(p);

	for (int i = 0; i < 4; i++) {
		struct wlr_box b = action_button_box(&panel, btn_w, btn_h, i);
		bool armed = (p->armed == items[i].action && rem > 0.0);

		struct wlr_render_color fill = armed
			? (struct wlr_render_color){items[i].r * 0.38f, items[i].g * 0.38f, items[i].b * 0.38f, 0.98f}
			: (struct wlr_render_color){0.11f, 0.14f, 0.20f, 0.95f};
		struct wlr_render_color bc = armed
			? (struct wlr_render_color){items[i].r, items[i].g, items[i].b, 1.0f}
			: (struct wlr_render_color){0.24f, 0.29f, 0.38f, 0.90f};

		add_rect(pass, output->wlr_output, b.x, b.y, b.width, b.height, fill);
		add_rect(pass, output->wlr_output, b.x, b.y, b.width, armed ? 2.5 : 1.5, bc);
		add_rect(pass, output->wlr_output, b.x, b.y + b.height - (armed ? 2.5 : 1.5), b.width, armed ? 2.5 : 1.5, bc);
		add_rect(pass, output->wlr_output, b.x, b.y, armed ? 2.5 : 1.5, b.height, bc);
		add_rect(pass, output->wlr_output, b.x + b.width - (armed ? 2.5 : 1.5), b.y, armed ? 2.5 : 1.5, b.height, bc);

		/* Top accent stripe */
		add_rect(pass, output->wlr_output, b.x, b.y, b.width, 4.0,
				(struct wlr_render_color){items[i].r, items[i].g, items[i].b, 0.95f});

		const char *text = armed ? "CONFIRM?" : items[i].label;
		double fpx = 1.7;
		double tw = il_font_measure_width(text, fpx);
		double tx = b.x + fmax(6.0, ((double)b.width - tw) * 0.5);
		double ty = b.y + ((double)b.height - 7.0 * fpx) * 0.5;
		il_font_draw(pass, output->wlr_output, text, tx, ty, fpx,
				(double)b.width - 12.0,
				(struct wlr_render_color){0.95f, 0.97f, 1.0f, 1.0f});

		if (armed) {
			/* Shrinking countdown bar at bottom of armed button */
			add_rect(pass, output->wlr_output,
					b.x + 4, b.y + b.height - 8,
					((double)b.width - 8.0) * rem, 4.0,
					(struct wlr_render_color){items[i].r, items[i].g, items[i].b, 1.0f});
		}
	}
}
