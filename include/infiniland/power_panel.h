#ifndef INFINILAND_POWER_PANEL_H
#define INFINILAND_POWER_PANEL_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct il_output;
struct il_server;
struct wl_event_source;
struct wlr_render_pass;

enum il_power_action {
	IL_POWER_NONE = 0,
	IL_POWER_LOCK,
	IL_POWER_LOGOUT,
	IL_POWER_RESTART,
	IL_POWER_REBOOT,
	IL_POWER_SHUTDOWN,
};

struct il_power_panel {
	struct il_server *server;
	bool open;
	enum il_power_action armed;
	struct timespec armed_at;
	struct wl_event_source *timer;
};

void il_power_panel_init(struct il_power_panel *panel, struct il_server *server);
void il_power_panel_fini(struct il_power_panel *panel);
void il_power_panel_toggle(struct il_server *server);
void il_power_panel_close(struct il_server *server);

/* Returns true if the tap at (sx, sy) was consumed by the control panel. */
bool il_power_panel_handle_tap(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

void il_power_panel_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
