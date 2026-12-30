/*
 * Built-in Year / Month / Week / Day Progress widget for Infiniland.
 *
 * Interactive theme-aware progress card with a distinct living visualization
 * for each timescale:
 *  - YEAR:  53x7 dot matrix of every day in the year with pulsing "today" dot
 *  - MONTH: weekday-aligned mini calendar grid
 *  - WEEK:  7 day capsules (M T W T F S S) with live intra-day fill on today
 *  - DAY:   24-hour solar arc skyline pulsing on the current hour
 *
 * Extra touches:
 *  - Tap percentage number to flip between elapsed % and remaining % left
 *  - Tap a D/W/M/Y mini-tab (or card body) to switch modes with a sparkle burst
 *  - Contextual captions & automatic milestone celebrations (New Year's Eve,
 *    Leap Day, Halfway, Equinoxes/Solstices, Weekend mode, Golden hour, etc.)
 *  - Mode & display preference persist atomically to ~/.config/infiniland/progress.conf
 */

#include "infiniland/progress_widget.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/widgets.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>

#define PROG_MAX_SPARKS 18
#define PROG_FAST_MS     55
#define PROG_PULSE_MS   450
#define PROG_IDLE_MS  15000

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum il_progress_mode {
	PROG_DAY = 0,
	PROG_WEEK = 1,
	PROG_MONTH = 2,
	PROG_YEAR = 3,
	PROG_MODE_COUNT = 4,
};

struct prog_spark {
	float x, y;
	float vx, vy;
	float life, max_life;
	float size;
	uint8_t color_idx;
	bool active;
};

struct il_progress_state {
	struct il_server *server;
	enum il_progress_mode mode;
	bool show_remaining;
	char conf_path[580];
	struct wl_event_source *timer;
	int last_min_key;
	double anim_t;
	double last_mono;
	double milestone_acc;
	uint32_t rng;
	struct prog_spark sparks[PROG_MAX_SPARKS];
};

static double prog_mono_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t prog_rand(struct il_progress_state *st)
{
	uint32_t x = st->rng;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	st->rng = x ? x : 0x6D2B79F5u;
	return st->rng;
}

static float prog_frand(struct il_progress_state *st)
{
	return (float)(prog_rand(st) & 0xFFFFu) / 65535.0f;
}

static bool is_leap_year(int year)
{
	return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

static int days_in_month(int year, int mon0)
{
	static const int k_dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	if (mon0 < 0 || mon0 > 11) return 30;
	if (mon0 == 1 && is_leap_year(year)) return 29;
	return k_dim[mon0];
}

static const char *month_name(int mon0)
{
	static const char *const k_names[12] = {
		"January", "February", "March", "April", "May", "June",
		"July", "August", "September", "October", "November", "December",
	};
	return (mon0 >= 0 && mon0 < 12) ? k_names[mon0] : "Month";
}

static int iso_week_number(const struct tm *tm)
{
	int wday_mon = (tm->tm_wday + 6) % 7;
	int thu_doy = tm->tm_yday - wday_mon + 3;
	int year = tm->tm_year + 1900;
	if (thu_doy < 0) {
		thu_doy += is_leap_year(year - 1) ? 366 : 365;
	} else {
		int cur_days = is_leap_year(year) ? 366 : 365;
		if (thu_doy >= cur_days) thu_doy -= cur_days;
	}
	return (thu_doy / 7) + 1;
}

static double clamp01(double v)
{
	if (v < 0.0) return 0.0;
	if (v > 1.0) return 1.0;
	return v;
}

static bool is_festive_day(const struct tm *tm)
{
	int m = tm->tm_mon + 1;
	int d = tm->tm_mday;
	return (m == 12 && d == 31) || (m == 1 && d == 1) ||
	       (m == 2 && d == 29) || (m == 7 && d == 2);
}

static void compute_metrics(const struct tm *tm,
		double frac[PROG_MODE_COUNT],
		char titles[PROG_MODE_COUNT][32],
		char subs[PROG_MODE_COUNT][48])
{
	int year = tm->tm_year + 1900;
	int mon = tm->tm_mon + 1;
	int mday = tm->tm_mday;
	int total_days = is_leap_year(year) ? 366 : 365;
	int day_sec = tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
	double day_frac = (double)day_sec / 86400.0;

	/* Day */
	frac[PROG_DAY] = clamp01(day_frac);
	int left_sec = 86400 - day_sec;
	int left_h = left_sec / 3600;
	int left_m = (left_sec % 3600) / 60;
	const char *vibe = "Night owl";
	if (tm->tm_hour >= 5 && tm->tm_hour < 8) vibe = "Early bird";
	else if (tm->tm_hour >= 8 && tm->tm_hour < 12) vibe = "Morning brew";
	else if (tm->tm_hour >= 12 && tm->tm_hour < 17) vibe = "Midday flow";
	else if (tm->tm_hour >= 17 && tm->tm_hour < 20) vibe = "Golden hour";
	else if (tm->tm_hour >= 20 && tm->tm_hour < 23) vibe = "Cozy evening";
	snprintf(titles[PROG_DAY], sizeof(titles[PROG_DAY]), "Today");
	snprintf(subs[PROG_DAY], sizeof(subs[PROG_DAY]), "%s · %dh %02dm left", vibe, left_h, left_m);

	/* Week (Monday 00:00 -> Sunday 24:00) */
	int wday_mon = (tm->tm_wday + 6) % 7;
	frac[PROG_WEEK] = clamp01(((double)wday_mon + day_frac) / 7.0);
	int wk_num = iso_week_number(tm);
	const char *wvibe = "Fresh week";
	if (wday_mon == 1) wvibe = "Momentum day";
	else if (wday_mon == 2) wvibe = "Hump day!";
	else if (wday_mon == 3) wvibe = "Almost there";
	else if (wday_mon == 4) wvibe = "TGIF!";
	else if (wday_mon >= 5) wvibe = "Weekend mode";
	snprintf(titles[PROG_WEEK], sizeof(titles[PROG_WEEK]), "Week %d", wk_num);
	snprintf(subs[PROG_WEEK], sizeof(subs[PROG_WEEK]), "%s · Day %d/7", wvibe, wday_mon + 1);

	/* Month */
	int dim = days_in_month(year, tm->tm_mon);
	frac[PROG_MONTH] = clamp01(((double)(mday - 1) + day_frac) / (double)dim);
	int mo_left = dim - mday;
	snprintf(titles[PROG_MONTH], sizeof(titles[PROG_MONTH]), "%s", month_name(tm->tm_mon));
	if (mday == 1) {
		snprintf(subs[PROG_MONTH], sizeof(subs[PROG_MONTH]), "Fresh month! · %dd left", mo_left);
	} else if (mo_left == 0) {
		snprintf(subs[PROG_MONTH], sizeof(subs[PROG_MONTH]), "Final day of %s!", month_name(tm->tm_mon));
	} else if (mday == dim / 2) {
		snprintf(subs[PROG_MONTH], sizeof(subs[PROG_MONTH]), "Halfway through · %dd left", mo_left);
	} else {
		snprintf(subs[PROG_MONTH], sizeof(subs[PROG_MONTH]), "Day %d of %d · %dd left", mday, dim, mo_left);
	}

	/* Year */
	frac[PROG_YEAR] = clamp01(((double)tm->tm_yday + day_frac) / (double)total_days);
	int yr_left = total_days - (tm->tm_yday + 1);
	snprintf(titles[PROG_YEAR], sizeof(titles[PROG_YEAR]), "%d", year);
	if (mon == 12 && mday == 31) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "New Year's Eve! · %dh left", left_h);
	} else if (mon == 1 && mday == 1) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Happy New Year! · %dd ahead", yr_left);
	} else if (mon == 2 && mday == 29) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Bonus Leap Day! · %dd left", yr_left);
	} else if (yr_left == 100) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "100 days to go!");
	} else if (tm->tm_yday + 1 == total_days / 2) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Halfway through %d!", year);
	} else if (mon == 3 && mday == 20) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Spring equinox · %dd left", yr_left);
	} else if (mon == 6 && mday == 21) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Summer solstice · %dd left", yr_left);
	} else if (mon == 9 && mday == 22) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Autumn equinox · %dd left", yr_left);
	} else if (mon == 12 && mday == 21) {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Winter solstice · %dd left", yr_left);
	} else {
		snprintf(subs[PROG_YEAR], sizeof(subs[PROG_YEAR]), "Day %d of %d · %dd left",
				tm->tm_yday + 1, total_days, yr_left);
	}
}

static void prog_spawn_burst(struct il_progress_state *st, float ox, float oy, int count)
{
	int spawned = 0;
	for (int i = 0; i < PROG_MAX_SPARKS && spawned < count; i++) {
		if (!st->sparks[i].active) {
			float ang = -0.25f - prog_frand(st) * 2.65f; /* Fan upward */
			float spd = 28.0f + prog_frand(st) * 44.0f;
			st->sparks[i].active = true;
			st->sparks[i].x = ox + (prog_frand(st) - 0.5f) * 18.0f;
			st->sparks[i].y = oy + (prog_frand(st) - 0.5f) * 6.0f;
			st->sparks[i].vx = cosf(ang) * spd;
			st->sparks[i].vy = sinf(ang) * spd;
			st->sparks[i].life = 0.0f;
			st->sparks[i].max_life = 0.55f + prog_frand(st) * 0.45f;
			st->sparks[i].size = 2.0f + prog_frand(st) * 2.0f;
			st->sparks[i].color_idx = (uint8_t)(spawned % 4);
			spawned++;
		}
	}
}

static bool prog_has_sparks(const struct il_progress_state *st)
{
	for (int i = 0; i < PROG_MAX_SPARKS; i++) {
		if (st->sparks[i].active) return true;
	}
	return false;
}

static void prog_load_conf(struct il_progress_state *st)
{
	if (!st->conf_path[0]) return;
	FILE *fp = fopen(st->conf_path, "r");
	if (!fp) return;
	char line[128];
	while (fgets(line, sizeof(line), fp)) {
		char *s = line;
		while (*s && isspace((unsigned char)*s)) s++;
		if (strncmp(s, "mode=", 5) == 0) {
			char *v = s + 5;
			size_t n = strlen(v);
			while (n > 0 && isspace((unsigned char)v[n - 1])) v[--n] = '\0';
			if (strcmp(v, "day") == 0) st->mode = PROG_DAY;
			else if (strcmp(v, "week") == 0) st->mode = PROG_WEEK;
			else if (strcmp(v, "month") == 0) st->mode = PROG_MONTH;
			else if (strcmp(v, "year") == 0) st->mode = PROG_YEAR;
		} else if (strncmp(s, "remaining=", 10) == 0) {
			st->show_remaining = (atoi(s + 10) != 0);
		}
	}
	fclose(fp);
}

static void prog_save_conf(const struct il_progress_state *st)
{
	if (!st->conf_path[0]) return;
	static const char *const k_modes[PROG_MODE_COUNT] = { "day", "week", "month", "year" };
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", st->conf_path);
	FILE *fp = fopen(tmp, "w");
	if (!fp) return;
	fprintf(fp, "# Infiniland Year Progress widget\nmode=%s\nremaining=%d\n",
			k_modes[st->mode], st->show_remaining ? 1 : 0);
	if (fclose(fp) == 0) {
		if (rename(tmp, st->conf_path) != 0) unlink(tmp);
	} else {
		unlink(tmp);
	}
}

static void prog_damage(struct il_progress_state *st)
{
	struct il_server *server = st->server;
	if (!server || !il_server_hud_visible(server)) return;
	struct il_widgets *ws = &server->widgets;
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && strcmp(ws->slots[i].desc->id, "year_progress") == 0) {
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

static void prog_arm_timer(struct il_progress_state *st, int ms)
{
	if (st->timer) wl_event_source_timer_update(st->timer, ms);
}

static int prog_on_timer(void *data)
{
	struct il_progress_state *st = data;
	struct il_server *server = st->server;
	if (!server) return 0;

	bool visible = il_widgets_is_enabled(&server->widgets, "year_progress") &&
	               il_server_hud_visible(server) &&
	               !server->lockscreen.locked;
	if (!visible) {
		st->last_mono = 0.0;
		prog_arm_timer(st, PROG_IDLE_MS);
		return 0;
	}

	double now_m = prog_mono_sec();
	double dt = (st->last_mono > 0.0) ? (now_m - st->last_mono) : 0.055;
	if (dt < 0.0) dt = 0.0;
	if (dt > 0.5) dt = 0.5;
	st->last_mono = now_m;
	st->anim_t += dt;

	/* Update active micro-confetti sparkles */
	for (int i = 0; i < PROG_MAX_SPARKS; i++) {
		struct prog_spark *sp = &st->sparks[i];
		if (!sp->active) continue;
		sp->life += (float)dt;
		sp->x += sp->vx * (float)dt;
		sp->y += sp->vy * (float)dt;
		sp->vy += 88.0f * (float)dt; /* gentle gravity */
		if (sp->life >= sp->max_life) sp->active = false;
	}

	/* Gentle occasional shimmer burst on festive milestone days (e.g. New Year's Eve!) */
	time_t now = time(NULL);
	struct tm lt;
	if (localtime_r(&now, &lt) && st->mode == PROG_YEAR && is_festive_day(&lt)) {
		st->milestone_acc += dt;
		if (st->milestone_acc >= 4.2) {
			st->milestone_acc = 0.0;
			prog_spawn_burst(st, 168.0f, 32.0f, 6);
		}
	}

	prog_damage(st);
	prog_arm_timer(st, prog_has_sparks(st) ? PROG_FAST_MS : PROG_PULSE_MS);
	return 0;
}

static void *progress_init(struct il_server *server)
{
	struct il_progress_state *st = calloc(1, sizeof(*st));
	if (!st) return NULL;
	st->server = server;
	st->mode = PROG_YEAR;
	st->last_min_key = -1;
	st->rng = (uint32_t)(prog_mono_sec() * 1000.0) ^ 0x51F72D31u;
	if (server->config.config_dir[0]) {
		snprintf(st->conf_path, sizeof(st->conf_path),
				"%s/progress.conf", server->config.config_dir);
		prog_load_conf(st);
	}
	st->timer = wl_event_loop_add_timer(server->wl_event_loop, prog_on_timer, st);
	prog_arm_timer(st, PROG_PULSE_MS);
	return st;
}

static void progress_fini(void *user_data)
{
	struct il_progress_state *st = user_data;
	if (!st) return;
	if (st->timer) {
		wl_event_source_remove(st->timer);
		st->timer = NULL;
	}
	free(st);
}

/* ---- Four distinct visual hero renderers inside (vx, vy, vw, vh) ---- */

static void draw_year_dots(const struct il_widget_api *a, const struct il_theme *th,
		struct wlr_render_pass *pass, struct il_output *out,
		const struct tm *tm, double vx, double vy, double vw, double vh, float pulse)
{
	int year = tm->tm_year + 1900;
	int total_days = is_leap_year(year) ? 366 : 365;
	int today = tm->tm_yday; /* 0..365 */

	/* 53 columns x 7 rows dot matrix showing every single day of the year */
	const int cols = 53;
	const int rows = 7;
	double gap_x = 1.05;
	double gap_y = 1.15;
	double cw = (vw - gap_x * (cols - 1)) / (double)cols;
	double ch = fmin(3.2, (vh - 8.0 - gap_y * (rows - 1)) / (double)rows);
	double grid_h = rows * ch + (rows - 1) * gap_y;
	double oy = vy + (vh - 6.0 - grid_h) * 0.5;
	double cr = fmin(cw, ch) * 0.42;

	struct il_color past_c = th->accent;
	struct il_color fut_c = { th->fg_muted.r, th->fg_muted.g, th->fg_muted.b,
		th->is_light ? 0.22f : 0.18f };

	for (int d = 0; d < total_days; d++) {
		int col = d / 7;
		int row = d % 7;
		if (col >= cols) break;
		double dx = vx + (double)col * (cw + gap_x);
		double dy = oy + (double)row * (ch + gap_y);
		if (d < today) {
			/* Subtle warm-to-accent progression across the year */
			struct il_color dc = past_c;
			dc.a = 0.62f + 0.38f * ((float)d / (float)total_days);
			a->draw_rounded_rect(pass, out, dx, dy, cw, ch, cr, dc);
		} else if (d == today) {
			struct il_color halo = { th->accent.r, th->accent.g, th->accent.b, 0.32f + 0.35f * pulse };
			a->draw_rounded_rect(pass, out, dx - 1.2, dy - 1.2, cw + 2.4, ch + 2.4, cr + 1.0, halo);
			a->draw_rounded_rect(pass, out, dx - 0.3, dy - 0.3, cw + 0.6, ch + 0.6, cr + 0.3, th->fg);
		} else {
			a->draw_rounded_rect(pass, out, dx, dy, cw, ch, cr, fut_c);
		}
	}

	/* Tiny month ticks underneath */
	double ty = oy + grid_h + 3.0;
	struct il_color tick_c = { th->fg_muted.r, th->fg_muted.g, th->fg_muted.b, 0.30f };
	int acc = 0;
	for (int m = 0; m < 12; m++) {
		int col = acc / 7;
		double tx = vx + (double)col * (cw + gap_x);
		a->draw_rect(pass, out, tx, ty, 1.0, 2.5, (m <= tm->tm_mon) ? th->accent : tick_c);
		acc += days_in_month(year, m);
	}
}

static void draw_month_grid(const struct il_widget_api *a, const struct il_theme *th,
		struct wlr_render_pass *pass, struct il_output *out,
		const struct tm *tm, double vx, double vy, double vw, double vh, float pulse)
{
	int year = tm->tm_year + 1900;
	int dim = days_in_month(year, tm->tm_mon);
	int wday_mon_today = (tm->tm_wday + 6) % 7;
	int first_wday = (wday_mon_today - ((tm->tm_mday - 1) % 7) + 7) % 7;
	int total_cells = first_wday + dim;
	int rows = (total_cells + 6) / 7;
	if (rows < 4) rows = 4;

	double gap_x = 4.0;
	double gap_y = 2.2;
	double cw = (vw - gap_x * 6.0) / 7.0;
	double ch = (vh - gap_y * (double)(rows - 1)) / (double)rows;
	if (ch > 6.5) ch = 6.5;
	double grid_h = (double)rows * ch + (double)(rows - 1) * gap_y;
	double oy = vy + (vh - grid_h) * 0.5;
	double cr = fmin(2.2, ch * 0.42);

	for (int d = 1; d <= dim; d++) {
		int idx = first_wday + (d - 1);
		int col = idx % 7;
		int row = idx / 7;
		double dx = vx + (double)col * (cw + gap_x);
		double dy = oy + (double)row * (ch + gap_y);
		bool weekend = (col >= 5);
		if (d < tm->tm_mday) {
			struct il_color c = weekend ? th->info : th->accent;
			c.a = weekend ? 0.72f : 0.90f;
			a->draw_rounded_rect(pass, out, dx, dy, cw, ch, cr, c);
		} else if (d == tm->tm_mday) {
			struct il_color halo = { th->accent.r, th->accent.g, th->accent.b, 0.35f + 0.35f * pulse };
			a->draw_rounded_rect(pass, out, dx - 1.0, dy - 1.0, cw + 2.0, ch + 2.0, cr + 1.0, halo);
			a->draw_rounded_rect(pass, out, dx, dy, cw, ch, cr, th->fg);
		} else {
			struct il_color c = th->surface_alt;
			if (weekend) c.a *= 0.72f;
			a->draw_rounded_rect(pass, out, dx, dy, cw, ch, cr, c);
		}
	}
}

static void draw_week_bars(const struct il_widget_api *a, const struct il_theme *th,
		struct wlr_render_pass *pass, struct il_output *out,
		const struct tm *tm, double vx, double vy, double vw, double vh, float pulse)
{
	static const char *const k_days[7] = { "M", "T", "W", "T", "F", "S", "S" };
	int today = (tm->tm_wday + 6) % 7;
	double day_frac = (double)(tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec) / 86400.0;

	double gap = 5.0;
	double cw = (vw - gap * 6.0) / 7.0;
	double bar_h = vh - 12.0;
	double cr = 4.0;

	for (int i = 0; i < 7; i++) {
		double dx = vx + (double)i * (cw + gap);
		bool weekend = (i >= 5);
		a->draw_rounded_rect(pass, out, dx, vy, cw, bar_h, cr, th->surface_alt);

		if (i < today) {
			struct il_color c = weekend ? th->info : th->accent;
			a->draw_rounded_rect(pass, out, dx, vy, cw, bar_h, cr, c);
		} else if (i == today) {
			double fh = fmax(5.0, bar_h * clamp01(day_frac));
			double fy = vy + bar_h - fh;
			struct il_color halo = { th->accent.r, th->accent.g, th->accent.b, 0.25f + 0.30f * pulse };
			a->draw_rounded_outline(pass, out, dx - 0.5, vy - 0.5, cw + 1.0, bar_h + 1.0, cr + 0.5, 1.0, halo);
			a->draw_rounded_rect(pass, out, dx, fy, cw, fh, cr, th->accent);
			a->draw_rounded_rect(pass, out, dx + 2.0, fy, cw - 4.0, 2.2, 1.1, th->fg);
		}

		double lw = a->measure_text_bold(k_days[i], 0.88);
		a->draw_text_bold(pass, out, k_days[i], dx + (cw - lw) * 0.5, vy + bar_h + 1.5, 0.88, cw,
				(i == today) ? th->accent : (weekend ? th->info : th->fg_muted));
	}
}

static void draw_day_skyline(const struct il_widget_api *a, const struct il_theme *th,
		struct wlr_render_pass *pass, struct il_output *out,
		const struct tm *tm, double vx, double vy, double vw, double vh, float pulse)
{
	/* 24 hourly bars shaped like a solar arc peaking at noon */
	int cur_h = tm->tm_hour;
	double cur_f = (double)(tm->tm_min * 60 + tm->tm_sec) / 3600.0;
	double gap = 2.0;
	double bw = (vw - gap * 23.0) / 24.0;
	double base_y = vy + vh - 3.0;
	double max_h = vh - 6.0;

	for (int h = 0; h < 24; h++) {
		double dx = vx + (double)h * (bw + gap);
		/* Smooth solar curve: higher during daytime, cozy low skyline at night */
		double arc = 0.26 + 0.74 * fmax(0.0, sin(((double)h - 4.5) * (M_PI / 15.0)));
		double bh = max_h * arc;
		double by = base_y - bh;
		double cr = fmin(2.2, bw * 0.45);

		if (h < cur_h) {
			struct il_color c = (h >= 17 && h <= 19) ? th->warn : th->accent;
			c.a = (h < 6 || h >= 21) ? 0.58f : 0.92f;
			a->draw_rounded_rect(pass, out, dx, by, bw, bh, cr, c);
		} else if (h == cur_h) {
			a->draw_rounded_rect(pass, out, dx, by, bw, bh, cr, th->surface_alt);
			double fh = fmax(3.0, bh * clamp01(cur_f));
			a->draw_rounded_rect(pass, out, dx, base_y - fh, bw, fh, cr, th->accent);
			struct il_color cap = { th->fg.r, th->fg.g, th->fg.b, 0.55f + 0.45f * pulse };
			a->draw_rounded_rect(pass, out, dx - 0.5, by - 1.5, bw + 1.0, 2.5, 1.2, cap);
		} else {
			struct il_color c = th->surface_alt;
			c.a *= (h < 6 || h >= 21) ? 0.65f : 1.0f;
			a->draw_rounded_rect(pass, out, dx, by, bw, bh, cr, c);
		}
	}
}

static void progress_render(struct il_widget_ctx *ctx, struct wlr_render_pass *pass,
		struct il_output *output, double x, double y, double w, double h)
{
	struct il_progress_state *st = ctx->user_data;
	if (!st) return;
	const struct il_theme *th = ctx->theme;
	const struct il_widget_api *a = ctx->api;

	time_t now = time(NULL);
	struct tm lt;
	if (!localtime_r(&now, &lt)) {
		memset(&lt, 0, sizeof(lt));
		lt.tm_mday = 1;
	}
	st->last_min_key = lt.tm_yday * 1440 + lt.tm_hour * 60 + lt.tm_min;

	double frac[PROG_MODE_COUNT];
	char titles[PROG_MODE_COUNT][32];
	char subs[PROG_MODE_COUNT][48];
	compute_metrics(&lt, frac, titles, subs);

	double pad = 12.0;
	double inner_w = w - pad * 2.0;
	a->draw_pill(pass, output, x, y, w, h);

	/* Top row: Title on left, interactive elapsed/remaining % on right */
	int m = (int)st->mode;
	double shown_pct = (st->show_remaining ? (1.0 - frac[m]) : frac[m]) * 100.0;
	char pct_buf[28];
	if (st->mode == PROG_DAY) {
		snprintf(pct_buf, sizeof(pct_buf), st->show_remaining ? "-%.2f%%" : "%.2f%%", shown_pct);
	} else {
		snprintf(pct_buf, sizeof(pct_buf), st->show_remaining ? "-%.1f%%" : "%.1f%%", shown_pct);
	}

	double pct_sz = 1.60;
	double pct_w = a->measure_text_bold(pct_buf, pct_sz);
	a->draw_text_bold(pass, output, titles[m],
			x + pad, y + 10.0, 1.55, fmax(24.0, inner_w - pct_w - 8.0), th->fg);
	a->draw_text_bold(pass, output, pct_buf,
			x + w - pad - pct_w, y + 9.5, pct_sz, pct_w + 4.0,
			st->show_remaining ? th->warn : th->accent);

	/* Subtitle: contextual vibe or milestone celebration */
	a->draw_text(pass, output, subs[m],
			x + pad, y + 29.0, 1.12, inner_w, th->fg_muted);

	/* Living hero visualization zone */
	float pulse = 0.5f + 0.5f * sinf((float)st->anim_t * 3.2f);
	double vx = x + pad;
	double vy = y + 46.0;
	double vh = h - 46.0 - 34.0;
	switch (st->mode) {
	case PROG_YEAR:
		draw_year_dots(a, th, pass, output, &lt, vx, vy, inner_w, vh, pulse);
		break;
	case PROG_MONTH:
		draw_month_grid(a, th, pass, output, &lt, vx, vy, inner_w, vh, pulse);
		break;
	case PROG_WEEK:
		draw_week_bars(a, th, pass, output, &lt, vx, vy, inner_w, vh, pulse);
		break;
	case PROG_DAY:
	default:
		draw_day_skyline(a, th, pass, output, &lt, vx, vy, inner_w, vh, pulse);
		break;
	}

	/* Bottom mini selector row: D | W | M | Y with micro progress bars */
	static const char *const k_short[PROG_MODE_COUNT] = { "D", "W", "M", "Y" };
	double gap = 6.0;
	double tab_w = (inner_w - gap * (PROG_MODE_COUNT - 1)) / (double)PROG_MODE_COUNT;
	double tab_y = y + h - 28.0;
	double tab_h = 20.0;
	for (int i = 0; i < PROG_MODE_COUNT; i++) {
		double tx = x + pad + (double)i * (tab_w + gap);
		bool active = (i == m);
		a->draw_rounded_rect(pass, output, tx, tab_y, tab_w, tab_h, 5.0,
				active ? th->accent_soft : th->surface_alt);
		if (active) {
			a->draw_rounded_outline(pass, output, tx, tab_y, tab_w, tab_h, 5.0,
					1.0, th->accent_border);
		}
		double lw = a->measure_text_bold(k_short[i], 1.05);
		a->draw_text_bold(pass, output, k_short[i],
				tx + (tab_w - lw) * 0.5, tab_y + 2.5, 1.05, tab_w - 4.0,
				active ? th->accent : th->fg_muted);

		double mb_x = tx + 5.0;
		double mb_w = tab_w - 10.0;
		double mb_y = tab_y + tab_h - 4.2;
		struct il_color mb_bg = { th->fg_muted.r, th->fg_muted.g, th->fg_muted.b, 0.22f };
		a->draw_rounded_rect(pass, output, mb_x, mb_y, mb_w, 2.2, 1.1, mb_bg);
		double mf_w = mb_w * frac[i];
		if (mf_w > 0.5) {
			a->draw_rounded_rect(pass, output, mb_x, mb_y, fmax(2.2, mf_w), 2.2, 1.1,
					active ? th->accent : th->fg_muted);
		}
	}

	/* Micro-confetti sparkle overlay on taps / festive milestones */
	const struct il_color palette[4] = { th->accent, th->warn, th->info, th->success };
	for (int i = 0; i < PROG_MAX_SPARKS; i++) {
		const struct prog_spark *sp = &st->sparks[i];
		if (!sp->active) continue;
		float alpha = 1.0f - (sp->life / sp->max_life);
		if (alpha <= 0.01f) continue;
		struct il_color c = palette[sp->color_idx & 3u];
		c.a = alpha;
		double s = (double)sp->size * (0.65 + 0.35 * (double)alpha);
		a->draw_rounded_rect(pass, output, x + sp->x - s * 0.5, y + sp->y - s * 0.5,
				s, s, s * 0.45, c);
	}
}

static bool progress_on_tap(struct il_server *server, void *user_data,
		double lx, double ly, double w, double h)
{
	(void)server;
	struct il_progress_state *st = user_data;
	if (!st) return true;

	/* Tap top-right percentage to flip elapsed <-> remaining % left */
	if (ly <= 32.0 && lx >= w * 0.52) {
		st->show_remaining = !st->show_remaining;
		prog_spawn_burst(st, (float)lx, (float)ly, 8);
		prog_save_conf(st);
		prog_arm_timer(st, PROG_FAST_MS);
		prog_damage(st);
		return true;
	}

	double pad = 12.0;
	double inner_w = w - pad * 2.0;
	double tab_y = h - 30.0;
	if (ly >= tab_y && inner_w > 0.0) {
		double gap = 6.0;
		double tab_w = (inner_w - gap * (PROG_MODE_COUNT - 1)) / (double)PROG_MODE_COUNT;
		for (int i = 0; i < PROG_MODE_COUNT; i++) {
			double tx = pad + (double)i * (tab_w + gap);
			if (lx >= tx - 2.0 && lx <= tx + tab_w + 2.0) {
				st->mode = (enum il_progress_mode)i;
				prog_spawn_burst(st, (float)(tx + tab_w * 0.5), (float)(tab_y + 4.0), 10);
				prog_save_conf(st);
				prog_arm_timer(st, PROG_FAST_MS);
				prog_damage(st);
				return true;
			}
		}
	}

	/* Tap elsewhere on the card cycles D -> W -> M -> Y with a tiny celebration burst */
	st->mode = (enum il_progress_mode)(((int)st->mode + 1) % PROG_MODE_COUNT);
	prog_spawn_burst(st, (float)lx, (float)ly, 10);
	prog_save_conf(st);
	prog_arm_timer(st, PROG_FAST_MS);
	prog_damage(st);
	return true;
}

static const struct il_widget_desc g_progress_desc = {
	.api_version = IL_WIDGET_API_VERSION,
	.id = "year_progress",
	.name = "Year Progress",
	.default_enabled = true,
	.default_w = (double)IL_PROGRESS_DEFAULT_W,
	.default_h = (double)IL_PROGRESS_DEFAULT_H,
	.default_x = 16.0,
	.default_y = 308.0,
	.init = progress_init,
	.fini = progress_fini,
	.measure = NULL,
	.render = progress_render,
	.on_tap = progress_on_tap,
	.on_drag = NULL,
};

const struct il_widget_desc *il_progress_widget_desc(void)
{
	return &g_progress_desc;
}
