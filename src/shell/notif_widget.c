/*
 * Built-in Notification Feed / Inbox widget for Infiniland.
 *
 * Implements a lightweight org.freedesktop.Notifications D-Bus listener
 * directly on the compositor's wl_event_loop via sd-bus (zero threads,
 * zero external dependencies). Keeps the latest 32 notifications, tracks
 * unread count, displays the top 3 cards stacked cleanly, and supports:
 *  - Tap [CLEAR] to dismiss all notifications
 *  - Tap [x] on a card or swipe horizontally (>44 px) to dismiss it
 *  - Tap the unread pill badge in the header to mark all as read
 *
 * Gracefully defers if another daemon already owns the bus name.
 */

#include "infiniland/notif_widget.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/widgets.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

#define NOTIF_MAX_ITEMS   32
#define NOTIF_VISIBLE     3
#define NOTIF_SWIPE_PX    44.0
#define NOTIF_RETRY_MS    5000
#define NOTIF_AGE_MS      60000
#define NOTIF_MAX_RETRIES 6

#ifndef INFINILAND_VERSION
#define INFINILAND_VERSION "0.2.3"
#endif

struct il_notif_item {
	uint32_t id;
	char app[48];
	char summary[96];
	char body[160];
	uint8_t urgency; /* 0=low, 1=normal, 2=critical */
	bool unread;
	time_t created_at;
};

struct il_notif_state {
	struct il_server *server;
	struct sd_bus *bus;
	struct sd_bus_slot *vtable_slot;
	struct wl_event_source *bus_ev;
	struct wl_event_source *timer;
	bool owns_name;
	bool external_daemon;
	int connect_retries;
	uint32_t next_id;

	struct il_notif_item items[NOTIF_MAX_ITEMS]; /* index 0 = newest */
	size_t count;

	/* Interactive swipe-to-dismiss tracking */
	bool dragging;
	int drag_card;       /* 0..NOTIF_VISIBLE-1 or -1 */
	double drag_start_x;
	double drag_start_y;
	double drag_dx;
};

static void notif_damage(struct il_notif_state *st)
{
	struct il_server *server = st->server;
	if (!server || !il_server_hud_visible(server)) return;
	struct il_widgets *ws = &server->widgets;
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && strcmp(ws->slots[i].desc->id, "notifications") == 0) {
			if (ws->slots[i].visible_last && ws->slots[i].rw > 0.0) {
				il_outputs_damage_box(server,
						ws->slots[i].rx - 8.0, ws->slots[i].ry - 8.0,
						ws->slots[i].rw + 16.0, ws->slots[i].rh + 16.0);
			} else {
				il_outputs_damage_all(server);
			}
			return;
		}
	}
}

static size_t notif_unread_count(const struct il_notif_state *st)
{
	size_t n = 0;
	for (size_t i = 0; i < st->count; i++) {
		if (st->items[i].unread) n++;
	}
	return n;
}

static void notif_emit_closed(struct il_notif_state *st, uint32_t id, uint32_t reason)
{
	if (!st->bus || !st->owns_name || id == 0) return;
	sd_bus_emit_signal(st->bus,
			"/org/freedesktop/Notifications",
			"org.freedesktop.Notifications",
			"NotificationClosed",
			"uu", id, reason);
	sd_bus_flush(st->bus);
}

static void notif_remove_at(struct il_notif_state *st, size_t idx, uint32_t reason)
{
	if (idx >= st->count) return;
	uint32_t id = st->items[idx].id;
	if (idx + 1 < st->count) {
		memmove(&st->items[idx], &st->items[idx + 1],
				(st->count - idx - 1) * sizeof(st->items[0]));
	}
	st->count--;
	notif_emit_closed(st, id, reason);
}

static void notif_clear_all(struct il_notif_state *st)
{
	while (st->count > 0) {
		notif_remove_at(st, st->count - 1, 2); /* 2 = dismissed by user */
	}
	notif_damage(st);
}

/* Strip basic HTML/Pango tags and decode common entities for clean single-line text */
static void sanitize_text(const char *src, char *dst, size_t cap, bool strip_tags)
{
	if (!cap) return;
	dst[0] = '\0';
	if (!src) return;

	size_t o = 0;
	bool last_space = true;
	for (size_t i = 0; src[i] && o + 1 < cap; ) {
		if (strip_tags && src[i] == '<') {
			const char *end = strchr(src + i, '>');
			if (end) {
				i = (size_t)(end - src) + 1;
				if (!last_space && o + 1 < cap) {
					dst[o++] = ' ';
					last_space = true;
				}
				continue;
			}
		}
		if (strip_tags && src[i] == '&') {
			char ch = 0;
			size_t adv = 0;
			if (strncmp(src + i, "&amp;", 5) == 0) { ch = '&'; adv = 5; }
			else if (strncmp(src + i, "&lt;", 4) == 0) { ch = '<'; adv = 4; }
			else if (strncmp(src + i, "&gt;", 4) == 0) { ch = '>'; adv = 4; }
			else if (strncmp(src + i, "&quot;", 6) == 0) { ch = '"'; adv = 6; }
			else if (strncmp(src + i, "&apos;", 6) == 0) { ch = '\''; adv = 6; }
			else if (strncmp(src + i, "&#39;", 5) == 0) { ch = '\''; adv = 5; }
			if (adv > 0) {
				dst[o++] = ch;
				last_space = false;
				i += adv;
				continue;
			}
		}
		unsigned char c = (unsigned char)src[i++];
		if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
			if (!last_space && o + 1 < cap) {
				dst[o++] = ' ';
				last_space = true;
			}
		} else if (c >= 0x20) {
			dst[o++] = (char)c;
			last_space = false;
		}
	}
	while (o > 0 && dst[o - 1] == ' ') o--;
	dst[o] = '\0';
}

static void format_age(time_t created, time_t now, char *buf, size_t cap)
{
	int64_t diff = (int64_t)(now - created);
	if (diff < 60) {
		snprintf(buf, cap, "now");
	} else if (diff < 3600) {
		snprintf(buf, cap, "%lldm", (long long)(diff / 60));
	} else if (diff < 86400) {
		snprintf(buf, cap, "%lldh", (long long)(diff / 3600));
	} else {
		snprintf(buf, cap, "%lldd", (long long)(diff / 86400));
	}
}

/* ---- org.freedesktop.Notifications D-Bus handlers ---- */

static int dbus_get_capabilities(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)userdata;
	(void)err;
	return sd_bus_reply_method_return(m, "as", 2, "body", "persistence");
}

static int dbus_get_server_info(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)userdata;
	(void)err;
	return sd_bus_reply_method_return(m, "ssss",
			"Infiniland", "Infiniland", INFINILAND_VERSION, "1.2");
}

static int dbus_close_notification(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)err;
	struct il_notif_state *st = userdata;
	uint32_t id = 0;
	int r = sd_bus_message_read(m, "u", &id);
	if (r < 0) return r;

	for (size_t i = 0; i < st->count; i++) {
		if (st->items[i].id == id) {
			notif_remove_at(st, i, 3); /* 3 = closed by CloseNotification call */
			notif_damage(st);
			break;
		}
	}
	return sd_bus_reply_method_return(m, "");
}

static int dbus_notify(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)err;
	struct il_notif_state *st = userdata;
	const char *app_name = "", *app_icon = "", *summary = "", *body = "";
	uint32_t replaces_id = 0;
	int32_t expire_timeout = -1;
	uint8_t urgency = 1;

	int r = sd_bus_message_read(m, "susss", &app_name, &replaces_id,
			&app_icon, &summary, &body);
	if (r < 0) return r;
	(void)app_icon;

	/* Skip actions string array */
	r = sd_bus_message_skip(m, "as");
	if (r < 0) return r;

	/* Parse hints dict for urgency byte */
	if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
		while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
			const char *key = NULL;
			if (sd_bus_message_read(m, "s", &key) >= 0 && key) {
				if (strcmp(key, "urgency") == 0) {
					if (sd_bus_message_enter_container(m, 'v', "y") >= 0) {
						uint8_t u = 1;
						if (sd_bus_message_read(m, "y", &u) >= 0 && u <= 2) {
							urgency = u;
						}
						sd_bus_message_exit_container(m);
					} else {
						sd_bus_message_skip(m, "v");
					}
				} else {
					sd_bus_message_skip(m, "v");
				}
			}
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
	}

	sd_bus_message_read(m, "i", &expire_timeout);
	(void)expire_timeout;

	uint32_t id = replaces_id;
	if (id == 0) {
		if (++st->next_id == 0) st->next_id = 1;
		id = st->next_id;
	} else {
		/* Remove existing notification being replaced so newest floats to top */
		for (size_t i = 0; i < st->count; i++) {
			if (st->items[i].id == id) {
				if (i + 1 < st->count) {
					memmove(&st->items[i], &st->items[i + 1],
							(st->count - i - 1) * sizeof(st->items[0]));
				}
				st->count--;
				break;
			}
		}
	}

	/* Shift down and insert at index 0 (newest first) */
	if (st->count >= NOTIF_MAX_ITEMS) {
		st->count = NOTIF_MAX_ITEMS - 1;
	}
	if (st->count > 0) {
		memmove(&st->items[1], &st->items[0], st->count * sizeof(st->items[0]));
	}
	st->count++;

	struct il_notif_item *it = &st->items[0];
	memset(it, 0, sizeof(*it));
	it->id = id;
	it->urgency = urgency;
	it->unread = true;
	it->created_at = time(NULL);
	sanitize_text(app_name, it->app, sizeof(it->app), false);
	sanitize_text(summary, it->summary, sizeof(it->summary), false);
	sanitize_text(body, it->body, sizeof(it->body), true);
	if (!it->app[0]) snprintf(it->app, sizeof(it->app), "System");
	if (!it->summary[0] && it->body[0]) {
		size_t n = strlen(it->body);
		if (n >= sizeof(it->summary)) {
			n = sizeof(it->summary) - 1;
			while (n > 0 && (((unsigned char)it->body[n]) & 0xC0) == 0x80) {
				n--;
			}
		}
		memcpy(it->summary, it->body, n);
		it->summary[n] = '\0';
		it->body[0] = '\0';
	} else if (!it->summary[0]) {
		snprintf(it->summary, sizeof(it->summary), "Notification");
	}

	notif_damage(st);
	return sd_bus_reply_method_return(m, "u", id);
}

static const sd_bus_vtable g_notif_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("GetCapabilities", "", "as", dbus_get_capabilities, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Notify", "susssasa{sv}i", "u", dbus_notify, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("CloseNotification", "u", "", dbus_close_notification, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("GetServerInformation", "", "ssss", dbus_get_server_info, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_SIGNAL("NotificationClosed", "uu", 0),
	SD_BUS_SIGNAL("ActionInvoked", "us", 0),
	SD_BUS_VTABLE_END
};

static int notif_on_bus_fd(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)mask;
	struct il_notif_state *st = data;
	if (!st->bus) return 0;
	while (sd_bus_process(st->bus, NULL) > 0) {
	}
	return 0;
}

static void notif_disconnect_bus(struct il_notif_state *st)
{
	if (st->bus_ev) {
		wl_event_source_remove(st->bus_ev);
		st->bus_ev = NULL;
	}
	if (st->vtable_slot) {
		sd_bus_slot_unref(st->vtable_slot);
		st->vtable_slot = NULL;
	}
	if (st->bus) {
		if (st->owns_name) {
			sd_bus_release_name(st->bus, "org.freedesktop.Notifications");
		}
		sd_bus_flush_close_unref(st->bus);
		st->bus = NULL;
	}
	st->owns_name = false;
}

static bool notif_try_connect(struct il_notif_state *st)
{
	if (st->owns_name && st->bus) return true;
	if (!st->bus) {
		int r = sd_bus_open_user(&st->bus);
		if (r < 0) {
			st->bus = NULL;
			return false;
		}
		r = sd_bus_add_object_vtable(st->bus, &st->vtable_slot,
				"/org/freedesktop/Notifications",
				"org.freedesktop.Notifications",
				g_notif_vtable, st);
		if (r < 0) {
			wlr_log(WLR_ERROR, "notifications: failed to add vtable: %s", strerror(-r));
			notif_disconnect_bus(st);
			return false;
		}
		int bfd = sd_bus_get_fd(st->bus);
		if (bfd >= 0) {
			st->bus_ev = wl_event_loop_add_fd(st->server->wl_event_loop,
					bfd, WL_EVENT_READABLE, notif_on_bus_fd, st);
		}
	}

	int r = sd_bus_request_name(st->bus, "org.freedesktop.Notifications", 0);
	if (r >= 0) {
		st->owns_name = true;
		st->external_daemon = false;
		wlr_log(WLR_INFO, "notifications: registered org.freedesktop.Notifications");
		while (sd_bus_process(st->bus, NULL) > 0) {
		}
		notif_damage(st);
		return true;
	}
	if (r == -EEXIST) {
		st->external_daemon = true;
		wlr_log(WLR_INFO, "notifications: bus name already owned by another daemon");
		notif_disconnect_bus(st);
		notif_damage(st);
		return false;
	}
	return false;
}

static int notif_on_timer(void *data)
{
	struct il_notif_state *st = data;
	if (!st->server) return 0;

	if (!st->owns_name && !st->external_daemon && st->connect_retries < NOTIF_MAX_RETRIES) {
		st->connect_retries++;
		notif_try_connect(st);
	}
	if (st->count > 0 && il_widgets_is_enabled(&st->server->widgets, "notifications") &&
	    il_server_hud_visible(st->server)) {
		notif_damage(st); /* Refresh relative timestamps */
	}
	wl_event_source_timer_update(st->timer,
			(!st->owns_name && !st->external_daemon && st->connect_retries < NOTIF_MAX_RETRIES)
			? NOTIF_RETRY_MS : NOTIF_AGE_MS);
	return 0;
}

/* ---- Geometry helpers shared by render & hit-testing ---- */

static void notif_layout(double x, double y, double w, double h,
		double *hdr_h, double *card_x, double *card_w, double *card_y0, double *card_h, double *card_gap)
{
	(void)h;
	*hdr_h = 30.0;
	*card_x = x + 8.0;
	*card_w = w - 16.0;
	*card_y0 = y + *hdr_h + 4.0;
	*card_h = 44.0;
	*card_gap = 6.0;
}

/* ---- Infiniland widget descriptor callbacks ---- */

static void *notif_init(struct il_server *server)
{
	struct il_notif_state *st = calloc(1, sizeof(*st));
	if (!st) return NULL;
	st->server = server;
	st->drag_card = -1;

	notif_try_connect(st);
	st->timer = wl_event_loop_add_timer(server->wl_event_loop, notif_on_timer, st);
	wl_event_source_timer_update(st->timer,
			(!st->owns_name && !st->external_daemon) ? NOTIF_RETRY_MS : NOTIF_AGE_MS);
	return st;
}

static void notif_fini(void *user_data)
{
	struct il_notif_state *st = user_data;
	if (!st) return;
	if (st->timer) {
		wl_event_source_remove(st->timer);
		st->timer = NULL;
	}
	notif_disconnect_bus(st);
	free(st);
}

static void notif_render(struct il_widget_ctx *ctx, struct wlr_render_pass *pass,
		struct il_output *output, double x, double y, double w, double h)
{
	struct il_notif_state *st = ctx->user_data;
	if (!st) return;
	const struct il_theme *th = ctx->theme;
	const struct il_widget_api *a = ctx->api;

	a->draw_pill(pass, output, x, y, w, h);

	double hdr_h, cx, cw, cy0, ch, cgap;
	notif_layout(x, y, w, h, &hdr_h, &cx, &cw, &cy0, &ch, &cgap);

	/* Header: "Inbox" + unread pill + [CLEAR] when items exist */
	a->draw_text_bold(pass, output, "Inbox", x + 12.0, y + 9.0, 1.35, 64.0, th->fg);

	size_t unread = notif_unread_count(st);
	char badge[16];
	snprintf(badge, sizeof(badge), "%zu", unread > 0 ? unread : st->count);
	double bx = x + 12.0 + a->measure_text_bold("Inbox", 1.35) + 7.0;
	double bw = fmax(18.0, a->measure_text_bold(badge, 1.0) + 10.0);
	a->draw_rounded_rect(pass, output, bx, y + 8.5, bw, 16.0, 8.0,
			unread > 0 ? th->accent : th->surface_alt);
	double btw = a->measure_text_bold(badge, 1.0);
	a->draw_text_bold(pass, output, badge, bx + (bw - btw) * 0.5, y + 10.0, 1.0, bw,
			unread > 0 ? th->accent_fg : th->fg_muted);

	if (st->count > 0) {
		const char *cl = "CLEAR";
		double clw = a->measure_text_bold(cl, 0.95) + 10.0;
		double clx = x + w - 10.0 - clw;
		a->draw_rounded_rect(pass, output, clx, y + 8.5, clw, 16.0, 6.0, th->surface_alt);
		a->draw_text_bold(pass, output, cl, clx + 5.0, y + 10.5, 0.95, clw, th->fg_muted);
	}

	/* Subtle divider below header */
	struct il_color div_c = { th->border.r, th->border.g, th->border.b, th->border.a * 0.7f };
	a->draw_rect(pass, output, x + 10.0, y + hdr_h, w - 20.0, 1.0, div_c);

	/* Empty state */
	if (st->count == 0) {
		const char *msg = st->external_daemon ? "Managed externally"
			: (!st->owns_name ? "Waiting for D-Bus" : "All clear");
		const char *sub = st->external_daemon ? "Another daemon active"
			: "No notifications";
		double mw = a->measure_text_bold(msg, 1.25);
		double sw = a->measure_text(sub, 1.05);
		double mid_y = y + hdr_h + (h - hdr_h) * 0.5;
		a->draw_text_bold(pass, output, msg, x + (w - mw) * 0.5, mid_y - 16.0, 1.25, w - 24.0, th->fg);
		a->draw_text(pass, output, sub, x + (w - sw) * 0.5, mid_y + 4.0, 1.05, w - 24.0, th->fg_muted);
		return;
	}

	/* Stack up to 3 latest notification cards (clipped inside card body during swipe) */
	time_t now = time(NULL);
	size_t show = (st->count < NOTIF_VISIBLE) ? st->count : NOTIF_VISIBLE;
	double card_r = fmin(ctx->server->config.corner_radius * 0.65, 9.0);
	pixman_region32_t clip_store;
	const pixman_region32_t *prev_clip = il_render_push_clip(
			output->wlr_output, &clip_store, x + 2.0, y + hdr_h, w - 4.0, h - hdr_h - 2.0);
	for (size_t i = 0; i < show; i++) {
		const struct il_notif_item *it = &st->items[i];
		double dx = (st->dragging && (int)i == st->drag_card) ? st->drag_dx : 0.0;
		float fade = 1.0f - (float)fmin(0.85, fabs(dx) / (cw * 0.75));
		double cy = cy0 + (double)i * (ch + cgap);
		double draw_x = cx + dx;

		struct il_color bg = it->unread ? th->surface_active : th->surface_alt;
		bg.a *= fade;
		a->draw_rounded_rect(pass, output, draw_x, cy, cw, ch, card_r, bg);

		/* Left urgency indicator stripe */
		struct il_color bar_c = (it->urgency == 2) ? th->danger
			: (it->urgency == 0 ? th->fg_muted : th->accent);
		bar_c.a *= fade;
		a->draw_rounded_rect(pass, output, draw_x + 3.0, cy + 7.0, 2.5, ch - 14.0, 1.25, bar_c);

		/* Top row: app name + relative age + subtle close [x] */
		char age[16];
		format_age(it->created_at, now, age, sizeof(age));
		double age_w = a->measure_text(age, 0.95);
		struct il_color fg_m = th->fg_muted; fg_m.a *= fade;
		struct il_color fg_p = th->fg; fg_p.a *= fade;

		a->draw_text_bold(pass, output, it->app, draw_x + 10.0, cy + 5.5, 1.0,
				fmax(24.0, cw - age_w - 34.0), fg_m);
		a->draw_text(pass, output, age, draw_x + cw - 20.0 - age_w, cy + 5.5, 0.95,
				age_w + 4.0, fg_m);
		a->draw_text(pass, output, "×", draw_x + cw - 14.0, cy + 4.5, 1.15, 14.0, fg_m);

		/* Summary line */
		a->draw_text_bold(pass, output, it->summary, draw_x + 10.0, cy + 18.5, 1.05,
				cw - 16.0, fg_p);

		/* Optional body preview */
		if (it->body[0]) {
			a->draw_text(pass, output, it->body, draw_x + 10.0, cy + 31.0, 0.92,
					cw - 16.0, fg_m);
		}
	}
	il_render_pop_clip(&clip_store, prev_clip);

	if (st->count > NOTIF_VISIBLE) {
		char more[32];
		snprintf(more, sizeof(more), "+%zu more", st->count - NOTIF_VISIBLE);
		double mw = a->measure_text(more, 0.92);
		a->draw_text(pass, output, more, x + (w - mw) * 0.5, y + h - 15.0, 0.92, w - 20.0, th->fg_muted);
	}
}

static bool notif_handle_tap_local(struct il_notif_state *st,
		double lx, double ly, double w, double h)
{
	double hdr_h, cx, cw, cy0, ch, cgap;
	notif_layout(0.0, 0.0, w, h, &hdr_h, &cx, &cw, &cy0, &ch, &cgap);

	/* Header taps */
	if (ly <= hdr_h + 2.0) {
		if (st->count > 0 && lx >= w - 58.0) {
			notif_clear_all(st);
			return true;
		}
		/* Tap header left/badge marks all notifications as read */
		for (size_t i = 0; i < st->count; i++) {
			st->items[i].unread = false;
		}
		notif_damage(st);
		return true;
	}

	/* Card taps: check [x] dismiss button on right edge, or mark that card read */
	size_t show = (st->count < NOTIF_VISIBLE) ? st->count : NOTIF_VISIBLE;
	for (size_t i = 0; i < show; i++) {
		double cy = cy0 + (double)i * (ch + cgap);
		if (ly >= cy && ly <= cy + ch) {
			if (lx >= cx + cw - 24.0) {
				notif_remove_at(st, i, 2);
			} else {
				st->items[i].unread = false;
			}
			notif_damage(st);
			return true;
		}
	}
	return true;
}

static bool notif_on_drag(struct il_server *server, void *user_data,
		double lx, double ly, double w, double h, bool final_commit)
{
	(void)server;
	struct il_notif_state *st = user_data;
	if (!st) return false;

	if (!st->dragging) {
		if (final_commit) return false;
		double hdr_h, cx, cw, cy0, ch, cgap;
		notif_layout(0.0, 0.0, w, h, &hdr_h, &cx, &cw, &cy0, &ch, &cgap);
		int hit = -1;
		size_t show = (st->count < NOTIF_VISIBLE) ? st->count : NOTIF_VISIBLE;
		for (size_t i = 0; i < show; i++) {
			double cy = cy0 + (double)i * (ch + cgap);
			if (ly >= cy && ly <= cy + ch) {
				hit = (int)i;
				break;
			}
		}
		st->dragging = true;
		st->drag_card = hit;
		st->drag_start_x = lx;
		st->drag_start_y = ly;
		st->drag_dx = 0.0;
		return true;
	}

	st->drag_dx = lx - st->drag_start_x;
	if (final_commit) {
		double dx = st->drag_dx;
		int card = st->drag_card;
		st->dragging = false;
		st->drag_card = -1;
		st->drag_dx = 0.0;

		if (card >= 0 && (size_t)card < st->count && fabs(dx) >= NOTIF_SWIPE_PX) {
			notif_remove_at(st, (size_t)card, 2);
			notif_damage(st);
			return true;
		}
		if (fabs(dx) < 10.0) {
			notif_handle_tap_local(st, st->drag_start_x, st->drag_start_y, w, h);
		} else {
			notif_damage(st);
		}
		return true;
	}

	if (st->drag_card >= 0) {
		notif_damage(st);
	}
	return true;
}

static const struct il_widget_desc g_notif_desc = {
	.api_version = IL_WIDGET_API_VERSION,
	.id = "notifications",
	.name = "Notifications",
	.default_enabled = true,
	.default_w = (double)IL_NOTIF_DEFAULT_W,
	.default_h = (double)IL_NOTIF_DEFAULT_H,
	.default_x = -16.0,
	.default_y = 424.0,
	.init = notif_init,
	.fini = notif_fini,
	.measure = NULL,
	.render = notif_render,
	.on_tap = NULL,
	.on_drag = notif_on_drag,
};

const struct il_widget_desc *il_notif_widget_desc(void)
{
	return &g_notif_desc;
}
