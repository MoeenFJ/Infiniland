#ifndef INFINILAND_SENSORS_H
#define INFINILAND_SENSORS_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

struct il_server;
struct wl_event_source;

struct il_sensor_snapshot {
	bool has_orient;
	int orient; /* 0=normal, 1=right-up, 2=bottom-up, 3=left-up */
	bool has_lux;
	double lux;
};

struct il_sensors {
	struct il_server *server;
	int wake_pipe_r;
	int wake_pipe_w;
	struct wl_event_source *wake_ev;
	struct wl_event_source *poll_timer;

	pthread_t thread;
	pthread_mutex_t mu;
	pthread_cond_t cond;
	bool mu_inited;
	bool started;
	bool stop;
	bool want_accel;
	bool want_light;

	bool pending_ready;
	struct il_sensor_snapshot pending;

	/* Main-thread smoothing / debounce state */
	bool has_accel;
	bool has_light;
	int candidate_orient;
	int64_t candidate_since_ms;
	int applied_orient;
	double smoothed_lux;
	bool lux_inited;
	int64_t manual_brightness_until_ms;

	/* Android-style rotate suggestion prompt when rotation is locked */
	bool rotate_prompt_active;
	int rotate_prompt_orient;
	int last_prompted_orient;
	int64_t rotate_prompt_until_ms;
	struct wl_event_source *prompt_timer;
};

void il_sensors_init(struct il_sensors *s, struct il_server *server);
void il_sensors_fini(struct il_sensors *s);
void il_sensors_update_claims(struct il_sensors *s);
void il_sensors_note_manual_brightness(struct il_sensors *s);
void il_sensors_toggle_rotation_lock(struct il_sensors *s);
bool il_sensors_rotate_prompt_visible(const struct il_sensors *s);
double il_sensors_rotate_prompt_remaining(const struct il_sensors *s);
void il_sensors_apply_rotate_prompt(struct il_sensors *s);

#endif
