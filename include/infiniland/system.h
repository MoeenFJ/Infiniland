#ifndef INFINILAND_SYSTEM_H
#define INFINILAND_SYSTEM_H

#include <stdbool.h>

struct il_server;
struct sd_bus;
struct wl_event_source;

struct il_battery_state {
	bool available;
	int capacity; /* 0..100 */
	bool charging;
	char sysfs_dir[512];
};

struct il_system {
	struct il_server *server;
	struct il_battery_state battery;
	struct wl_event_source *battery_timer;

	struct sd_bus *bus;
	struct wl_event_source *bus_fd_source;
	int power_inhibit_fd;
	bool suspended;
};

void il_system_init(struct il_server *server);
void il_system_fini(struct il_server *server);
void il_system_suspend(struct il_server *server);
void il_system_wake(struct il_server *server);

#endif
