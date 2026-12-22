#include "infiniland/screencast.h"
#include "infiniland/output.h"
#include "infiniland/server.h"

#include <cairo/cairo.h>
#include <errno.h>
#include <libdrm/drm_fourcc.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include <wlr/util/transform.h>

#define SCREENCAST_BUS_NAME "org.freedesktop.impl.portal.desktop.infiniland"
#define SCREENCAST_OBJ_PATH "/org/freedesktop/portal/desktop"
#define SCREENCAST_MIN_INTERVAL_NS 33333333LL /* ~30 fps */

static void destroy_stream(struct il_screencast *sc);
static bool ensure_stream(struct il_screencast *sc);
static void pump_pipewire(struct il_screencast *sc);

static uint64_t timespec_to_ns(const struct timespec *ts)
{
	return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

static uint64_t elapsed_ns(const struct timespec *now, const struct timespec *prev)
{
	if (prev->tv_sec == 0 && prev->tv_nsec == 0) {
		return UINT64_MAX;
	}
	uint64_t a = timespec_to_ns(now);
	uint64_t b = timespec_to_ns(prev);
	return (a >= b) ? (a - b) : 0;
}

static void refresh_display_geometry(struct il_screencast *sc)
{
	struct il_output *primary = il_output_primary(sc->server);
	int w = 1920, h = 1200;
	if (primary && primary->wlr_output) {
		il_output_logical_size(primary, &w, &h);
		if (w <= 0 || h <= 0) {
			wlr_output_transformed_resolution(primary->wlr_output, &w, &h);
		}
	}
	if (w <= 0) w = 1920;
	if (h <= 0) h = 1200;
	sc->width = w;
	sc->height = h;
	sc->stride = w * 4;
}

static void drop_gpu_buf(struct il_screencast *sc)
{
	if (sc->gpu_buf) {
		wlr_buffer_drop(sc->gpu_buf);
		sc->gpu_buf = NULL;
	}
	sc->gpu_buf_w = 0;
	sc->gpu_buf_h = 0;
}

static void close_session(struct il_screencast *sc)
{
	if (sc->pending_start) {
		sd_bus_reply_method_return(sc->pending_start, "ua{sv}", 2, 0);
		sd_bus_message_unref(sc->pending_start);
		sc->pending_start = NULL;
	}
	if (sc->session.slot) {
		sd_bus_slot_unref(sc->session.slot);
		sc->session.slot = NULL;
	}
	free(sc->session.path);
	sc->session.path = NULL;
	destroy_stream(sc);
}

static bool send_start_reply(struct il_screencast *sc, sd_bus_message *call)
{
	if (!sc->bus || !call || sc->pw_node_id == SPA_ID_INVALID) {
		return false;
	}

	sd_bus_message *reply = NULL;
	int r = sd_bus_message_new_method_return(call, &reply);
	if (r < 0) {
		return false;
	}

	/* Signature: (u a{sv}) with "streams" -> a(ua{sv}) */
	r = sd_bus_message_append(reply, "u", (uint32_t)0);
	if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "{sv}");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'e', "sv");
	if (r >= 0) r = sd_bus_message_append(reply, "s", "streams");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'v', "a(ua{sv})");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "(ua{sv})");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'r', "ua{sv}");
	if (r >= 0) r = sd_bus_message_append(reply, "u", sc->pw_node_id);
	if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "{sv}");

	/* position: (0, 0) */
	if (r >= 0) r = sd_bus_message_open_container(reply, 'e', "sv");
	if (r >= 0) r = sd_bus_message_append(reply, "s", "position");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'v', "(ii)");
	if (r >= 0) r = sd_bus_message_append(reply, "(ii)", (int32_t)0, (int32_t)0);
	if (r >= 0) r = sd_bus_message_close_container(reply);
	if (r >= 0) r = sd_bus_message_close_container(reply);

	/* size: (width, height) */
	if (r >= 0) r = sd_bus_message_open_container(reply, 'e', "sv");
	if (r >= 0) r = sd_bus_message_append(reply, "s", "size");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'v', "(ii)");
	if (r >= 0) r = sd_bus_message_append(reply, "(ii)",
			(int32_t)sc->width, (int32_t)sc->height);
	if (r >= 0) r = sd_bus_message_close_container(reply);
	if (r >= 0) r = sd_bus_message_close_container(reply);

	/* source_type: 1 (Monitor) */
	if (r >= 0) r = sd_bus_message_open_container(reply, 'e', "sv");
	if (r >= 0) r = sd_bus_message_append(reply, "s", "source_type");
	if (r >= 0) r = sd_bus_message_open_container(reply, 'v', "u");
	if (r >= 0) r = sd_bus_message_append(reply, "u", (uint32_t)1);
	if (r >= 0) r = sd_bus_message_close_container(reply);
	if (r >= 0) r = sd_bus_message_close_container(reply);

	if (r >= 0) r = sd_bus_message_close_container(reply); /* a{sv} */
	if (r >= 0) r = sd_bus_message_close_container(reply); /* (ua{sv}) */
	if (r >= 0) r = sd_bus_message_close_container(reply); /* a(ua{sv}) */
	if (r >= 0) r = sd_bus_message_close_container(reply); /* v */
	if (r >= 0) r = sd_bus_message_close_container(reply); /* dict entry */
	if (r >= 0) r = sd_bus_message_close_container(reply); /* results a{sv} */

	if (r >= 0) {
		sd_bus_send(sc->bus, reply, NULL);
		if (sc->bus) {
		sd_bus_flush(sc->bus);
	}
	}
	sd_bus_message_unref(reply);
	return r >= 0;
}

static bool send_screenshot_reply(struct il_screencast *sc, sd_bus_message *call)
{
	if (!sc->bus || !call || !sc->has_frame || !sc->frame_pixels ||
	    sc->width <= 0 || sc->height <= 0) {
		return false;
	}

	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir || !dir[0]) {
		dir = "/tmp";
	}
	char path[512];
	snprintf(path, sizeof(path), "%s/infiniland-screenshot-%d-%u.png",
			dir, (int)getpid(), ++sc->screenshot_seq);

	cairo_surface_t *surf = cairo_image_surface_create_for_data(
			sc->frame_pixels, CAIRO_FORMAT_RGB24,
			sc->width, sc->height, sc->stride);
	cairo_status_t st = cairo_surface_write_to_png(surf, path);
	cairo_surface_destroy(surf);
	if (st != CAIRO_STATUS_SUCCESS) {
		return false;
	}

	char uri[540];
	snprintf(uri, sizeof(uri), "file://%s", path);

	sd_bus_message *reply = NULL;
	int r = sd_bus_message_new_method_return(call, &reply);
	if (r >= 0) {
		r = sd_bus_message_append(reply, "ua{sv}", (uint32_t)0, 1, "uri", "s", uri);
	}
	if (r >= 0) {
		sd_bus_send(sc->bus, reply, NULL);
		if (sc->bus) {
		sd_bus_flush(sc->bus);
	}
	}
	sd_bus_message_unref(reply);
	return r >= 0;
}

static void finish_pending_screenshot_error(struct il_screencast *sc)
{
	if (sc->pending_screenshot) {
		sd_bus_reply_method_return(sc->pending_screenshot, "ua{sv}", 2, 0);
		if (sc->bus) {
		sd_bus_flush(sc->bus);
	}
		sd_bus_message_unref(sc->pending_screenshot);
		sc->pending_screenshot = NULL;
	}
}

static const struct spa_pod *build_video_format(struct spa_pod_builder *b,
		int width, int height)
{
	struct spa_rectangle size = SPA_RECTANGLE((uint32_t)width, (uint32_t)height);
	struct spa_fraction fps_def = SPA_FRACTION(30, 1);
	struct spa_fraction fps_min = SPA_FRACTION(0, 1);
	struct spa_fraction fps_max = SPA_FRACTION(60, 1);

	return (const struct spa_pod *)spa_pod_builder_add_object(b,
			SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
			SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
			SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
			SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
					2, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx),
			SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
			SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
					&fps_def, &fps_min, &fps_max));
}

static void on_pw_state_changed(void *data, enum pw_stream_state old,
		enum pw_stream_state state, const char *error)
{
	(void)old;
	struct il_screencast *sc = data;
	wlr_log(WLR_INFO, "Screencast PipeWire stream state -> %s%s%s",
			pw_stream_state_as_string(state),
			error ? " error: " : "", error ? error : "");

	if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
		sc->pw_node_id = pw_stream_get_node_id(sc->pw_stream);
		if (sc->pending_start && sc->pw_node_id != SPA_ID_INVALID) {
			send_start_reply(sc, sc->pending_start);
			sd_bus_message_unref(sc->pending_start);
			sc->pending_start = NULL;
		}
	}

	sc->streaming = (state == PW_STREAM_STATE_STREAMING);
	if (sc->streaming) {
		struct il_output *primary = il_output_primary(sc->server);
		if (primary) {
			il_output_schedule_frame(primary);
		}
		if (sc->frame_timer) {
			wl_event_source_timer_update(sc->frame_timer, 33);
		}
	} else {
		if (sc->frame_timer) {
			wl_event_source_timer_update(sc->frame_timer, 0);
		}
	}

	if (state == PW_STREAM_STATE_ERROR && sc->pending_start) {
		sd_bus_reply_method_return(sc->pending_start, "ua{sv}", 2, 0);
		sd_bus_message_unref(sc->pending_start);
		sc->pending_start = NULL;
	}
}

static void on_pw_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	struct il_screencast *sc = data;
	if (!param || id != SPA_PARAM_Format) {
		return;
	}

	struct spa_video_info_raw info;
	if (spa_format_video_raw_parse(param, &info) < 0) {
		return;
	}

	sc->pw_format = info.format;
	sc->format_negotiated = true;

	uint32_t stride = (uint32_t)(sc->width * 4);
	uint32_t size = stride * (uint32_t)sc->height;

	uint8_t buf[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	const struct spa_pod *params[1];
	params[0] = (const struct spa_pod *)spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
			SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size, SPA_POD_Int((int32_t)size),
			SPA_PARAM_BUFFERS_stride, SPA_POD_Int((int32_t)stride),
			SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(
					(1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	pw_stream_update_params(sc->pw_stream, params, 1);
}

static void on_pw_process(void *data)
{
	struct il_screencast *sc = data;
	if (!sc->pw_stream || !sc->streaming || !sc->has_frame || !sc->frame_pixels) {
		return;
	}

	struct pw_buffer *pbuf = pw_stream_dequeue_buffer(sc->pw_stream);
	if (!pbuf) {
		return;
	}

	struct spa_buffer *sbuf = pbuf->buffer;
	if (!sbuf || sbuf->n_datas == 0) {
		pw_stream_queue_buffer(sc->pw_stream, pbuf);
		return;
	}
	struct spa_data *d = &sbuf->datas[0];
	if (!d->data || d->data == MAP_FAILED || d->maxsize == 0 ||
	    (d->type != SPA_DATA_MemFd && d->type != SPA_DATA_MemPtr)) {
		if (d->chunk) {
			d->chunk->offset = 0;
			d->chunk->size = 0;
			d->chunk->stride = 0;
			d->chunk->flags = SPA_CHUNK_FLAG_CORRUPTED;
		}
		pw_stream_queue_buffer(sc->pw_stream, pbuf);
		return;
	}

	uint32_t dst_stride = (d->chunk && d->chunk->stride > 0)
		? (uint32_t)d->chunk->stride
		: (uint32_t)sc->stride;
	uint32_t copy_bytes = (dst_stride < (uint32_t)sc->stride)
		? dst_stride
		: (uint32_t)sc->stride;
	uint32_t max_rows = (d->maxsize > 0 && dst_stride > 0)
		? (d->maxsize / dst_stride)
		: (uint32_t)sc->height;
	uint32_t rows = ((uint32_t)sc->height < max_rows)
		? (uint32_t)sc->height
		: max_rows;

	uint8_t *dst = d->data;
	for (uint32_t y = 0; y < rows; y++) {
		memcpy(dst + y * dst_stride,
				sc->frame_pixels + y * (uint32_t)sc->stride,
				copy_bytes);
	}

	d->chunk->offset = 0;
	d->chunk->stride = (int32_t)dst_stride;
	d->chunk->size = rows * dst_stride;
	d->chunk->flags = SPA_CHUNK_FLAG_NONE;

	struct spa_meta_header *hdr =
		spa_buffer_find_meta_data(sbuf, SPA_META_Header, sizeof(*hdr));
	if (hdr) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		hdr->pts = (int64_t)timespec_to_ns(&now);
		hdr->flags = 0;
		hdr->dts_offset = 0;
	}

	pw_stream_queue_buffer(sc->pw_stream, pbuf);
}

static const struct pw_stream_events pw_stream_ev = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_pw_state_changed,
	.param_changed = on_pw_param_changed,
	.process = on_pw_process,
};

static void destroy_stream(struct il_screencast *sc)
{
	sc->streaming = false;
	sc->format_negotiated = false;
	sc->pw_node_id = SPA_ID_INVALID;
	if (sc->frame_timer) {
		wl_event_source_timer_update(sc->frame_timer, 0);
	}
	if (sc->pw_stream) {
		pw_stream_destroy(sc->pw_stream);
		sc->pw_stream = NULL;
	}
	free(sc->pw_stream_hook);
	sc->pw_stream_hook = NULL;
	pump_pipewire(sc);
}

static bool ensure_stream(struct il_screencast *sc)
{
	if (!sc->pw_core) {
		return false;
	}
	refresh_display_geometry(sc);
	if (sc->pw_stream) {
		return true;
	}

	struct pw_properties *props = pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Video",
			PW_KEY_MEDIA_CATEGORY, "Capture",
			PW_KEY_MEDIA_ROLE, "Screen",
			PW_KEY_MEDIA_CLASS, "Video/Source",
			PW_KEY_NODE_NAME, "infiniland-screen",
			PW_KEY_NODE_DESCRIPTION, "Infiniland Display",
			PW_KEY_NODE_DRIVER, "true",
			PW_KEY_STREAM_IS_LIVE, "true",
			NULL);
	if (!props) {
		return false;
	}

	sc->pw_stream = pw_stream_new(sc->pw_core, "infiniland-screen", props);
	if (!sc->pw_stream) {
		return false;
	}

	struct spa_hook *hook = calloc(1, sizeof(*hook));
	sc->pw_stream_hook = hook;
	pw_stream_add_listener(sc->pw_stream, hook, &pw_stream_ev, sc);

	uint8_t buf[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	const struct spa_pod *params[1];
	params[0] = build_video_format(&b, sc->width, sc->height);

	int r = pw_stream_connect(sc->pw_stream,
			PW_DIRECTION_OUTPUT,
			PW_ID_ANY,
			PW_STREAM_FLAG_DRIVER |
			PW_STREAM_FLAG_MAP_BUFFERS,
			params, 1);
	if (r < 0) {
		wlr_log(WLR_ERROR, "Screencast pw_stream_connect failed: %s", strerror(-r));
		destroy_stream(sc);
		return false;
	}

	pump_pipewire(sc);
	return true;
}

static void pump_pipewire(struct il_screencast *sc)
{
	if (!sc->pw_loop) {
		return;
	}
	pw_loop_enter(sc->pw_loop);
	while (pw_loop_iterate(sc->pw_loop, 0) > 0) {
	}
	pw_loop_leave(sc->pw_loop);
}

static int on_pw_fd(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)mask;
	struct il_screencast *sc = data;
	pump_pipewire(sc);
	return 0;
}

static int on_frame_timer(void *data)
{
	struct il_screencast *sc = data;
	if (!sc->streaming || !sc->pw_stream) {
		return 0;
	}

	if (sc->dirty) {
		sc->dirty = false;
		struct il_output *primary = il_output_primary(sc->server);
		if (primary) {
			il_output_schedule_frame(primary);
		}
	} else if (sc->has_frame) {
		if (pw_stream_is_driving(sc->pw_stream)) {
			pw_stream_trigger_process(sc->pw_stream);
			pump_pipewire(sc);
		}
	} else {
		struct il_output *primary = il_output_primary(sc->server);
		if (primary) {
			il_output_schedule_frame(primary);
		}
	}

	wl_event_source_timer_update(sc->frame_timer, 33);
	return 0;
}

static int on_session_close(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	struct il_screencast *sc = userdata;
	close_session(sc);
	return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable session_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Close", "", "", on_session_close, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END
};

static int on_create_session(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	struct il_screencast *sc = userdata;
	const char *handle = NULL, *session_handle = NULL, *app_id = NULL;
	int r = sd_bus_message_read(m, "oos", &handle, &session_handle, &app_id);
	if (r < 0 || !session_handle) {
		return sd_bus_reply_method_return(m, "ua{sv}", 2, 0);
	}
	sd_bus_message_skip(m, "a{sv}");

	close_session(sc);
	sc->session.path = strdup(session_handle);
	if (sc->session.path) {
		sd_bus_add_object_vtable(sc->bus, &sc->session.slot,
				sc->session.path,
				"org.freedesktop.impl.portal.Session",
				session_vtable, sc);
	}

	return sd_bus_reply_method_return(m, "ua{sv}", (uint32_t)0, 0);
}

static int on_select_sources(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)userdata;
	(void)ret_error;
	const char *handle = NULL, *session_handle = NULL, *app_id = NULL;
	if (sd_bus_message_read(m, "oos", &handle, &session_handle, &app_id) < 0) {
		return sd_bus_reply_method_return(m, "ua{sv}", 2, 0);
	}
	sd_bus_message_skip(m, "a{sv}");
	return sd_bus_reply_method_return(m, "ua{sv}", (uint32_t)0, 0);
}

static int on_start(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	struct il_screencast *sc = userdata;
	const char *handle = NULL, *session_handle = NULL, *app_id = NULL, *parent = NULL;
	if (sd_bus_message_read(m, "ooss", &handle, &session_handle, &app_id, &parent) < 0) {
		return sd_bus_reply_method_return(m, "ua{sv}", 2, 0);
	}
	sd_bus_message_skip(m, "a{sv}");

	if (sc->pending_start) {
		sd_bus_reply_method_return(sc->pending_start, "ua{sv}", 2, 0);
		sd_bus_message_unref(sc->pending_start);
		sc->pending_start = NULL;
	}

	if (!ensure_stream(sc)) {
		return sd_bus_reply_method_return(m, "ua{sv}", 2, 0);
	}

	if (sc->pw_node_id != SPA_ID_INVALID) {
		send_start_reply(sc, m);
		return 1;
	}

	sc->pending_start = sd_bus_message_ref(m);
	return 1;
}

static int on_screenshot(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	struct il_screencast *sc = userdata;
	const char *handle = NULL, *app_id = NULL, *parent = NULL;
	if (sd_bus_message_read(m, "oss", &handle, &app_id, &parent) < 0) {
		return sd_bus_reply_method_return(m, "ua{sv}", 2, 0);
	}
	sd_bus_message_skip(m, "a{sv}");

	struct il_output *primary = il_output_primary(sc->server);
	if (!primary) {
		return sd_bus_reply_method_return(m, "ua{sv}", 2, 0);
	}

	finish_pending_screenshot_error(sc);
	sc->pending_screenshot = sd_bus_message_ref(m);
	il_output_schedule_frame(primary);
	return 1;
}

static int on_prop_u32(sd_bus *bus, const char *path, const char *interface,
		const char *property, sd_bus_message *reply, void *userdata,
		sd_bus_error *ret_error)
{
	(void)bus;
	(void)path;
	(void)interface;
	(void)userdata;
	(void)ret_error;
	uint32_t val = 0;
	if (strcmp(property, "AvailableSourceTypes") == 0) {
		val = 1; /* Monitor only (fullscreen display capture) */
	} else if (strcmp(property, "AvailableCursorModes") == 0) {
		val = 2; /* Embedded cursor */
	} else if (strcmp(property, "version") == 0) {
		val = (strcmp(interface, "org.freedesktop.impl.portal.ScreenCast") == 0) ? 4 : 2;
	}
	return sd_bus_message_append(reply, "u", val);
}

static const sd_bus_vtable screencast_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("CreateSession", "oosa{sv}", "ua{sv}",
			on_create_session, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("SelectSources", "oosa{sv}", "ua{sv}",
			on_select_sources, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Start", "oossa{sv}", "ua{sv}",
			on_start, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_PROPERTY("AvailableSourceTypes", "u", on_prop_u32, 0,
			SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("AvailableCursorModes", "u", on_prop_u32, 0,
			SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("version", "u", on_prop_u32, 0,
			SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_VTABLE_END
};

static const sd_bus_vtable screenshot_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Screenshot", "ossa{sv}", "ua{sv}",
			on_screenshot, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_PROPERTY("version", "u", on_prop_u32, 0,
			SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_VTABLE_END
};

static int on_bus_fd(int fd, uint32_t mask, void *data)
{
	(void)fd;
	(void)mask;
	struct il_screencast *sc = data;
	while (sc->bus && sd_bus_process(sc->bus, NULL) > 0) {
	}
	if (sc->bus) {
		if (sc->bus) {
		sd_bus_flush(sc->bus);
	}
	}
	return 0;
}

bool il_screencast_init(struct il_screencast *sc, struct il_server *server)
{
	memset(sc, 0, sizeof(*sc));
	sc->server = server;
	sc->pw_node_id = SPA_ID_INVALID;
	refresh_display_geometry(sc);

	pw_init(NULL, NULL);
	sc->pw_loop = pw_loop_new(NULL);
	if (sc->pw_loop) {
		sc->pw_context = pw_context_new(sc->pw_loop, NULL, 0);
	}
	if (sc->pw_context) {
		sc->pw_core = pw_context_connect(sc->pw_context, NULL, 0);
	}
	if (sc->pw_core && sc->pw_loop) {
		int pfd = pw_loop_get_fd(sc->pw_loop);
		if (pfd >= 0) {
			sc->pw_ev = wl_event_loop_add_fd(server->wl_event_loop,
					pfd, WL_EVENT_READABLE, on_pw_fd, sc);
		}
		sc->frame_timer = wl_event_loop_add_timer(
				server->wl_event_loop, on_frame_timer, sc);
		pump_pipewire(sc);
	} else {
		wlr_log(WLR_ERROR, "Screencast PipeWire connection failed");
	}

	if (sd_bus_open_user(&sc->bus) >= 0 && sc->bus) {
		sd_bus_add_object_vtable(sc->bus, &sc->portal_slot,
				SCREENCAST_OBJ_PATH,
				"org.freedesktop.impl.portal.ScreenCast",
				screencast_vtable, sc);
		sd_bus_add_object_vtable(sc->bus, &sc->screenshot_slot,
				SCREENCAST_OBJ_PATH,
				"org.freedesktop.impl.portal.Screenshot",
				screenshot_vtable, sc);
		if (sd_bus_request_name(sc->bus, SCREENCAST_BUS_NAME,
					SD_BUS_NAME_REPLACE_EXISTING) >= 0) {
			sc->has_bus_name = true;
		}
		int bfd = sd_bus_get_fd(sc->bus);
		if (bfd >= 0) {
			sc->bus_ev = wl_event_loop_add_fd(server->wl_event_loop,
					bfd, WL_EVENT_READABLE, on_bus_fd, sc);
		}
		while (sd_bus_process(sc->bus, NULL) > 0) {
		}
		if (sc->bus) {
		sd_bus_flush(sc->bus);
	}
		wlr_log(WLR_INFO, "Screencast portal backend %s (%s)",
				SCREENCAST_BUS_NAME,
				sc->has_bus_name ? "ready" : "bus name unavailable");
	} else {
		wlr_log(WLR_ERROR, "Screencast failed to open user D-Bus session");
	}

	return true;
}

void il_screencast_fini(struct il_screencast *sc)
{
	finish_pending_screenshot_error(sc);
	close_session(sc);

	if (sc->frame_timer) {
		wl_event_source_remove(sc->frame_timer);
		sc->frame_timer = NULL;
	}
	if (sc->pw_ev) {
		wl_event_source_remove(sc->pw_ev);
		sc->pw_ev = NULL;
	}
	if (sc->pw_core) {
		pw_core_disconnect(sc->pw_core);
		sc->pw_core = NULL;
	}
	if (sc->pw_context) {
		pw_context_destroy(sc->pw_context);
		sc->pw_context = NULL;
	}
	if (sc->pw_loop) {
		pw_loop_destroy(sc->pw_loop);
		sc->pw_loop = NULL;
	}

	if (sc->bus_ev) {
		wl_event_source_remove(sc->bus_ev);
		sc->bus_ev = NULL;
	}
	if (sc->portal_slot) {
		sd_bus_slot_unref(sc->portal_slot);
		sc->portal_slot = NULL;
	}
	if (sc->screenshot_slot) {
		sd_bus_slot_unref(sc->screenshot_slot);
		sc->screenshot_slot = NULL;
	}
	if (sc->bus) {
		sd_bus_unref(sc->bus);
		sc->bus = NULL;
	}

	drop_gpu_buf(sc);
	free(sc->frame_pixels);
	sc->frame_pixels = NULL;
	sc->frame_pixels_cap = 0;
}

bool il_screencast_needs_capture(const struct il_screencast *sc)
{
	return sc && (sc->streaming || sc->pending_screenshot != NULL);
}

static bool ensure_capture_buffers(struct il_screencast *sc,
		struct wlr_output *wlr_output, int w, int h)
{
	size_t need = (size_t)w * (size_t)h * 4;
	if (need > sc->frame_pixels_cap) {
		uint8_t *p = realloc(sc->frame_pixels, need);
		if (!p) {
			return false;
		}
		sc->frame_pixels = p;
		sc->frame_pixels_cap = need;
	}

	if (!sc->gpu_buf || sc->gpu_buf_w != w || sc->gpu_buf_h != h) {
		drop_gpu_buf(sc);
		if (!wlr_output->swapchain) {
			return false;
		}
		sc->gpu_buf = wlr_allocator_create_buffer(
				sc->server->allocator, w, h, &wlr_output->swapchain->format);
		if (!sc->gpu_buf) {
			return false;
		}
		sc->gpu_buf_w = w;
		sc->gpu_buf_h = h;
	}
	return true;
}

void il_screencast_on_output_frame(struct il_screencast *sc,
		struct il_output *output, struct wlr_buffer *src_buffer)
{
	if (!il_screencast_needs_capture(sc) || !output || !output->wlr_output || !src_buffer) {
		return;
	}
	struct wlr_output *wlr_output = output->wlr_output;
	struct wlr_renderer *renderer = sc->server->renderer;
	if (!renderer || !sc->server->allocator) {
		return;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (!sc->pending_screenshot && sc->has_frame &&
	    elapsed_ns(&now, &sc->last_capture) < SCREENCAST_MIN_INTERVAL_NS) {
		sc->dirty = true;
		return;
	}
	sc->dirty = false;

	int vp_w = 0, vp_h = 0;
	il_output_logical_size(output, &vp_w, &vp_h);
	if (vp_w <= 0 || vp_h <= 0) {
		return;
	}

	bool size_changed = (sc->width != vp_w || sc->height != vp_h);
	sc->width = vp_w;
	sc->height = vp_h;
	sc->stride = vp_w * 4;

	if (size_changed && sc->pw_stream) {
		uint8_t buf[512];
		struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
		const struct spa_pod *params[1];
		params[0] = build_video_format(&b, sc->width, sc->height);
		pw_stream_update_params(sc->pw_stream, params, 1);
	}

	if (!ensure_capture_buffers(sc, wlr_output, vp_w, vp_h)) {
		return;
	}

	struct wlr_texture *src_tex = wlr_texture_from_buffer(renderer, src_buffer);
	if (!src_tex) {
		return;
	}

	struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, sc->gpu_buf, NULL);
	if (!pass) {
		wlr_texture_destroy(src_tex);
		return;
	}

	enum wl_output_transform unrotate = wlr_output_transform_invert(wlr_output->transform);
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = src_tex,
		.dst_box = { .x = 0, .y = 0, .width = vp_w, .height = vp_h },
		.transform = unrotate,
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	bool ok = wlr_render_pass_submit(pass);
	wlr_texture_destroy(src_tex);
	if (!ok) {
		return;
	}

	struct wlr_texture *cap_tex = wlr_texture_from_buffer(renderer, sc->gpu_buf);
	if (!cap_tex) {
		return;
	}

	ok = wlr_texture_read_pixels(cap_tex, &(struct wlr_texture_read_pixels_options){
		.data = sc->frame_pixels,
		.format = DRM_FORMAT_XRGB8888,
		.stride = (uint32_t)sc->stride,
	});
	wlr_texture_destroy(cap_tex);
	if (!ok) {
		wlr_log(WLR_ERROR, "Screencast read_pixels DRM_FORMAT_XRGB8888 failed");
		finish_pending_screenshot_error(sc);
		return;
	}

	sc->has_frame = true;
	sc->last_capture = now;

	if (sc->pending_screenshot) {
		if (!send_screenshot_reply(sc, sc->pending_screenshot)) {
			sd_bus_reply_method_return(sc->pending_screenshot, "ua{sv}", 2, 0);
			if (sc->bus) {
		sd_bus_flush(sc->bus);
	}
		}
		sd_bus_message_unref(sc->pending_screenshot);
		sc->pending_screenshot = NULL;
	}

	if (sc->streaming && sc->pw_stream && pw_stream_is_driving(sc->pw_stream)) {
		pw_stream_trigger_process(sc->pw_stream);
		pump_pipewire(sc);
	}
}
