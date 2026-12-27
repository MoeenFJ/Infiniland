#ifndef INFINILAND_SYSTEM_H
#define INFINILAND_SYSTEM_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct il_server;
struct sd_bus;
struct wl_event_source;

struct il_battery_state {
	bool available;
	int capacity; /* 0..100 */
	bool charging;
	bool power_available;
	double power_watts; /* positive charging, negative discharging */
	char sysfs_dir[512];
};

struct il_pen_state {
	bool available;
	bool present;       /* POWER_SUPPLY_PRESENT=1/0 */
	bool charging;      /* POWER_SUPPLY_ONLINE=1/0 */
	int capacity;       /* 0..100, or -1 if unknown */
	int voltage_uv;
	int current_ua;
	int temp_decideg;
};

struct il_backlight_state {
	bool available;
	char dev_name[64];
	char sysfs_dir[512];
	int max_brightness;
	int brightness;
	int percent; /* 0..100 */
};

struct il_audio_state {
	bool available;
	int percent; /* 0..100 */
	bool muted;
	struct timespec last_cmd_at;
};

struct il_system_stats {
	int cpu_percent;
	uint64_t prev_cpu_total;
	uint64_t prev_cpu_idle;
	bool cpu_primed;

	bool ram_available;
	int ram_percent;
	unsigned int ram_used_mb;
	unsigned int ram_total_mb;

	char clock_text[48];
};

struct il_system {
	struct il_server *server;
	struct il_battery_state battery;
	struct il_pen_state pen;
	struct il_backlight_state backlight;
	struct il_audio_state audio;
	struct il_system_stats stats;
	struct wl_event_source *battery_timer;
	int battery_tick_div;

	int uevent_fd;
	struct wl_event_source *uevent_ev;

	struct sd_bus *bus;
	struct wl_event_source *bus_fd_source;
	char session_path[160];
	int power_inhibit_fd;
	int idle_inhibit_fd;
	bool suspended;

	/* Idle, screen blank, grace lock & Caffeine */
	int64_t last_activity_ms;
	int64_t blanked_at_ms;
	bool screen_blanked;
	bool screen_dimmed;
	int saved_brightness_pct;
	int caffeine_mode;        /* 0=off, 1=indefinite, 2=30m, 3=1h, 4=2h */
	int64_t caffeine_until_ms;

	int osd_kind; /* 0=none, 1=volume, 2=brightness, 3=caffeine, 4=rotation lock, 5=gamepad mode */
	struct wl_event_source *osd_timer;
};

void il_system_init(struct il_server *server);
void il_system_fini(struct il_server *server);
void il_system_suspend(struct il_server *server);
void il_system_wake(struct il_server *server);
/* Returns true if the input event woke a blanked screen and should be swallowed. */
bool il_system_notify_activity(struct il_server *server, bool can_swallow);
void il_system_set_caffeine(struct il_server *server, int mode);
void il_system_cycle_caffeine(struct il_server *server);
bool il_system_caffeine_active(const struct il_system *sys);
void il_system_set_brightness(struct il_server *server, int percent);
void il_system_set_volume(struct il_server *server, int percent, bool immediate);
void il_system_toggle_mute(struct il_server *server);
void il_system_adjust_volume(struct il_server *server, int delta);
void il_system_adjust_brightness(struct il_server *server, int delta);
void il_system_show_osd(struct il_server *server, int kind);

#endif
