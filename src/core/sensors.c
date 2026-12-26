#include "infiniland/sensors.h"
#include "infiniland/config.h"
#include "infiniland/output.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define SENSOR_DBUS_TIMEOUT_US 500000ULL
#define SENSOR_ORIENT_HOLD_MS  600LL
#define SENSOR_MANUAL_PAUSE_MS 30000LL
#define SENSOR_POLL_MS         1000
#define SENSOR_PROMPT_MS       6000LL
#define SENSOR_PROMPT_TICK_MS  100

struct sensor_worker_ctx {
	struct sd_bus *bus;
	struct sd_bus_slot *slot_props;
	bool claimed_accel;
	bool claimed_light;
	bool avail_checked;
	bool has_accel_hw;
	bool has_light_hw;
};

static int parse_orientation(const char *s)
{
	if (!s) return -1;
	if (strcmp(s, "normal") == 0) return 0;
	if (strcmp(s, "right-up") == 0) return 1;
	if (strcmp(s, "bottom-up") == 0) return 2;
	if (strcmp(s, "left-up") == 0) return 3;
	return -1;
}

static void sw_publish(struct il_sensors *s, bool has_orient, int orient,
		bool has_lux, double lux)
{
	pthread_mutex_lock(&s->mu);
	if (has_orient) {
		s->pending.has_orient = true;
		s->pending.orient = orient;
	}
	if (has_lux) {
		s->pending.has_lux = true;
		s->pending.lux = lux;
	}
	s->pending_ready = true;
	int wfd = s->wake_pipe_w;
	pthread_mutex_unlock(&s->mu);

	if (wfd >= 0) {
		char b = 1;
		ssize_t ignored = write(wfd, &b, 1);
		(void)ignored;
	}
}

static void sw_call_void(struct sd_bus *bus, const char *method)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	sd_bus_call_method(bus, "net.hadess.SensorProxy", "/net/hadess/SensorProxy",
			"net.hadess.SensorProxy", method, &err, &reply, "");
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
}

static bool sw_read_bool_prop(struct sd_bus *bus, const char *prop)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int val = 0;
	int r = sd_bus_get_property_trivial(bus, "net.hadess.SensorProxy",
			"/net/hadess/SensorProxy", "net.hadess.SensorProxy",
			prop, &err, 'b', &val);
	sd_bus_error_free(&err);
	return (r >= 0 && val != 0);
}

static void sw_read_current(struct sensor_worker_ctx *w, struct il_sensors *s)
{
	bool ho = false, hl = false;
	int orient = -1;
	double lux = 0.0;

	if (w->claimed_accel) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		char *os = NULL;
		if (sd_bus_get_property_string(w->bus, "net.hadess.SensorProxy",
				"/net/hadess/SensorProxy", "net.hadess.SensorProxy",
				"AccelerometerOrientation", &err, &os) >= 0 && os) {
			orient = parse_orientation(os);
			ho = (orient >= 0);
		}
		free(os);
		sd_bus_error_free(&err);
	}
	if (w->claimed_light) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		if (sd_bus_get_property_trivial(w->bus, "net.hadess.SensorProxy",
				"/net/hadess/SensorProxy", "net.hadess.SensorProxy",
				"LightLevel", &err, 'd', &lux) >= 0 && isfinite(lux) && lux >= 0.0) {
			hl = true;
		}
		sd_bus_error_free(&err);
	}
	if (ho || hl) {
		sw_publish(s, ho, orient, hl, lux);
	}
}

static void sw_close_bus(struct sensor_worker_ctx *w)
{
	if (w->bus) {
		if (w->claimed_accel) {
			sw_call_void(w->bus, "ReleaseAccelerometer");
			w->claimed_accel = false;
		}
		if (w->claimed_light) {
			sw_call_void(w->bus, "ReleaseLight");
			w->claimed_light = false;
		}
	}
	if (w->slot_props) {
		sd_bus_slot_unref(w->slot_props);
		w->slot_props = NULL;
	}
	if (w->bus) {
		sd_bus_flush_close_unref(w->bus);
		w->bus = NULL;
	}
	w->avail_checked = false;
}

static bool sw_ensure_bus(struct sensor_worker_ctx *w)
{
	if (w->bus) return true;
	if (sd_bus_open_system(&w->bus) < 0 || !w->bus) {
		w->bus = NULL;
		return false;
	}
	sd_bus_set_method_call_timeout(w->bus, SENSOR_DBUS_TIMEOUT_US);
	return true;
}

static void *sensor_worker_main(void *arg)
{
	struct il_sensors *s = arg;
	struct sensor_worker_ctx w;
	memset(&w, 0, sizeof(w));

	for (;;) {
		bool want_a = false, want_l = false;
		pthread_mutex_lock(&s->mu);
		while (!s->stop && !s->want_accel && !s->want_light &&
		       !w.claimed_accel && !w.claimed_light) {
			pthread_cond_wait(&s->cond, &s->mu);
		}
		if (s->stop) {
			pthread_mutex_unlock(&s->mu);
			break;
		}
		want_a = s->want_accel;
		want_l = s->want_light;
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 1;
		pthread_cond_timedwait(&s->cond, &s->mu, &ts);
		if (s->stop) {
			pthread_mutex_unlock(&s->mu);
			break;
		}
		want_a = s->want_accel;
		want_l = s->want_light;
		pthread_mutex_unlock(&s->mu);

		if (!want_a && !want_l) {
			if (w.claimed_accel && w.bus) {
				sw_call_void(w.bus, "ReleaseAccelerometer");
				w.claimed_accel = false;
			}
			if (w.claimed_light && w.bus) {
				sw_call_void(w.bus, "ReleaseLight");
				w.claimed_light = false;
			}
			continue;
		}

		if (!sw_ensure_bus(&w)) {
			continue;
		}
		if (!w.avail_checked) {
			w.has_accel_hw = sw_read_bool_prop(w.bus, "HasAccelerometer");
			w.has_light_hw = sw_read_bool_prop(w.bus, "HasAmbientLight");
			w.avail_checked = true;
			if (!w.has_accel_hw && !w.has_light_hw) {
				/* Service absent or no sensors; stay quiet until claims toggle */
				sw_close_bus(&w);
				pthread_mutex_lock(&s->mu);
				if (!s->stop) {
					struct timespec sleep_ts;
					clock_gettime(CLOCK_REALTIME, &sleep_ts);
					sleep_ts.tv_sec += 10;
					pthread_cond_timedwait(&s->cond, &s->mu, &sleep_ts);
				}
				pthread_mutex_unlock(&s->mu);
				continue;
			}
		}

		if (want_a && w.has_accel_hw && !w.claimed_accel) {
			sw_call_void(w.bus, "ClaimAccelerometer");
			w.claimed_accel = true;
		} else if (!want_a && w.claimed_accel) {
			sw_call_void(w.bus, "ReleaseAccelerometer");
			w.claimed_accel = false;
		}
		if (want_l && w.has_light_hw && !w.claimed_light) {
			sw_call_void(w.bus, "ClaimLight");
			w.claimed_light = true;
		} else if (!want_l && w.claimed_light) {
			sw_call_void(w.bus, "ReleaseLight");
			w.claimed_light = false;
		}

		sw_read_current(&w, s);
	}

	sw_close_bus(&w);
	return NULL;
}

static enum wl_output_transform orient_to_transform(struct il_output *out, int orient)
{
	(void)out;
	/* Standard iio-sensor-proxy -> wl_output_transform mapping (CCW rotation):
	 *   normal    (0) -> NORMAL (0°)
	 *   right-up  (1) -> 270°   (90° CW; natural landscape on SM8250 portrait panel)
	 *   bottom-up (2) -> 180°
	 *   left-up   (3) -> 90°    (90° CCW) */
	switch (orient) {
	case 0: return WL_OUTPUT_TRANSFORM_NORMAL;
	case 1: return WL_OUTPUT_TRANSFORM_270;
	case 2: return WL_OUTPUT_TRANSFORM_180;
	case 3: return WL_OUTPUT_TRANSFORM_90;
	default: return WL_OUTPUT_TRANSFORM_270;
	}
}

static int on_sensor_wake(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_sensors *s = data;
	struct il_server *server = s->server;

	char drain[64];
	while (read(fd, drain, sizeof(drain)) > 0) {
	}

	struct il_sensor_snapshot snap;
	bool have = false;
	pthread_mutex_lock(&s->mu);
	if (s->pending_ready) {
		snap = s->pending;
		memset(&s->pending, 0, sizeof(s->pending));
		s->pending_ready = false;
		have = true;
	}
	pthread_mutex_unlock(&s->mu);

	if (!have || server->system.screen_blanked || server->system.suspended) {
		return 0;
	}
	int64_t now = il_now_ms();

	if (snap.has_orient &&
	    (server->config.sensor_auto_rotate || server->config.sensor_rotation_lock)) {
		if (snap.orient != s->candidate_orient) {
			s->candidate_orient = snap.orient;
			s->candidate_since_ms = now;
		} else if (now - s->candidate_since_ms >= SENSOR_ORIENT_HOLD_MS) {
			struct il_output *primary = il_output_primary(server);
			enum wl_output_transform want_tr = orient_to_transform(primary, snap.orient);
			if (primary && primary->wlr_output) {
				bool differs = (want_tr != primary->wlr_output->transform);
				if (!server->config.sensor_rotation_lock && server->config.sensor_auto_rotate) {
					if (s->rotate_prompt_active) {
						s->rotate_prompt_active = false;
						if (s->prompt_timer) wl_event_source_timer_update(s->prompt_timer, 0);
						il_outputs_damage_all(server);
					}
					if (differs || snap.orient != s->applied_orient) {
						s->applied_orient = snap.orient;
						s->last_prompted_orient = snap.orient;
						if (differs) {
							il_output_set_transform(primary, want_tr);
						}
					}
				} else if (server->config.sensor_rotation_lock) {
					if (!differs) {
						s->applied_orient = snap.orient;
						s->last_prompted_orient = snap.orient;
						if (s->rotate_prompt_active) {
							s->rotate_prompt_active = false;
							if (s->prompt_timer) wl_event_source_timer_update(s->prompt_timer, 0);
							il_outputs_damage_all(server);
						}
					} else if (snap.orient != s->last_prompted_orient) {
						s->rotate_prompt_active = true;
						s->rotate_prompt_orient = snap.orient;
						s->last_prompted_orient = snap.orient;
						s->rotate_prompt_until_ms = now + SENSOR_PROMPT_MS;
						if (s->prompt_timer) {
							wl_event_source_timer_update(s->prompt_timer, SENSOR_PROMPT_TICK_MS);
						}
						il_outputs_damage_all(server);
					}
				}
			}
		}
	}

	if (snap.has_lux && server->config.sensor_auto_brightness &&
	    now >= s->manual_brightness_until_ms) {
		if (!s->lux_inited) {
			s->smoothed_lux = snap.lux;
			s->lux_inited = true;
		} else {
			s->smoothed_lux = s->smoothed_lux * 0.75 + snap.lux * 0.25;
		}
		/* Logarithmic curve: 0 lux -> 15%, ~800+ lux -> 100% */
		double norm = log1p(s->smoothed_lux) / log1p(800.0);
		int pct = (int)llround(15.0 + il_clampd(norm, 0.0, 1.0) * 85.0);
		if (server->system.backlight.available &&
		    abs(pct - server->system.backlight.percent) >= 4) {
			il_system_set_brightness(server, pct);
		}
	}
	return 0;
}

static int on_sensor_timer(void *data)
{
	struct il_sensors *s = data;
	il_sensors_update_claims(s);
	wl_event_source_timer_update(s->poll_timer, SENSOR_POLL_MS);
	return 0;
}

void il_sensors_update_claims(struct il_sensors *s)
{
	if (!s || !s->started || !s->server) return;
	const struct il_server *srv = s->server;
	bool active = !srv->system.screen_blanked && !srv->system.suspended;
	bool wa = active && (srv->config.sensor_auto_rotate || srv->config.sensor_rotation_lock);
	bool wl = active && srv->config.sensor_auto_brightness;

	pthread_mutex_lock(&s->mu);
	bool changed = (wa != s->want_accel || wl != s->want_light);
	s->want_accel = wa;
	s->want_light = wl;
	if (changed) {
		pthread_cond_signal(&s->cond);
	}
	pthread_mutex_unlock(&s->mu);
}

void il_sensors_note_manual_brightness(struct il_sensors *s)
{
	if (!s) return;
	s->manual_brightness_until_ms = il_now_ms() + SENSOR_MANUAL_PAUSE_MS;
}

static int on_prompt_timer(void *data)
{
	struct il_sensors *s = data;
	if (!s || !s->rotate_prompt_active) {
		return 0;
	}
	int64_t now = il_now_ms();
	if (now >= s->rotate_prompt_until_ms) {
		s->rotate_prompt_active = false;
		il_outputs_damage_all(s->server);
		return 0;
	}
	il_outputs_damage_all(s->server);
	wl_event_source_timer_update(s->prompt_timer, SENSOR_PROMPT_TICK_MS);
	return 0;
}

void il_sensors_toggle_rotation_lock(struct il_sensors *s)
{
	if (!s || !s->server) return;
	struct il_server *srv = s->server;
	srv->config.sensor_rotation_lock = !srv->config.sensor_rotation_lock;
	/* Keep toolbar Rotation Lock authoritative over Auto-Rotate so unlocking always resumes auto-rotate. */
	srv->config.sensor_auto_rotate = !srv->config.sensor_rotation_lock;
	s->rotate_prompt_active = false;
	s->last_prompted_orient = -1;
	s->applied_orient = -1;
	s->candidate_orient = -1;
	s->candidate_since_ms = 0;
	if (s->prompt_timer) {
		wl_event_source_timer_update(s->prompt_timer, 0);
	}
	il_config_save(&srv->config);
	il_sensors_update_claims(s);
	il_system_show_osd(srv, 4);
	il_outputs_damage_all(srv);
}

bool il_sensors_rotate_prompt_visible(const struct il_sensors *s)
{
	if (!s || !s->rotate_prompt_active || !s->server) return false;
	if (!s->server->config.sensor_rotation_lock) return false;
	if (s->server->lockscreen.locked || s->server->system.screen_blanked) return false;
	return il_now_ms() < s->rotate_prompt_until_ms;
}

double il_sensors_rotate_prompt_remaining(const struct il_sensors *s)
{
	if (!il_sensors_rotate_prompt_visible(s)) return 0.0;
	double rem = (double)(s->rotate_prompt_until_ms - il_now_ms()) / (double)SENSOR_PROMPT_MS;
	return il_clampd(rem, 0.0, 1.0);
}

void il_sensors_apply_rotate_prompt(struct il_sensors *s)
{
	if (!s || !s->server || !s->rotate_prompt_active) return;
	struct il_output *primary = il_output_primary(s->server);
	int orient = s->rotate_prompt_orient;
	s->rotate_prompt_active = false;
	s->applied_orient = orient;
	s->last_prompted_orient = orient;
	if (s->prompt_timer) {
		wl_event_source_timer_update(s->prompt_timer, 0);
	}
	if (primary) {
		il_output_set_transform(primary, orient_to_transform(primary, orient));
	}
	il_outputs_damage_all(s->server);
}

void il_sensors_init(struct il_sensors *s, struct il_server *server)
{
	memset(s, 0, sizeof(*s));
	s->server = server;
	s->wake_pipe_r = -1;
	s->wake_pipe_w = -1;
	s->candidate_orient = -1;
	s->applied_orient = -1;
	s->last_prompted_orient = -1;

	int fds[2];
	if (il_pipe_nonblock_cloexec(fds) == 0) {
		s->wake_pipe_r = fds[0];
		s->wake_pipe_w = fds[1];
		s->wake_ev = wl_event_loop_add_fd(server->wl_event_loop,
				s->wake_pipe_r, WL_EVENT_READABLE, on_sensor_wake, s);
	}
	if (pthread_mutex_init(&s->mu, NULL) == 0 &&
	    pthread_cond_init(&s->cond, NULL) == 0) {
		s->mu_inited = true;
		if (pthread_create(&s->thread, NULL, sensor_worker_main, s) == 0) {
			s->started = true;
		}
	}
	s->poll_timer = wl_event_loop_add_timer(server->wl_event_loop, on_sensor_timer, s);
	s->prompt_timer = wl_event_loop_add_timer(server->wl_event_loop, on_prompt_timer, s);
	wl_event_source_timer_update(s->poll_timer, 1500);
	il_sensors_update_claims(s);
}

void il_sensors_fini(struct il_sensors *s)
{
	if (!s) return;
	if (s->prompt_timer) {
		wl_event_source_remove(s->prompt_timer);
		s->prompt_timer = NULL;
	}
	if (s->poll_timer) {
		wl_event_source_remove(s->poll_timer);
		s->poll_timer = NULL;
	}
	if (s->started) {
		pthread_mutex_lock(&s->mu);
		s->stop = true;
		pthread_cond_signal(&s->cond);
		pthread_mutex_unlock(&s->mu);
		pthread_join(s->thread, NULL);
		s->started = false;
	}
	if (s->wake_ev) {
		wl_event_source_remove(s->wake_ev);
		s->wake_ev = NULL;
	}
	if (s->wake_pipe_r >= 0) close(s->wake_pipe_r);
	if (s->wake_pipe_w >= 0) close(s->wake_pipe_w);
	s->wake_pipe_r = -1;
	s->wake_pipe_w = -1;
	if (s->mu_inited) {
		pthread_cond_destroy(&s->cond);
		pthread_mutex_destroy(&s->mu);
		s->mu_inited = false;
	}
}
