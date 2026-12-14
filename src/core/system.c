#include "infiniland/system.h"
#include "infiniland/canvas.h"
#include "infiniland/output.h"
#include "infiniland/persistence.h"
#include "infiniland/server.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define SYSTEM_POLL_MS 1000
#define BATTERY_POLL_DIV 15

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

	if (read_sysfs_str(bat->sysfs_dir, "capacity", buf, sizeof(buf))) {
		int cap = atoi(buf);
		if (cap < 0) cap = 0;
		if (cap > 100) cap = 100;
		bat->capacity = cap;
	}
	if (read_sysfs_str(bat->sysfs_dir, "status", buf, sizeof(buf))) {
		bat->charging = (strcmp(buf, "Charging") == 0 || strcmp(buf, "Full") == 0);
	}

	return (bat->capacity != prev_cap || bat->charging != prev_chg);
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

static int on_battery_timer(void *data)
{
	struct il_system *sys = data;
	bool changed = poll_cpu_ram(sys);
	changed = poll_clock(sys) || changed;
	if (++sys->battery_tick_div >= BATTERY_POLL_DIV) {
		sys->battery_tick_div = 0;
		changed = poll_battery(sys) || changed;
	}

	struct il_server *server = sys->server;
	if (changed && il_server_hud_visible(server)) {
		il_outputs_damage_box(server, 0.0, 0.0, 2200.0, 48.0);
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
		if (!entering_sleep) {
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
			sys->power_inhibit_fd = dup(fd);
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

	poll_battery(sys);
	poll_cpu_ram(sys);
	poll_clock(sys);
	sys->battery_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_battery_timer, sys);
	wl_event_source_timer_update(sys->battery_timer, SYSTEM_POLL_MS);

	if (sd_bus_open_system(&sys->bus) >= 0 && sys->bus) {
		acquire_power_key_inhibit(sys);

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
	if (sys->battery_timer) {
		wl_event_source_remove(sys->battery_timer);
		sys->battery_timer = NULL;
	}
	if (sys->bus_fd_source) {
		wl_event_source_remove(sys->bus_fd_source);
		sys->bus_fd_source = NULL;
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

	wlr_log(WLR_INFO, "Power button pressed: suspending tablet");
	sys->suspended = true;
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
	if (!sys->suspended) {
		return;
	}
	sys->suspended = false;
	set_all_outputs_enabled(server, true);
	poll_battery(sys);
}
