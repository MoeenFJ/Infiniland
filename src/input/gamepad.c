#include "infiniland/gamepad.h"
#include "infiniland/canvas.h"
#include "infiniland/input.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/util.h"
#include "infiniland/view.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>

#define GP_SCAN_MS     3000
#define GP_TICK_MS     16
#define GP_DEADZONE    0.16
#define GP_DBL_TAP_MS  240

static bool test_bit(const unsigned long *bits, int bit)
{
	return (bits[bit / (8 * sizeof(unsigned long))] &
	        (1UL << (bit % (8 * sizeof(unsigned long))))) != 0;
}

static bool is_gamepad_fd(int fd)
{
	unsigned long ev_bits[(EV_MAX + 7) / 8] = {0};
	unsigned long key_bits[(KEY_MAX + 7) / 8] = {0};
	unsigned long abs_bits[(ABS_MAX + 7) / 8] = {0};

	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0) return false;
	if (!test_bit(ev_bits, EV_KEY) || !test_bit(ev_bits, EV_ABS)) return false;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) return false;
	if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0) return false;

	bool has_btn = test_bit(key_bits, BTN_SOUTH) || test_bit(key_bits, BTN_GAMEPAD);
	bool has_stick = test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y);
	return has_btn && has_stick;
}

static double apply_deadzone(double v)
{
	double a = fabs(v);
	if (a < GP_DEADZONE) return 0.0;
	double n = (a - GP_DEADZONE) / (1.0 - GP_DEADZONE);
	double curved = n * n;
	return (v < 0.0) ? -curved : curved;
}

static double norm_axis(const struct il_gamepad_dev *d, int code, int val, bool trigger)
{
	if (code < 0 || code >= 64) return 0.0;
	int lo = d->abs_min[code];
	int hi = d->abs_max[code];
	if (hi <= lo) return 0.0;
	if (trigger) {
		return il_clampd((double)(val - lo) / (double)(hi - lo), 0.0, 1.0);
	}
	double mid = 0.5 * (double)(lo + hi);
	double half = 0.5 * (double)(hi - lo);
	return il_clampd(((double)val - mid) / half, -1.0, 1.0);
}

static void toggle_unfocus(struct il_server *server)
{
	struct il_output *primary = il_output_primary(server);
	if (!primary) return;
	if (il_canvas_is_unfocused(&server->canvas)) {
		if (!wl_list_empty(&server->views)) {
			struct il_view *v = wl_container_of(server->views.next, v, link);
			if (il_view_is_visible(v)) {
				il_view_focus_frame(v);
				return;
			}
		}
		il_canvas_fly_to(&server->canvas, server->canvas.cam_x, server->canvas.cam_y, 1.0);
	} else {
		double target = fmax(server->canvas.min_zoom,
				server->config.zoom_unfocus_threshold * 0.72);
		il_canvas_fly_to(&server->canvas, server->canvas.cam_x, server->canvas.cam_y, target);
		server->canvas.snap_focused = false;
	}
	il_outputs_damage_all(server);
}

static int on_home_tap_timer(void *data)
{
	struct il_gamepad *gp = data;
	if (gp->pending_home_tap) {
		gp->pending_home_tap = false;
		if (gp->desktop_mode && !gp->server->lockscreen.locked) {
			toggle_unfocus(gp->server);
		}
	}
	return 0;
}

static bool gp_desktop_active(const struct il_gamepad *gp)
{
	const struct il_server *srv = gp->server;
	return gp->desktop_mode &&
	       !srv->lockscreen.locked &&
	       !srv->overview.active &&
	       il_canvas_is_unfocused(&srv->canvas);
}

static void gp_emit_button(struct il_gamepad *gp, uint32_t btn, bool pressed, uint32_t msec)
{
	struct il_server *srv = gp->server;
	if (!srv->seat || srv->lockscreen.locked) return;
	wlr_seat_pointer_notify_button(srv->seat, msec, btn,
			pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
	wlr_seat_pointer_notify_frame(srv->seat);
}

static void gp_release_pointer_buttons(struct il_gamepad *gp, uint32_t msec)
{
	for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
		struct il_gamepad_dev *d = &gp->devs[i];
		if (d->l1_down) {
			d->l1_down = false;
			gp_emit_button(gp, BTN_LEFT, false, msec);
		}
		if (d->r1_down) {
			d->r1_down = false;
			gp_emit_button(gp, BTN_RIGHT, false, msec);
		}
	}
}

static void gp_close_dev(struct il_gamepad_dev *d)
{
	if (d->ev) {
		wl_event_source_remove(d->ev);
		d->ev = NULL;
	}
	if (d->fd >= 0) {
		close(d->fd);
		d->fd = -1;
	}
	d->path[0] = '\0';
	d->lx = d->ly = d->rx = d->ry = d->l2 = d->r2 = 0.0;
	d->home_down = false;
	d->home_chord_used = false;
	d->hid_generic_ps = false;
	d->l1_down = false;
	d->r1_down = false;
}

static void gp_handle_event(struct il_gamepad *gp, struct il_gamepad_dev *d,
		const struct input_event *ev)
{
	struct il_server *srv = gp->server;
	uint32_t msec = (uint32_t)((int64_t)ev->time.tv_sec * 1000LL + ev->time.tv_usec / 1000LL);

	if (ev->type == EV_KEY) {
		/* Normalize DualShock 4 / DualSense button codes under hid-generic */
		uint16_t code = ev->code;
		if (d->hid_generic_ps) {
			if (code == BTN_WEST) code = BTN_TL;       /* L1 */
			else if (code == BTN_Z) code = BTN_TR;     /* R1 */
			else if (code == BTN_TL) code = BTN_TL2;   /* L2 digital */
			else if (code == BTN_TR) code = BTN_TR2;   /* R2 digital */
			else if (code == BTN_TR2) code = BTN_START;/* Options */
			else if (code == BTN_TL2) code = BTN_SELECT;
		}
		if (code == BTN_MODE) {
			if (ev->value == 1) {
				d->home_down = true;
				d->home_chord_used = false;
			} else if (ev->value == 0 && d->home_down) {
				d->home_down = false;
				if (!d->home_chord_used && gp->desktop_mode && !srv->lockscreen.locked) {
					int64_t now = il_now_ms();
					if (gp->pending_home_tap && now - d->home_last_tap_ms <= GP_DBL_TAP_MS) {
						gp->pending_home_tap = false;
						if (gp->home_tap_timer) {
							wl_event_source_timer_update(gp->home_tap_timer, 0);
						}
						il_osk_builtin_toggle(srv);
					} else {
						gp->pending_home_tap = true;
						d->home_last_tap_ms = now;
						if (gp->home_tap_timer) {
							wl_event_source_timer_update(gp->home_tap_timer, GP_DBL_TAP_MS);
						}
					}
				}
				d->home_chord_used = false;
			}
			return;
		}

		if (d->home_down && ev->value == 1) {
			if (code == BTN_START) {
				d->home_chord_used = true;
				gp->desktop_mode = !gp->desktop_mode;
				if (!gp->desktop_mode) {
					gp_release_pointer_buttons(gp, msec);
				}
				il_system_show_osd(srv, 5);
				wlr_log(WLR_INFO, "Gamepad mode: %s",
						gp->desktop_mode ? "Desktop" : "Game Passthrough");
				return;
			}
			if (gp->desktop_mode && !srv->lockscreen.locked) {
				if (code == BTN_TL) {
					d->home_chord_used = true;
					il_input_cycle_spatial_app(srv, -1);
					return;
				}
				if (code == BTN_TR) {
					d->home_chord_used = true;
					il_input_cycle_spatial_app(srv, 1);
					return;
				}
				if (code == BTN_TL2) {
					d->home_chord_used = true;
					il_canvas_cycle_bookmark(&srv->canvas, -1);
					return;
				}
				if (code == BTN_TR2) {
					d->home_chord_used = true;
					il_canvas_cycle_bookmark(&srv->canvas, 1);
					return;
				}
			}
		}

		if (code == BTN_TL2) {
			d->l2 = (ev->value > 0) ? 1.0 : 0.0;
			return;
		}
		if (code == BTN_TR2) {
			d->r2 = (ev->value > 0) ? 1.0 : 0.0;
			return;
		}

		bool active = gp_desktop_active(gp);
		if (code == BTN_TL && ev->value != 2) {
			bool down = (ev->value == 1);
			if (down && active) {
				d->l1_down = true;
				gp_emit_button(gp, BTN_LEFT, true, msec);
			} else if (!down && d->l1_down) {
				d->l1_down = false;
				gp_emit_button(gp, BTN_LEFT, false, msec);
			}
		} else if (code == BTN_TR && ev->value != 2) {
			bool down = (ev->value == 1);
			if (down && active) {
				d->r1_down = true;
				gp_emit_button(gp, BTN_RIGHT, true, msec);
			} else if (!down && d->r1_down) {
				d->r1_down = false;
				gp_emit_button(gp, BTN_RIGHT, false, msec);
			}
		}
		return;
	}

	if (ev->type == EV_ABS) {
		int acode = ev->code;
		if (d->hid_generic_ps) {
			/* DualShock 4 / DualSense under hid-generic swaps right stick and triggers:
			 *   ABS_Z (2)  -> Right stick X    ABS_RX (3) -> L2
			 *   ABS_RZ (5) -> Right stick Y    ABS_RY (4) -> R2 */
			if (acode == ABS_Z)       acode = ABS_RX;
			else if (acode == ABS_RZ) acode = ABS_RY;
			else if (acode == ABS_RX) acode = ABS_Z;
			else if (acode == ABS_RY) acode = ABS_RZ;
		}
		switch (acode) {
		case ABS_X:  d->lx = apply_deadzone(norm_axis(d, ev->code, ev->value, false)); break;
		case ABS_Y:  d->ly = apply_deadzone(norm_axis(d, ev->code, ev->value, false)); break;
		case ABS_RX: d->rx = apply_deadzone(norm_axis(d, ev->code, ev->value, false)); break;
		case ABS_RY: d->ry = apply_deadzone(norm_axis(d, ev->code, ev->value, false)); break;
		case ABS_Z:
			d->l2 = norm_axis(d, ev->code, ev->value, true);
			if (d->home_down && gp->desktop_mode && !srv->lockscreen.locked) {
				if (d->l2 > 0.65 && !gp->l2_chord_armed) {
					gp->l2_chord_armed = true;
					d->home_chord_used = true;
					il_canvas_cycle_bookmark(&srv->canvas, -1);
				} else if (d->l2 < 0.25) {
					gp->l2_chord_armed = false;
				}
			}
			break;
		case ABS_RZ:
			d->r2 = norm_axis(d, ev->code, ev->value, true);
			if (d->home_down && gp->desktop_mode && !srv->lockscreen.locked) {
				if (d->r2 > 0.65 && !gp->r2_chord_armed) {
					gp->r2_chord_armed = true;
					d->home_chord_used = true;
					il_canvas_cycle_bookmark(&srv->canvas, 1);
				} else if (d->r2 < 0.25) {
					gp->r2_chord_armed = false;
				}
			}
			break;
		default:
			break;
		}
	}
}

static int on_gp_readable(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_gamepad *gp = data;
	struct il_gamepad_dev *d = NULL;
	for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
		if (gp->devs[i].fd == fd) {
			d = &gp->devs[i];
			break;
		}
	}
	if (!d) return 0;

	struct input_event evs[32];
	for (;;) {
		ssize_t n = read(fd, evs, sizeof(evs));
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) break;
			gp_close_dev(d);
			return 0;
		}
		if (n == 0) {
			gp_close_dev(d);
			return 0;
		}
		size_t count = (size_t)n / sizeof(evs[0]);
		for (size_t i = 0; i < count; i++) {
			gp_handle_event(gp, d, &evs[i]);
		}
	}
	return 0;
}

static int on_gp_tick(void *data)
{
	struct il_gamepad *gp = data;
	struct il_server *srv = gp->server;
	if (!gp_desktop_active(gp)) {
		gp_release_pointer_buttons(gp, (uint32_t)il_now_ms());
		wl_event_source_timer_update(gp->tick_timer, GP_TICK_MS);
		return 0;
	}

	double lx = 0.0, ly = 0.0, rx = 0.0, ry = 0.0, l2 = 0.0, r2 = 0.0;
	bool home_held = false;
	for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
		struct il_gamepad_dev *d = &gp->devs[i];
		if (d->fd < 0) continue;
		lx += d->lx; ly += d->ly;
		rx += d->rx; ry += d->ry;
		if (!d->home_down) {
			l2 = fmax(l2, d->l2);
			r2 = fmax(r2, d->r2);
		} else {
			home_held = true;
		}
	}
	(void)home_held;

	bool changed = false;
	double dt = (double)GP_TICK_MS / 1000.0;
	int vp_w = 1280, vp_h = 800;
	struct il_output *primary = il_output_primary(srv);
	if (primary) {
		il_output_logical_size(primary, &vp_w, &vp_h);
	}

	/* Left stick -> virtual cursor */
	if ((fabs(lx) > 0.001 || fabs(ly) > 0.001) && srv->input.cursor) {
		double dx = lx * 720.0 * dt;
		double dy = ly * 720.0 * dt;
		wlr_cursor_move(srv->input.cursor, NULL, dx, dy);
		srv->input.last_ptr_sx = srv->input.cursor->x;
		srv->input.last_ptr_sy = srv->input.cursor->y;
		if (srv->seat) {
			uint32_t msec = (uint32_t)il_now_ms();
			wlr_seat_pointer_notify_motion(srv->seat, msec,
					srv->input.cursor->x, srv->input.cursor->y);
			wlr_seat_pointer_notify_frame(srv->seat);
		}
		changed = true;
	}

	/* Right stick -> canvas pan (screen-space px/sec) */
	if (fabs(rx) > 0.001 || fabs(ry) > 0.001) {
		il_canvas_pan_screen(&srv->canvas, -rx * 900.0 * dt, -ry * 900.0 * dt);
		changed = true;
	}

	/* Analog L2/R2 -> zoom out / zoom in at cursor */
	double znet = r2 - l2;
	if (fabs(znet) > 0.08) {
		double cx = srv->input.cursor ? srv->input.cursor->x : (double)vp_w * 0.5;
		double cy = srv->input.cursor ? srv->input.cursor->y : (double)vp_h * 0.5;
		double factor = exp(znet * 1.65 * dt);
		il_canvas_zoom_at(&srv->canvas, vp_w, vp_h, cx, cy, factor);
		changed = true;
	}

	if (changed) {
		il_outputs_damage_all(srv);
	}
	wl_event_source_timer_update(gp->tick_timer, GP_TICK_MS);
	return 0;
}

static bool gp_already_open(const struct il_gamepad *gp, const char *path)
{
	for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
		if (gp->devs[i].fd >= 0 && strcmp(gp->devs[i].path, path) == 0) {
			return true;
		}
	}
	return false;
}

static void gp_scan(struct il_gamepad *gp)
{
	DIR *dir = opendir("/dev/input");
	if (!dir) return;
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (strncmp(ent->d_name, "event", 5) != 0) continue;
		char path[64];
		snprintf(path, sizeof(path), "/dev/input/%.48s", ent->d_name);
		if (gp_already_open(gp, path)) continue;

		int slot = -1;
		for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
			if (gp->devs[i].fd < 0) { slot = i; break; }
		}
		if (slot < 0) break;

		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		if (!is_gamepad_fd(fd)) {
			close(fd);
			continue;
		}
		struct il_gamepad_dev *d = &gp->devs[slot];
		d->fd = fd;
		snprintf(d->path, sizeof(d->path), "%s", path);
		d->hid_generic_ps = false;
		struct input_id id = {0};
		if (ioctl(fd, EVIOCGID, &id) == 0 && id.vendor == 0x054c &&
		    (id.product == 0x05c4 || id.product == 0x09cc ||
		     id.product == 0x0ce6 || id.product == 0x0df2)) {
			/* Distinguish hid-generic (driver symlink) from hid-sony / hid-playstation */
			char drv_link[160], drv_target[256] = {0};
			snprintf(drv_link, sizeof(drv_link),
					"/sys/class/input/%.48s/device/device/driver", ent->d_name);
			ssize_t rl = readlink(drv_link, drv_target, sizeof(drv_target) - 1);
			if (rl > 0 && strstr(drv_target, "hid-generic") != NULL) {
				d->hid_generic_ps = true;
			}
		}
		for (int a = 0; a < 64; a++) {
			struct input_absinfo ai;
			if (ioctl(fd, EVIOCGABS(a), &ai) == 0) {
				d->abs_min[a] = ai.minimum;
				d->abs_max[a] = ai.maximum;
			}
		}
		d->ev = wl_event_loop_add_fd(gp->server->wl_event_loop, fd,
				WL_EVENT_READABLE, on_gp_readable, gp);
		wlr_log(WLR_INFO, "Gamepad connected: %s (vid=%04x pid=%04x hid_generic_ps=%d)",
				path, id.vendor, id.product, d->hid_generic_ps ? 1 : 0);
	}
	closedir(dir);
}

static int on_gp_scan_timer(void *data)
{
	struct il_gamepad *gp = data;
	gp_scan(gp);
	wl_event_source_timer_update(gp->scan_timer, GP_SCAN_MS);
	return 0;
}

void il_gamepad_init(struct il_gamepad *gp, struct il_server *server)
{
	memset(gp, 0, sizeof(*gp));
	gp->server = server;
	gp->desktop_mode = true;
	for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
		gp->devs[i].fd = -1;
	}
	gp->home_tap_timer = wl_event_loop_add_timer(server->wl_event_loop, on_home_tap_timer, gp);
	gp->scan_timer = wl_event_loop_add_timer(server->wl_event_loop, on_gp_scan_timer, gp);
	gp->tick_timer = wl_event_loop_add_timer(server->wl_event_loop, on_gp_tick, gp);
	gp_scan(gp);
	wl_event_source_timer_update(gp->scan_timer, GP_SCAN_MS);
	wl_event_source_timer_update(gp->tick_timer, GP_TICK_MS);
}

void il_gamepad_fini(struct il_gamepad *gp)
{
	if (!gp) return;
	if (gp->home_tap_timer) { wl_event_source_remove(gp->home_tap_timer); gp->home_tap_timer = NULL; }
	if (gp->scan_timer) { wl_event_source_remove(gp->scan_timer); gp->scan_timer = NULL; }
	if (gp->tick_timer) { wl_event_source_remove(gp->tick_timer); gp->tick_timer = NULL; }
	for (int i = 0; i < IL_GAMEPAD_MAX; i++) {
		gp_close_dev(&gp->devs[i]);
	}
}
