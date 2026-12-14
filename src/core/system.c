#include "infiniland/system.h"
#include "infiniland/output.h"
#include "infiniland/server.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define BATTERY_POLL_MS 15000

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

static void poll_battery(struct il_system *sys)
{
	struct il_battery_state *bat = &sys->battery;
	if (!bat->available) {
		find_battery_dir(bat);
	}
	if (!bat->available) {
		return;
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

	if (bat->capacity != prev_cap || bat->charging != prev_chg) {
		il_outputs_damage_all(sys->server);
	}
}

static int on_battery_timer(void *data)
{
	struct il_system *sys = data;
	poll_battery(sys);
	wl_event_source_timer_update(sys->battery_timer, BATTERY_POLL_MS);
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
	sys->battery_timer = wl_event_loop_add_timer(
			server->wl_event_loop, on_battery_timer, sys);
	wl_event_source_timer_update(sys->battery_timer, BATTERY_POLL_MS);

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
