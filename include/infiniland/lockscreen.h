#ifndef INFINILAND_LOCKSCREEN_H
#define INFINILAND_LOCKSCREEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct il_output;
struct il_server;
struct wl_event_source;
struct wlr_render_pass;

enum il_lock_method {
	IL_LOCK_METHOD_SWIPE = 0,    /* Directional swipe sequence (U/D/L/R) */
	IL_LOCK_METHOD_KNOCK = 1,    /* 2x2 blind quadrant knock code */
	IL_LOCK_METHOD_PASSWORD = 2, /* Real Linux PAM password only */
};

enum il_lock_view {
	IL_LOCK_VIEW_TOUCH = 0,
	IL_LOCK_VIEW_PASSWORD = 1,
};

struct il_lockscreen {
	struct il_server *server;
	bool locked;
	bool curtain_open;
	enum il_lock_view view;

	/* Enrollment flow (confirm twice) */
	bool enrolling;
	int enroll_kind;      /* 1 = swipe, 2 = knock */
	char enroll_first[20];

	/* Stored salted SHA-256 secrets (loaded from ~/.config/infiniland/lock.secrets) */
	bool has_swipe;
	int swipe_target_len;
	char swipe_salt[33];
	char swipe_hash[65];

	bool has_knock;
	int knock_target_len;
	char knock_salt[33];
	char knock_hash[65];

	/* Active input buffers */
	char swipe_buf[20];
	int swipe_len;
	char knock_buf[20];
	int knock_len;

	char pass_buf[128];
	size_t pass_len;

	/* Touch gesture tracking */
	bool dragging;
	bool drag_swiped;
	double drag_x0, drag_y0;
	double drag_cur_x, drag_cur_y;
	int last_quad;          /* 0=TL, 1=TR, 2=BL, 3=BR, -1=none */
	char last_dir;          /* 'U','D','L','R',0 */
	int64_t flash_until_ms;

	/* Rate limit & status */
	int fail_count;
	bool must_password;
	char username[64];
	char status_msg[128];
	bool status_is_err;

	/* Async PAM authentication worker */
	bool auth_busy;
	int auth_pipe_r;
	int auth_pipe_w;
	struct wl_event_source *auth_ev;
	struct wl_event_source *clear_timer;
	struct wl_event_source *flash_timer;
};

void il_lockscreen_init(struct il_lockscreen *ls, struct il_server *server);
void il_lockscreen_fini(struct il_lockscreen *ls);

void il_lockscreen_lock(struct il_server *server);
void il_lockscreen_unlock(struct il_server *server);
void il_lockscreen_start_enroll(struct il_server *server, int kind); /* 1=swipe, 2=knock */
void il_lockscreen_reload_secrets(struct il_lockscreen *ls);
void il_lockscreen_clear_secrets(struct il_lockscreen *ls, int kind); /* 0=both, 1=swipe, 2=knock */

/* Input handlers return true when locked (input consumed). */
bool il_lockscreen_handle_key(struct il_server *server, uint32_t linux_keycode,
		uint32_t keysym, const char *utf8, size_t utf8_len);
void il_lockscreen_handle_osk_key(struct il_server *server, const char *label,
		uint32_t linux_keycode);
void il_lockscreen_handle_touch_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
void il_lockscreen_handle_touch_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);
void il_lockscreen_handle_touch_up(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy);

void il_lockscreen_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h);

#endif
