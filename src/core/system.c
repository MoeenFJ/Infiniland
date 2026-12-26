#include "infiniland/system.h"
#include "infiniland/canvas.h"
#include "infiniland/config.h"
#include "infiniland/lockscreen.h"
#include "infiniland/output.h"
#include "infiniland/persistence.h"
#include "infiniland/sensors.h"
#include "infiniland/server.h"
#include "infiniland/util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define SYSTEM_POLL_MS 1000
#define BATTERY_POLL_DIV 3

static bool read_sysfs_str(const char *dir, const char *file, char *buf, size_t sz)
{
	char path[600];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	FILE *fp = fopen(path, "r");
	if (!fp) {
		return false;
	}
	bool ok = fgets(buf, (int)sz, fp) != NULL;
	fclose(fp);
	if (ok) {
		size_t n = strlen(buf);
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
			buf[--n] = '\0';
		}
	}
	return ok;
}

static void find_battery_dir(struct il_battery_state *bat)
{
	DIR *dir = opendir("/sys/class/power_supply");
	if (!dir) {
		return;
	}
	struct dirent *ent;
	char candidate[512];
	char type[64];
	while ((ent = readdir(dir)) != NULL) {
		if (ent->d_name[0] == '.') {
			continue;
		}
		snprintf(candidate, sizeof(candidate), "/sys/class/power_supply/%.240s", ent->d_name);
		if (read_sysfs_str(candidate, "type", type, sizeof(type)) &&
		    strcmp(type, "Battery") == 0) {
			snprintf(bat->sysfs_dir, sizeof(bat->sysfs_dir), "%s", candidate);
			bat->available = true;
			break;
		}
	}
	closedir(dir);
}

static bool poll_battery(struct il_system *sys)
{
	struct il_battery_state *bat = &sys->battery;
	if (!bat->available) {
		find_battery_dir(bat);
	}
	if (!bat->available) {
		return false;
	}

	char buf[64];
	int prev_cap = bat->capacity;
	bool prev_chg = bat->charging;
	bool prev_pwr_avail = bat->power_available;
	double prev_watts = bat->power_watts;

	if (read_sysfs_str(bat->sysfs_dir, "capacity", buf, sizeof(buf))) {
		int cap = atoi(buf);
		if (cap < 0) cap = 0;
		if (cap > 100) cap = 100;
		bat->capacity = cap;
	}
	bool status_discharging = false;
	bool status_charging = false;
	if (read_sysfs_str(bat->sysfs_dir, "status", buf, sizeof(buf))) {
		status_charging = (strcmp(buf, "Charging") == 0);
		status_discharging = (strcmp(buf, "Discharging") == 0);
		bat->charging = (status_charging || strcmp(buf, "Full") == 0);
	}

	double abs_w = 0.0;
	bool got_pwr = false;
	if (read_sysfs_str(bat->sysfs_dir, "power_now", buf, sizeof(buf))) {
		long long uw = atoll(buf);
		abs_w = fabs((double)uw) * 1e-6;
		got_pwr = true;
	} else {
		char cbuf[64], vbuf[64];
		if (read_sysfs_str(bat->sysfs_dir, "current_now", cbuf, sizeof(cbuf)) &&
		    read_sysfs_str(bat->sysfs_dir, "voltage_now", vbuf, sizeof(vbuf))) {
			long long ua = atoll(cbuf);
			long long uv = atoll(vbuf);
			abs_w = fabs((double)ua * 1e-6) * fabs((double)uv * 1e-6);
			got_pwr = (uv > 0);
		}
	}
	if (got_pwr) {
		bat->power_available = true;
		if (status_discharging) {
			bat->power_watts = -abs_w;
		} else if (status_charging) {
			bat->power_watts = abs_w;
		} else {
			bat->power_watts = 0.0;
		}
	}

	return (bat->capacity != prev_cap || bat->charging != prev_chg ||
	        bat->power_available != prev_pwr_avail ||
	        fabs(bat->power_watts - prev_watts) >= 0.05);
}

static bool apply_pen_kv(struct il_pen_state *pen, const char *kv)
{
	if (strncmp(kv, "POWER_SUPPLY_PRESENT=", 21) == 0) {
		bool v = (atoi(kv + 21) != 0);
		bool ch = (pen->present != v);
		pen->present = v;
		return ch;
	}
	if (strncmp(kv, "POWER_SUPPLY_ONLINE=", 20) == 0) {
		bool v = (atoi(kv + 20) != 0);
		bool ch = (pen->charging != v);
		pen->charging = v;
		return ch;
	}
	if (strncmp(kv, "POWER_SUPPLY_CAPACITY=", 22) == 0) {
		int cap = il_clampi(atoi(kv + 22), 0, 100);
		bool ch = (pen->capacity != cap);
		pen->capacity = cap;
		return ch;
	}
	if (strncmp(kv, "POWER_SUPPLY_VOLTAGE_NOW=", 25) == 0) {
		pen->voltage_uv = atoi(kv + 25);
	} else if (strncmp(kv, "POWER_SUPPLY_CURRENT_NOW=", 25) == 0) {
		pen->current_ua = atoi(kv + 25);
	} else if (strncmp(kv, "POWER_SUPPLY_TEMP=", 18) == 0) {
		pen->temp_decideg = atoi(kv + 18);
	}
	return false;
}

static bool poll_pen(struct il_system *sys)
{
	struct il_pen_state *pen = &sys->pen;
	FILE *fp = fopen("/sys/class/power_supply/fuda/uevent", "r");
	if (!fp) {
		return false;
	}
	bool was_avail = pen->available;
	pen->available = true;
	bool changed = !was_avail;
	char line[160];
	while (fgets(line, sizeof(line), fp)) {
		size_t n = strlen(line);
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
			line[--n] = '\0';
		}
		if (apply_pen_kv(pen, line)) {
			changed = true;
		}
	}
	fclose(fp);
	return changed;
}

static int on_uevent_fd(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_system *sys = data;
	char buf[4096];
	bool any_changed = false;

	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
		if (n <= 0) {
			break;
		}
		buf[n] = '\0';

		/* Parse NUL-separated kernel uevent properties for power_supply/fuda */
		bool is_change = false;
		bool is_power_supply = false;
		bool is_fuda = false;
		size_t pos = 0;
		while (pos < (size_t)n) {
			const char *kv = buf + pos;
			if (strcmp(kv, "ACTION=change") == 0) is_change = true;
			else if (strcmp(kv, "SUBSYSTEM=power_supply") == 0) is_power_supply = true;
			else if (strcmp(kv, "POWER_SUPPLY_NAME=fuda") == 0) is_fuda = true;
			else if (strncmp(kv, "DEVPATH=", 8) == 0) {
				size_t kl = strlen(kv);
				if (kl >= 18 && strcmp(kv + kl - 18, "/power_supply/fuda") == 0) {
					is_fuda = true;
				}
			}
			pos += strlen(kv) + 1;
		}
		if (!is_change || !is_power_supply || !is_fuda) {
			continue;
		}

		sys->pen.available = true;
		pos = 0;
		while (pos < (size_t)n) {
			const char *kv = buf + pos;
			if (apply_pen_kv(&sys->pen, kv)) {
				any_changed = true;
			}
			pos += strlen(kv) + 1;
		}
	}
	if (any_changed && sys->server && il_server_hud_visible(sys->server)) {
		il_outputs_damage_all(sys->server);
	}
	return 0;
}

static bool poll_cpu_ram(struct il_system *sys)
{
	struct il_system_stats *st = &sys->stats;
	int prev_cpu = st->cpu_percent;
	int prev_ram = st->ram_percent;
	unsigned int prev_used_mb = st->ram_used_mb;

	FILE *fp = fopen("/proc/stat", "r");
	if (fp) {
		char line[256];
		if (fgets(line, sizeof(line), fp)) {
			unsigned long long v[8] = {0};
			int n = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
					&v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
			if (n >= 4) {
				uint64_t idle = v[3] + v[4];
				uint64_t total = 0;
				for (int i = 0; i < n; i++) {
					total += v[i];
				}
				if (st->cpu_primed && total > st->prev_cpu_total) {
					uint64_t dt = total - st->prev_cpu_total;
					uint64_t di = (idle >= st->prev_cpu_idle) ? (idle - st->prev_cpu_idle) : 0;
					uint64_t busy = (dt > di) ? (dt - di) : 0;
					int pct = (int)llround(100.0 * (double)busy / (double)dt);
					if (pct < 0) pct = 0;
					if (pct > 100) pct = 100;
					st->cpu_percent = pct;
				}
				st->prev_cpu_total = total;
				st->prev_cpu_idle = idle;
				st->cpu_primed = true;
			}
		}
		fclose(fp);
	}

	fp = fopen("/proc/meminfo", "r");
	if (fp) {
		char line[256];
		unsigned long long mem_total = 0;
		unsigned long long mem_avail = 0;
		bool got_total = false, got_avail = false;
		while (fgets(line, sizeof(line), fp)) {
			unsigned long long val = 0;
			if (!got_total && sscanf(line, "MemTotal: %llu kB", &val) == 1) {
				mem_total = val;
				got_total = true;
			} else if (!got_avail && sscanf(line, "MemAvailable: %llu kB", &val) == 1) {
				mem_avail = val;
				got_avail = true;
			}
			if (got_total && got_avail) {
				break;
			}
		}
		fclose(fp);
		if (got_total && mem_total > 0) {
			unsigned long long used = (mem_total > mem_avail) ? (mem_total - mem_avail) : 0;
			int pct = (int)((used * 100ULL) / mem_total);
			if (pct < 0) pct = 0;
			if (pct > 100) pct = 100;
			st->ram_available = true;
			st->ram_percent = pct;
			st->ram_used_mb = (unsigned int)(used / 1024ULL);
			st->ram_total_mb = (unsigned int)(mem_total / 1024ULL);
		}
	}

	return (st->cpu_percent != prev_cpu ||
	        st->ram_percent != prev_ram ||
	        st->ram_used_mb != prev_used_mb);
}

static bool poll_clock(struct il_system *sys)
{
	time_t now = time(NULL);
	struct tm tm_now;
	if (!localtime_r(&now, &tm_now)) {
		return false;
	}
	char buf[48];
	if (strftime(buf, sizeof(buf), "%a %b %d, %Y  %H:%M:%S", &tm_now) == 0) {
		return false;
	}
	if (strcmp(sys->stats.clock_text, buf) != 0) {
		snprintf(sys->stats.clock_text, sizeof(sys->stats.clock_text), "%s", buf);
		return true;
	}
	return false;
}

static bool poll_backlight(struct il_system *sys)
{
	struct il_backlight_state *bl = &sys->backlight;
	if (!bl->available) {
		DIR *dir = opendir("/sys/class/backlight");
		if (!dir) {
			return false;
		}
		struct dirent *ent;
		while ((ent = readdir(dir)) != NULL) {
			if (ent->d_name[0] == '.') {
				continue;
			}
			char cand[512];
			char max_buf[32];
			snprintf(cand, sizeof(cand), "/sys/class/backlight/%.240s", ent->d_name);
			if (read_sysfs_str(cand, "max_brightness", max_buf, sizeof(max_buf))) {
				int max_v = atoi(max_buf);
				if (max_v > 0) {
					bl->available = true;
					snprintf(bl->dev_name, sizeof(bl->dev_name), "%.63s", ent->d_name);
					snprintf(bl->sysfs_dir, sizeof(bl->sysfs_dir), "%s", cand);
					bl->max_brightness = max_v;
					break;
				}
			}
		}
		closedir(dir);
	}
	if (!bl->available || bl->max_brightness <= 0) {
		return false;
	}

	char buf[32];
	int prev_pct = bl->percent;
	if (read_sysfs_str(bl->sysfs_dir, "brightness", buf, sizeof(buf))) {
		int cur = atoi(buf);
		if (cur < 0) cur = 0;
		if (cur > bl->max_brightness) cur = bl->max_brightness;
		bl->brightness = cur;
		bl->percent = (int)llround(100.0 * (double)cur / (double)bl->max_brightness);
	}
	return bl->percent != prev_pct;
}

static bool poll_audio(struct il_system *sys)
{
	struct il_audio_state *au = &sys->audio;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double since_cmd = (double)(now.tv_sec - au->last_cmd_at.tv_sec) +
	                   (double)(now.tv_nsec - au->last_cmd_at.tv_nsec) * 1e-9;
	if (au->last_cmd_at.tv_sec != 0 && since_cmd >= 0.0 && since_cmd < 1.2) {
		return false;
	}

	FILE *fp = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r");
	if (!fp) {
		return false;
	}
	char line[160] = {0};
	bool ok = fgets(line, sizeof(line), fp) != NULL;
	int status = pclose(fp);
	if (!ok || status != 0) {
		return false;
	}

	double vol = 0.0;
	if (sscanf(line, "Volume: %lf", &vol) == 1) {
		int pct = (int)llround(vol * 100.0);
		if (pct < 0) pct = 0;
		if (pct > 100) pct = 100;
		bool muted = (strstr(line, "[MUTED]") != NULL);
		bool changed = (!au->available || au->percent != pct || au->muted != muted);
		au->available = true;
		au->percent = pct;
		au->muted = muted;
		return changed;
	}
	return false;
}

static int64_t sys_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_all_outputs_enabled(struct il_server *server, bool enabled);

static void release_idle_inhibit(struct il_system *sys)
{
	if (sys->idle_inhibit_fd >= 0) {
		close(sys->idle_inhibit_fd);
		sys->idle_inhibit_fd = -1;
	}
}

static void acquire_idle_inhibit(struct il_system *sys)
{
	if (!sys->bus || sys->idle_inhibit_fd >= 0) {
		return;
	}
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = sd_bus_call_method(sys->bus,
			"org.freedesktop.login1",
			"/org/freedesktop/login1",
			"org.freedesktop.login1.Manager",
			"Inhibit",
			&err, &reply,
			"ssss",
			"idle:sleep",
			"Infiniland",
			"Caffeine mode active",
			"block");
	if (r >= 0) {
		int fd = -1;
		if (sd_bus_message_read(reply, "h", &fd) >= 0 && fd >= 0) {
			sys->idle_inhibit_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
		}
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
}

bool il_system_caffeine_active(const struct il_system *sys)
{
	if (!sys || sys->caffeine_mode <= 0) {
		return false;
	}
	if (sys->caffeine_mode == 1) {
		return true;
	}
	return sys_now_ms() < sys->caffeine_until_ms;
}

void il_system_set_caffeine(struct il_server *server, int mode)
{
	struct il_system *sys = &server->system;
	if (mode < 0) mode = 0;
	if (mode > 4) mode = 4;
	sys->caffeine_mode = mode;
	server->config.caffeine_mode = mode;
	int64_t now = sys_now_ms();
	if (mode == 2) sys->caffeine_until_ms = now + 30LL * 60 * 1000;
	else if (mode == 3) sys->caffeine_until_ms = now + 60LL * 60 * 1000;
	else if (mode == 4) sys->caffeine_until_ms = now + 120LL * 60 * 1000;
	else sys->caffeine_until_ms = 0;

	if (mode > 0) {
		acquire_idle_inhibit(sys);
		il_system_notify_activity(server, false);
	} else {
		release_idle_inhibit(sys);
		sys->last_activity_ms = now;
	}
	il_outputs_damage_all(server);
}

void il_system_cycle_caffeine(struct il_server *server)
{
	int next = (server->system.caffeine_mode + 1) % 5; /* Off -> On -> 30m -> 1h -> 2h -> Off */
	il_system_set_caffeine(server, next);
	il_system_show_osd(server, 3);
}

bool il_system_notify_activity(struct il_server *server, bool can_swallow)
{
	struct il_system *sys = &server->system;
	sys->last_activity_ms = sys_now_ms();

	if (sys->screen_dimmed) {
		sys->screen_dimmed = false;
		if (sys->saved_brightness_pct > 0) {
			il_system_set_brightness(server, sys->saved_brightness_pct);
			sys->saved_brightness_pct = 0;
		}
	}
	if (sys->screen_blanked) {
		sys->screen_blanked = false;
		sys->blanked_at_ms = 0;
		set_all_outputs_enabled(server, true);
		poll_battery(sys);
		poll_backlight(sys);
		il_outputs_damage_all(server);
		return can_swallow;
	}
	return false;
}

static void tick_idle_power(struct il_system *sys)
{
	struct il_server *server = sys->server;
	if (!server || sys->suspended) {
		return;
	}
	int64_t now = sys_now_ms();

	/* Expire timed Caffeine mode automatically */
	if (sys->caffeine_mode >= 2 && now >= sys->caffeine_until_ms) {
		il_system_set_caffeine(server, 0);
	}
	bool client_inhibit = il_server_has_active_idle_inhibitor(server);
	bool want_inhibit = il_system_caffeine_active(sys) || client_inhibit;
	if (want_inhibit) {
		acquire_idle_inhibit(sys);
		if (sys->screen_dimmed) {
			sys->screen_dimmed = false;
			if (sys->saved_brightness_pct > 0) {
				il_system_set_brightness(server, sys->saved_brightness_pct);
				sys->saved_brightness_pct = 0;
			}
		}
		sys->last_activity_ms = now;
		return;
	}
	release_idle_inhibit(sys);

	int scr_to = server->config.screen_timeout_sec;
	if (scr_to <= 0) {
		return;
	}
	int64_t idle_ms = now - sys->last_activity_ms;
	int64_t to_ms = (int64_t)scr_to * 1000LL;

	/* Gentle 10s dim preview before blanking */
	if (!sys->screen_blanked && !sys->screen_dimmed &&
	    scr_to >= 20 && idle_ms >= to_ms - 10000LL &&
	    sys->backlight.available && sys->backlight.percent > 15) {
		sys->saved_brightness_pct = sys->backlight.percent;
		sys->screen_dimmed = true;
		il_system_set_brightness(server, 10);
	}

	/* Blank output after screen_timeout_sec */
	if (!sys->screen_blanked && idle_ms >= to_ms) {
		sys->screen_blanked = true;
		sys->blanked_at_ms = now;
		set_all_outputs_enabled(server, false);
		if (server->config.lock_grace_sec <= 0 && !server->lockscreen.locked) {
			il_lockscreen_lock(server);
		}
		return;
	}

	if (sys->screen_blanked && sys->blanked_at_ms > 0) {
		int64_t off_ms = now - sys->blanked_at_ms;
		int grace = server->config.lock_grace_sec;
		if (grace > 0 && !server->lockscreen.locked &&
		    off_ms >= (int64_t)grace * 1000LL) {
			il_lockscreen_lock(server);
		}
		int susp = server->config.suspend_timeout_sec;
		if (susp > 0 && off_ms >= (int64_t)susp * 1000LL) {
			il_system_suspend(server);
		}
	}
}

static int on_battery_timer(void *data)
{
	struct il_system *sys = data;
	bool changed = poll_cpu_ram(sys);
	changed = poll_clock(sys) || changed;
	if ((sys->battery_tick_div % 4) == 0) {
		changed = poll_backlight(sys) || changed;
		changed = poll_audio(sys) || changed;
	}
	if (++sys->battery_tick_div >= BATTERY_POLL_DIV) {
		sys->battery_tick_div = 0;
		changed = poll_battery(sys) || changed;
		changed = poll_pen(sys) || changed;
	}

	tick_idle_power(sys);

	struct il_server *server = sys->server;
	if (changed && server->lockscreen.locked && !sys->screen_blanked) {
		il_outputs_damage_all(server);
	} else if (changed && il_server_hud_visible(server)) {
		il_outputs_damage_box(server, 0.0, 0.0, 2200.0, 120.0);
	}
	if ((sys->battery_tick_div % 3) == 0 &&
	    (server->persistence.dirty || server->whiteboard.dirty)) {
		il_persistence_save(server);
	}
	wl_event_source_timer_update(sys->battery_timer, SYSTEM_POLL_MS);
	return 0;
}

static void set_all_outputs_enabled(struct il_server *server, bool enabled)
{
	struct il_output *output;
	wl_list_for_each(output, &server->outputs, link) {
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, enabled);
		wlr_output_commit_state(output->wlr_output, &state);
		wlr_output_state_finish(&state);
		if (enabled) {
			il_output_schedule_frame(output);
		}
	}
}

static int on_prepare_for_sleep(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	struct il_system *sys = userdata;
	int entering_sleep = 0;
	if (sd_bus_message_read(m, "b", &entering_sleep) >= 0) {
		if (entering_sleep) {
			if (sys->server->config.lock_on_suspend && !sys->server->lockscreen.locked) {
				il_lockscreen_lock(sys->server);
			}
		} else {
			il_system_wake(sys->server);
		}
	}
	return 0;
}

static int on_bus_fd(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)mask;
	struct il_system *sys = data;
	if (!sys->bus) {
		return 0;
	}
	while (sd_bus_process(sys->bus, NULL) > 0) {
	}
	return 0;
}

static void acquire_power_key_inhibit(struct il_system *sys)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = sd_bus_call_method(sys->bus,
			"org.freedesktop.login1",
			"/org/freedesktop/login1",
			"org.freedesktop.login1.Manager",
			"Inhibit",
			&err, &reply,
			"ssss",
			"handle-power-key",
			"Infiniland",
			"Suspend tablet on hardware power key",
			"block");
	if (r >= 0) {
		int fd = -1;
		if (sd_bus_message_read(reply, "h", &fd) >= 0 && fd >= 0) {
			sys->power_inhibit_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
			wlr_log(WLR_INFO, "Acquired logind handle-power-key inhibitor");
		}
	} else {
		wlr_log(WLR_INFO, "Could not inhibit logind handle-power-key: %s",
				err.message ? err.message : strerror(-r));
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
}

void il_system_init(struct il_server *server)
{
	struct il_system *sys = &server->system;
	memset(sys, 0, sizeof(*sys));
	sys->server = server;
	sys->power_inhibit_fd = -1;
	sys->idle_inhibit_fd = -1;
	sys->uevent_fd = -1;
	sys->pen.capacity = -1;
	sys->last_activity_ms = sys_now_ms();
	sys->caffeine_mode = server->config.caffeine_mode;

	poll_battery(sys);
	poll_pen(sys);
	poll_backlight(sys);
	poll_audio(sys);
	poll_cpu_ram(sys);
	poll_clock(sys);

	/* Listen for instant kernel power_supply/fuda uevents (pen attach/detach/charge) */
	int ufd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
			NETLINK_KOBJECT_UEVENT);
	if (ufd >= 0) {
		struct sockaddr_nl nl = {
			.nl_family = AF_NETLINK,
			.nl_groups = 1, /* kernel uevents */
		};
		if (bind(ufd, (struct sockaddr *)&nl, sizeof(nl)) == 0) {
			sys->uevent_fd = ufd;
			sys->uevent_ev = wl_event_loop_add_fd(server->wl_event_loop,
					ufd, WL_EVENT_READABLE, on_uevent_fd, sys);
		} else {
			close(ufd);
		}
	}
	sys->battery_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_battery_timer, sys);
	wl_event_source_timer_update(sys->battery_timer, SYSTEM_POLL_MS);

	snprintf(sys->session_path, sizeof(sys->session_path),
			"/org/freedesktop/login1/session/auto");
	if (sd_bus_open_system(&sys->bus) >= 0 && sys->bus) {
		/* Cap synchronous logind calls so a stalled daemon cannot freeze the compositor */
		sd_bus_set_method_call_timeout(sys->bus, 500000ULL);
		acquire_power_key_inhibit(sys);
		if (sys->caffeine_mode > 0) {
			il_system_set_caffeine(server, sys->caffeine_mode);
		}

		sd_bus_error serr = SD_BUS_ERROR_NULL;
		sd_bus_message *sreply = NULL;
		if (sd_bus_call_method(sys->bus,
				"org.freedesktop.login1",
				"/org/freedesktop/login1",
				"org.freedesktop.login1.Manager",
				"GetSessionByPID",
				&serr, &sreply, "u", (uint32_t)getpid()) >= 0) {
			const char *spath = NULL;
			if (sd_bus_message_read(sreply, "o", &spath) >= 0 && spath) {
				snprintf(sys->session_path, sizeof(sys->session_path), "%s", spath);
			}
		}
		sd_bus_error_free(&serr);
		sd_bus_message_unref(sreply);

		sd_bus_match_signal(sys->bus, NULL,
				"org.freedesktop.login1",
				"/org/freedesktop/login1",
				"org.freedesktop.login1.Manager",
				"PrepareForSleep",
				on_prepare_for_sleep, sys);

		int bfd = sd_bus_get_fd(sys->bus);
		if (bfd >= 0) {
			sys->bus_fd_source = wl_event_loop_add_fd(
					server->wl_event_loop, bfd, WL_EVENT_READABLE,
					on_bus_fd, sys);
		}
		while (sd_bus_process(sys->bus, NULL) > 0) {
		}
	}
}

void il_system_fini(struct il_server *server)
{
	struct il_system *sys = &server->system;
	if (sys->osd_timer) {
		wl_event_source_remove(sys->osd_timer);
		sys->osd_timer = NULL;
	}
	if (sys->battery_timer) {
		wl_event_source_remove(sys->battery_timer);
		sys->battery_timer = NULL;
	}
	if (sys->bus_fd_source) {
		wl_event_source_remove(sys->bus_fd_source);
		sys->bus_fd_source = NULL;
	}
	if (sys->uevent_ev) {
		wl_event_source_remove(sys->uevent_ev);
		sys->uevent_ev = NULL;
	}
	if (sys->uevent_fd >= 0) {
		close(sys->uevent_fd);
		sys->uevent_fd = -1;
	}
	if (sys->idle_inhibit_fd >= 0) {
		close(sys->idle_inhibit_fd);
		sys->idle_inhibit_fd = -1;
	}
	if (sys->power_inhibit_fd >= 0) {
		close(sys->power_inhibit_fd);
		sys->power_inhibit_fd = -1;
	}
	if (sys->bus) {
		sd_bus_unref(sys->bus);
		sys->bus = NULL;
	}
}

void il_system_suspend(struct il_server *server)
{
	struct il_system *sys = &server->system;
	if (sys->suspended) {
		il_system_wake(server);
		return;
	}

	if (sys->caffeine_mode > 0) {
		il_system_set_caffeine(server, 0);
		il_config_save(&server->config);
	}

	if (server->config.lock_on_suspend && !server->lockscreen.locked) {
		il_lockscreen_lock(server);
	}
	wlr_log(WLR_INFO, "Suspending tablet");
	sys->suspended = true;
	sys->screen_blanked = true;
	sys->blanked_at_ms = sys_now_ms();
	set_all_outputs_enabled(server, false);

	bool ok = false;
	if (sys->bus) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *reply = NULL;
		int r = sd_bus_call_method(sys->bus,
				"org.freedesktop.login1",
				"/org/freedesktop/login1",
				"org.freedesktop.login1.Manager",
				"Suspend",
				&err, &reply, "b", 1);
		ok = (r >= 0);
		if (!ok) {
			wlr_log(WLR_INFO, "logind Suspend failed (%s), falling back",
					err.message ? err.message : strerror(-r));
		}
		sd_bus_error_free(&err);
		sd_bus_message_unref(reply);
	}

	if (!ok) {
		pid_t pid = fork();
		if (pid == 0) {
			execl("/bin/sh", "/bin/sh", "-c", "systemctl suspend", (void *)NULL);
			_exit(127);
		}
	}
}

void il_system_wake(struct il_server *server)
{
	struct il_system *sys = &server->system;
	sys->suspended = false;
	sys->screen_blanked = false;
	sys->blanked_at_ms = 0;
	sys->last_activity_ms = sys_now_ms();
	if (sys->screen_dimmed) {
		sys->screen_dimmed = false;
		if (sys->saved_brightness_pct > 0) {
			il_system_set_brightness(server, sys->saved_brightness_pct);
			sys->saved_brightness_pct = 0;
		}
	}
	set_all_outputs_enabled(server, true);
	poll_battery(sys);
	poll_backlight(sys);
	il_outputs_damage_all(server);
}

static void spawn_audio_cmd(const char *arg1, const char *arg2, const char *arg3)
{
	char *const argv[] = { "wpctl", (char *)arg1, (char *)arg2, (char *)arg3, NULL };
	il_spawn_detached_argv(argv);
}

void il_system_set_brightness(struct il_server *server, int percent)
{
	struct il_system *sys = &server->system;
	struct il_backlight_state *bl = &sys->backlight;
	if (!bl->available || bl->max_brightness <= 0) {
		return;
	}
	if (percent < 2) percent = 2;
	if (percent > 100) percent = 100;

	int raw = (int)llround(((double)percent / 100.0) * (double)bl->max_brightness);
	if (raw < 1) raw = 1;
	if (raw > bl->max_brightness) raw = bl->max_brightness;
	bl->brightness = raw;
	bl->percent = percent;

	bool ok = false;
	if (sys->bus) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *reply = NULL;
		int r = sd_bus_call_method(sys->bus,
				"org.freedesktop.login1",
				sys->session_path,
				"org.freedesktop.login1.Session",
				"SetBrightness",
				&err, &reply, "ssu",
				"backlight", bl->dev_name, (uint32_t)raw);
		ok = (r >= 0);
		sd_bus_error_free(&err);
		sd_bus_message_unref(reply);
	}
	if (!ok) {
		char path[600];
		snprintf(path, sizeof(path), "%s/brightness", bl->sysfs_dir);
		FILE *fp = fopen(path, "w");
		if (fp) {
			fprintf(fp, "%d\n", raw);
			fclose(fp);
		}
	}
}

void il_system_set_volume(struct il_server *server, int percent, bool immediate)
{
	struct il_audio_state *au = &server->system.audio;
	if (percent < 0) percent = 0;
	if (percent > 100) percent = 100;

	bool unmute_now = (au->muted && percent > 0);
	au->available = true;
	au->percent = percent;
	if (unmute_now) {
		au->muted = false;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double elapsed_ms = (double)(now.tv_sec - au->last_cmd_at.tv_sec) * 1000.0 +
	                    (double)(now.tv_nsec - au->last_cmd_at.tv_nsec) * 1e-6;
	if (!immediate && au->last_cmd_at.tv_sec != 0 && elapsed_ms >= 0.0 && elapsed_ms < 50.0) {
		return;
	}
	au->last_cmd_at = now;

	if (unmute_now) {
		spawn_audio_cmd("set-mute", "@DEFAULT_AUDIO_SINK@", "0");
	}
	char arg[16];
	snprintf(arg, sizeof(arg), "%d%%", percent);
	spawn_audio_cmd("set-volume", "@DEFAULT_AUDIO_SINK@", arg);
}

void il_system_toggle_mute(struct il_server *server)
{
	struct il_audio_state *au = &server->system.audio;
	au->available = true;
	au->muted = !au->muted;
	clock_gettime(CLOCK_MONOTONIC, &au->last_cmd_at);
	spawn_audio_cmd("set-mute", "@DEFAULT_AUDIO_SINK@", "toggle");
}

static int on_osd_timer(void *data)
{
	struct il_system *sys = data;
	sys->osd_kind = 0;
	il_outputs_damage_box(sys->server, 0.0, 0.0, 2200.0, 120.0);
	return 0;
}

void il_system_show_osd(struct il_server *server, int kind)
{
	struct il_system *sys = &server->system;
	sys->osd_kind = kind;
	if (!sys->osd_timer) {
		sys->osd_timer = wl_event_loop_add_timer(
				server->wl_event_loop, on_osd_timer, sys);
	}
	if (sys->osd_timer) {
		wl_event_source_timer_update(sys->osd_timer, 1800);
	}
	il_outputs_damage_all(server);
}

void il_system_adjust_volume(struct il_server *server, int delta)
{
	struct il_system *sys = &server->system;
	if (!sys->audio.available) {
		poll_audio(sys);
	}
	int pct = sys->audio.percent + delta;
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	il_system_set_volume(server, pct, true);
	il_system_show_osd(server, 1);
}

void il_system_adjust_brightness(struct il_server *server, int delta)
{
	struct il_system *sys = &server->system;
	if (!sys->backlight.available) {
		poll_backlight(sys);
	}
	if (!sys->backlight.available) {
		return;
	}
	int pct = sys->backlight.percent + delta;
	if (pct < 2) pct = 2;
	if (pct > 100) pct = 100;
	il_sensors_note_manual_brightness(&server->sensors);
	il_system_set_brightness(server, pct);
	il_system_show_osd(server, 2);
}
