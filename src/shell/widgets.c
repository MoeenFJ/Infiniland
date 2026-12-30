#include "infiniland/widgets.h"
#include "infiniland/aquarium_widget.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/network_panel.h"
#include "infiniland/notif_widget.h"
#include "infiniland/output.h"
#include "infiniland/progress_widget.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/system.h"
#include "infiniland/weather_widget.h"

#include <cairo.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define WIDGET_POLL_MS        1000
#define MEDIA_POLL_DIV        2
#define MEDIA_DBUS_TIMEOUT_US 500000ULL /* 500 ms max per D-Bus call */
#define MEDIA_META_FALLBACK_MS 10000LL  /* 10 s safety refresh if player skips PropertiesChanged */
#define MEDIA_ART_SIZE        256

/* ---- Helper API handed to all widgets (including external .so plugins) ---- */

static void api_draw_rect(struct wlr_render_pass *pass, struct il_output *out,
		double x, double y, double w, double h, struct il_color col)
{
	il_render_add_rect(pass, out->wlr_output, x, y, w, h, il_wlr_col(col));
}

static void api_draw_rounded_rect(struct wlr_render_pass *pass, struct il_output *out,
		double x, double y, double w, double h, double r, struct il_color col)
{
	il_render_add_rounded_rect(pass, out->wlr_output, x, y, w, h, r, il_wlr_col(col));
}

static void api_draw_rounded_outline(struct wlr_render_pass *pass, struct il_output *out,
		double x, double y, double w, double h, double r, double t, struct il_color col)
{
	il_render_add_rounded_outline(pass, out->wlr_output, x, y, w, h, r, t, il_wlr_col(col));
}

static void api_draw_shadow(struct wlr_render_pass *pass, struct il_output *out,
		double x, double y, double w, double h, double r, float strength)
{
	il_render_add_shadow(pass, out->wlr_output, x, y, w, h, r, strength);
}

static void api_draw_pill(struct wlr_render_pass *pass, struct il_output *out,
		double x, double y, double w, double h)
{
	const struct il_theme *th = &out->server->config.theme;
	double r = fmin(out->server->config.corner_radius, h * 0.45);
	il_render_add_shadow(pass, out->wlr_output, x, y, w, h, r, 0.55f);
	il_render_add_rounded_rect(pass, out->wlr_output, x, y, w, h, r, il_wlr_col(th->surface));
	il_render_add_rounded_outline(pass, out->wlr_output, x, y, w, h, r, 1.0, il_wlr_col(th->border));
}

static void api_draw_text(struct wlr_render_pass *pass, struct il_output *out,
		const char *text, double x, double y, double size, double max_w, struct il_color col)
{
	il_font_draw(pass, out->wlr_output, text, x, y, size, max_w, il_wlr_col(col));
}

static void api_draw_text_bold(struct wlr_render_pass *pass, struct il_output *out,
		const char *text, double x, double y, double size, double max_w, struct il_color col)
{
	il_font_draw_bold(pass, out->wlr_output, text, x, y, size, max_w, il_wlr_col(col));
}

static double api_measure_text(const char *text, double size)
{
	return il_font_measure_width(text, size);
}

static double api_measure_text_bold(const char *text, double size)
{
	return il_font_measure_width_bold(text, size);
}

static double api_line_height(double size)
{
	return il_font_line_height(size);
}

static void api_draw_texture(struct wlr_render_pass *pass, struct il_output *out,
		struct wlr_texture *tex, double x, double y, double w, double h, float alpha)
{
	if (!tex) return;
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = tex,
		.src_box = { 0, 0, tex->width, tex->height },
		.dst_box = il_render_to_buffer_box(out->wlr_output, x, y, w, h),
		.clip = il_render_current_clip(),
		.transform = out->wlr_output->transform,
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		.alpha = (alpha < 0.999f) ? &alpha : NULL,
	});
}

static const struct il_widget_api g_widget_api = {
	.draw_rect = api_draw_rect,
	.draw_rounded_rect = api_draw_rounded_rect,
	.draw_rounded_outline = api_draw_rounded_outline,
	.draw_shadow = api_draw_shadow,
	.draw_pill = api_draw_pill,
	.draw_text = api_draw_text,
	.draw_text_bold = api_draw_text_bold,
	.measure_text = api_measure_text,
	.measure_text_bold = api_measure_text_bold,
	.line_height = api_line_height,
	.draw_texture = api_draw_texture,
};

/* ---- MPRIS2 Media Control Built-in Widget (async worker thread) ---- */

struct media_worker_ctx {
	struct sd_bus *bus;
	struct sd_bus_slot *slot_props;
	struct sd_bus_slot *slot_owner;
	char bus_name[192];
	char title[192];
	char artist[160];
	char *art_url;
	uint64_t art_hash;
	size_t art_len;
	uint64_t decoded_art_hash;
	size_t decoded_art_len;
	bool has_player;
	bool playing;
	bool need_scan;
	bool need_meta;
	int64_t last_meta_ms;
};

static int64_t media_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static uint64_t fnv1a_hash(const char *s, size_t n)
{
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < n; i++) {
		h ^= (uint8_t)s[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static void media_free_art_tex(struct il_media_state *m)
{
	if (m->art_tex) {
		wlr_texture_destroy(m->art_tex);
		m->art_tex = NULL;
	}
}

static void mw_free_url(struct media_worker_ctx *w)
{
	free(w->art_url);
	w->art_url = NULL;
	w->art_hash = 0;
	w->art_len = 0;
}

static bool decode_url_path(const char *url, char *out, size_t sz)
{
	if (strncmp(url, "file://", 7) != 0) {
		return false;
	}
	const char *p = url + 7;
	size_t oi = 0;
	while (*p && oi + 1 < sz) {
		if (*p == '%' && p[1] && p[2]) {
			char hx[3] = { p[1], p[2], '\0' };
			char *end = NULL;
			long v = strtol(hx, &end, 16);
			if (end == hx + 2) {
				out[oi++] = (char)v;
				p += 3;
				continue;
			}
		}
		out[oi++] = *p++;
	}
	out[oi] = '\0';
	return oi > 0;
}

static uint32_t *build_rounded_art_argb_from_rgba(const uint8_t *src, int sw, int sh,
		int stride, int nch, bool is_bgra_premul, int *out_w, int *out_h)
{
	if (!src || sw <= 0 || sh <= 0 || nch < 3) {
		return NULL;
	}
	int tw = MEDIA_ART_SIZE;
	int th = MEDIA_ART_SIZE;
	uint32_t *argb = malloc((size_t)tw * (size_t)th * 4);
	if (!argb) {
		return NULL;
	}

	int side = (sw < sh) ? sw : sh;
	double ox = (double)(sw - side) * 0.5;
	double oy = (double)(sh - side) * 0.5;
	double rad = fmin(14.0, (double)tw * 0.08);

	for (int y = 0; y < th; y++) {
		double sy_f = oy + ((double)y + 0.5) * (double)side / (double)th - 0.5;
		int sy0 = (int)floor(sy_f);
		if (sy0 < 0) sy0 = 0;
		if (sy0 >= sh) sy0 = sh - 1;
		int sy1 = (sy0 + 1 < sh) ? (sy0 + 1) : sy0;
		double fy = sy_f - (double)sy0;
		if (fy < 0.0) fy = 0.0;
		if (fy > 1.0) fy = 1.0;

		const uint8_t *row0 = src + sy0 * stride;
		const uint8_t *row1 = src + sy1 * stride;

		for (int x = 0; x < tw; x++) {
			double sx_f = ox + ((double)x + 0.5) * (double)side / (double)tw - 0.5;
			int sx0 = (int)floor(sx_f);
			if (sx0 < 0) sx0 = 0;
			if (sx0 >= sw) sx0 = sw - 1;
			int sx1 = (sx0 + 1 < sw) ? (sx0 + 1) : sx0;
			double fx = sx_f - (double)sx0;
			if (fx < 0.0) fx = 0.0;
			if (fx > 1.0) fx = 1.0;

			const uint8_t *p00 = row0 + sx0 * nch;
			const uint8_t *p10 = row0 + sx1 * nch;
			const uint8_t *p01 = row1 + sx0 * nch;
			const uint8_t *p11 = row1 + sx1 * nch;

			double c[4];
			double w00 = (1.0 - fx) * (1.0 - fy);
			double w10 = fx * (1.0 - fy);
			double w01 = (1.0 - fx) * fy;
			double w11 = fx * fy;
			for (int k = 0; k < 3; k++) {
				int idx = is_bgra_premul ? (2 - k) : k;
				c[k] = p00[idx] * w00 + p10[idx] * w10 + p01[idx] * w01 + p11[idx] * w11;
			}
			c[3] = (nch >= 4)
				? (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11)
				: 255.0;

			double qx = fmax(0.0, fabs((double)x + 0.5 - (double)tw * 0.5) - ((double)tw * 0.5 - rad));
			double qy = fmax(0.0, fabs((double)y + 0.5 - (double)th * 0.5) - ((double)th * 0.5 - rad));
			double sdf = hypot(qx, qy) - rad;
			double mask = 1.0;
			if (sdf > 0.5) mask = 0.0;
			else if (sdf > -0.5) mask = 0.5 - sdf;

			uint8_t a = (uint8_t)llround(c[3] * mask);
			uint8_t rp, gp, bp;
			if (is_bgra_premul) {
				rp = (uint8_t)llround(c[0] * mask);
				gp = (uint8_t)llround(c[1] * mask);
				bp = (uint8_t)llround(c[2] * mask);
			} else {
				rp = (uint8_t)llround((c[0] * a) / 255.0);
				gp = (uint8_t)llround((c[1] * a) / 255.0);
				bp = (uint8_t)llround((c[2] * a) / 255.0);
			}
			argb[y * tw + x] = ((uint32_t)a << 24) |
			                   ((uint32_t)rp << 16) |
			                   ((uint32_t)gp << 8) |
			                   (uint32_t)bp;
		}
	}
	*out_w = tw;
	*out_h = th;
	return argb;
}

struct png_mem_reader {
	const uint8_t *data;
	size_t len;
	size_t pos;
};

static cairo_status_t png_read_mem(void *closure, unsigned char *dst, unsigned int len)
{
	struct png_mem_reader *r = closure;
	if (r->pos + len > r->len) {
		return CAIRO_STATUS_READ_ERROR;
	}
	memcpy(dst, r->data + r->pos, len);
	r->pos += len;
	return CAIRO_STATUS_SUCCESS;
}

static bool is_png_magic(const uint8_t *buf, size_t len)
{
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
	return len >= 8 && memcmp(buf, sig, 8) == 0;
}

static uint32_t *decode_png_bytes(const uint8_t *buf, size_t len, int *out_w, int *out_h)
{
	struct png_mem_reader rd = { .data = buf, .len = len, .pos = 0 };
	cairo_surface_t *surf = cairo_image_surface_create_from_png_stream(png_read_mem, &rd);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surf);
		return NULL;
	}
	cairo_surface_flush(surf);
	uint32_t *argb = build_rounded_art_argb_from_rgba(
			cairo_image_surface_get_data(surf),
			cairo_image_surface_get_width(surf),
			cairo_image_surface_get_height(surf),
			cairo_image_surface_get_stride(surf),
			4, true, out_w, out_h);
	cairo_surface_destroy(surf);
	return argb;
}

static uint32_t *decode_pixbuf_to_argb(GdkPixbuf *pb, int *out_w, int *out_h)
{
	if (!pb) {
		return NULL;
	}
	return build_rounded_art_argb_from_rgba(
			gdk_pixbuf_get_pixels(pb),
			gdk_pixbuf_get_width(pb),
			gdk_pixbuf_get_height(pb),
			gdk_pixbuf_get_rowstride(pb),
			gdk_pixbuf_get_n_channels(pb),
			false, out_w, out_h);
}

static uint32_t *decode_art_url(const char *url, int *out_w, int *out_h)
{
	*out_w = 0;
	*out_h = 0;
	if (!url || !url[0]) {
		return NULL;
	}
	if (strncmp(url, "file://", 7) == 0) {
		char local_path[512];
		if (!decode_url_path(url, local_path, sizeof(local_path))) {
			return NULL;
		}
		/* Fast in-process PNG path avoids spawning Glycin/bwrap */
		size_t plen = strlen(local_path);
		if (plen > 4 && strcasecmp(local_path + plen - 4, ".png") == 0) {
			cairo_surface_t *surf = cairo_image_surface_create_from_png(local_path);
			if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
				cairo_surface_flush(surf);
				uint32_t *argb = build_rounded_art_argb_from_rgba(
						cairo_image_surface_get_data(surf),
						cairo_image_surface_get_width(surf),
						cairo_image_surface_get_height(surf),
						cairo_image_surface_get_stride(surf),
						4, true, out_w, out_h);
				cairo_surface_destroy(surf);
				if (argb) return argb;
			} else {
				cairo_surface_destroy(surf);
			}
		}
		GError *err = NULL;
		GdkPixbuf *raw = gdk_pixbuf_new_from_file(local_path, &err);
		if (!raw) {
			if (err) g_error_free(err);
			return NULL;
		}
		uint32_t *argb = decode_pixbuf_to_argb(raw, out_w, out_h);
		g_object_unref(raw);
		return argb;
	}
	if (strncmp(url, "data:", 5) == 0) {
		const char *b64 = strstr(url, ";base64,");
		if (!b64) {
			return NULL;
		}
		b64 += 8;
		gsize out_len = 0;
		guchar *raw_bytes = g_base64_decode(b64, &out_len);
		if (!raw_bytes || out_len == 0) {
			g_free(raw_bytes);
			return NULL;
		}
		if (is_png_magic(raw_bytes, out_len)) {
			uint32_t *argb = decode_png_bytes(raw_bytes, out_len, out_w, out_h);
			g_free(raw_bytes);
			if (argb) return argb;
			return NULL;
		}
		/* Runs strictly on the background worker thread, never blocking compositor */
		GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
		GError *err = NULL;
		bool ok = gdk_pixbuf_loader_write(loader, raw_bytes, out_len, &err);
		if (ok) {
			ok = gdk_pixbuf_loader_close(loader, &err);
		}
		g_free(raw_bytes);
		if (err) {
			g_error_free(err);
		}
		uint32_t *argb = NULL;
		if (ok) {
			GdkPixbuf *pb = gdk_pixbuf_loader_get_pixbuf(loader);
			if (pb) {
				argb = decode_pixbuf_to_argb(pb, out_w, out_h);
			}
		}
		g_object_unref(loader);
		return argb;
	}
	return NULL;
}

static bool mpris_read_status(struct sd_bus *bus, const char *name, bool *out_playing)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = sd_bus_get_property(bus, name, "/org/mpris/MediaPlayer2",
			"org.mpris.MediaPlayer2.Player", "PlaybackStatus",
			&err, &reply, "s");
	bool ok = false;
	if (r >= 0) {
		const char *st = NULL;
		if (sd_bus_message_read(reply, "s", &st) >= 0 && st) {
			*out_playing = (strcmp(st, "Playing") == 0);
			ok = true;
		}
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
	return ok;
}

static bool mpris_read_metadata(struct sd_bus *bus, struct media_worker_ctx *w)
{
	w->title[0] = '\0';
	w->artist[0] = '\0';
	mw_free_url(w);

	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = sd_bus_get_property(bus, w->bus_name, "/org/mpris/MediaPlayer2",
			"org.mpris.MediaPlayer2.Player", "Metadata",
			&err, &reply, "a{sv}");
	bool ok = (r >= 0);
	if (r >= 0 && sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
		while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
			const char *key = NULL;
			if (sd_bus_message_read(reply, "s", &key) >= 0 && key) {
				if (strcmp(key, "xesam:title") == 0) {
					const char *val = NULL;
					if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
						if (sd_bus_message_read(reply, "s", &val) >= 0 && val) {
							snprintf(w->title, sizeof(w->title), "%s", val);
						}
						sd_bus_message_exit_container(reply);
					} else {
						sd_bus_message_skip(reply, "v");
					}
				} else if (strcmp(key, "mpris:artUrl") == 0) {
					const char *val = NULL;
					if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
						if (sd_bus_message_read(reply, "s", &val) >= 0 && val) {
							size_t vlen = strlen(val);
							if (vlen > 0 && vlen < 4 * 1024 * 1024) {
								mw_free_url(w);
								w->art_url = malloc(vlen + 1);
								if (w->art_url) {
									memcpy(w->art_url, val, vlen + 1);
									w->art_len = vlen;
									w->art_hash = fnv1a_hash(val, vlen);
								}
							}
						}
						sd_bus_message_exit_container(reply);
					} else {
						sd_bus_message_skip(reply, "v");
					}
				} else if (strcmp(key, "xesam:artist") == 0) {
					if (sd_bus_message_enter_container(reply, 'v', "as") >= 0) {
						if (sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
							const char *val = NULL;
							if (sd_bus_message_read(reply, "s", &val) > 0 && val) {
								snprintf(w->artist, sizeof(w->artist), "%s", val);
							}
							sd_bus_message_exit_container(reply);
						}
						sd_bus_message_exit_container(reply);
					} else {
						sd_bus_message_skip(reply, "v");
					}
				} else {
					sd_bus_message_skip(reply, "v");
				}
			}
			sd_bus_message_exit_container(reply);
		}
		sd_bus_message_exit_container(reply);
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
	return ok;
}

static int on_mpris_props_changed(sd_bus_message *msg, void *userdata, sd_bus_error *err)
{
	(void)err;
	struct media_worker_ctx *w = userdata;
	const char *iface = NULL;
	if (sd_bus_message_read(msg, "s", &iface) < 0 || !iface) {
		w->need_scan = true;
		w->need_meta = true;
		return 0;
	}
	if (strcmp(iface, "org.mpris.MediaPlayer2.Player") != 0) {
		return 0;
	}
	w->need_scan = true;
	if (sd_bus_message_enter_container(msg, 'a', "{sv}") >= 0) {
		while (sd_bus_message_enter_container(msg, 'e', "sv") > 0) {
			const char *key = NULL;
			if (sd_bus_message_read(msg, "s", &key) >= 0 && key) {
				if (strcmp(key, "Metadata") == 0) {
					w->need_meta = true;
				}
			}
			sd_bus_message_skip(msg, "v");
			sd_bus_message_exit_container(msg);
		}
		sd_bus_message_exit_container(msg);
	}
	if (sd_bus_message_enter_container(msg, 'a', "s") >= 0) {
		const char *inv = NULL;
		while (sd_bus_message_read(msg, "s", &inv) > 0 && inv) {
			if (strcmp(inv, "Metadata") == 0) {
				w->need_meta = true;
			}
		}
		sd_bus_message_exit_container(msg);
	}
	return 0;
}

static int on_mpris_name_owner(sd_bus_message *msg, void *userdata, sd_bus_error *err)
{
	(void)err;
	struct media_worker_ctx *w = userdata;
	const char *name = NULL;
	if (sd_bus_message_read(msg, "s", &name) >= 0 && name &&
	    strncmp(name, "org.mpris.MediaPlayer2.", 23) == 0) {
		w->need_scan = true;
		w->need_meta = true;
	}
	return 0;
}

static void mw_close_bus(struct media_worker_ctx *w)
{
	if (w->slot_props) {
		sd_bus_slot_unref(w->slot_props);
		w->slot_props = NULL;
	}
	if (w->slot_owner) {
		sd_bus_slot_unref(w->slot_owner);
		w->slot_owner = NULL;
	}
	if (w->bus) {
		sd_bus_flush_close_unref(w->bus);
		w->bus = NULL;
	}
}

static bool mw_ensure_bus(struct media_worker_ctx *w)
{
	if (w->bus) {
		return true;
	}
	if (sd_bus_open_user(&w->bus) < 0 || !w->bus) {
		w->bus = NULL;
		return false;
	}
	/* Hard cap on every D-Bus round-trip so a hung player cannot stall polling */
	sd_bus_set_method_call_timeout(w->bus, MEDIA_DBUS_TIMEOUT_US);
	sd_bus_add_match(w->bus, &w->slot_props,
			"type='signal',interface='org.freedesktop.DBus.Properties',"
			"member='PropertiesChanged',path='/org/mpris/MediaPlayer2'",
			on_mpris_props_changed, w);
	sd_bus_add_match(w->bus, &w->slot_owner,
			"type='signal',sender='org.freedesktop.DBus',"
			"interface='org.freedesktop.DBus',member='NameOwnerChanged'",
			on_mpris_name_owner, w);
	w->need_meta = true;
	return true;
}

static void mw_publish(struct il_media_state *m, const struct media_worker_ctx *w,
		bool art_changed, uint32_t *art_pixels, int art_w, int art_h)
{
	pthread_mutex_lock(&m->mu);
	m->pending.has_player = w->has_player;
	m->pending.playing = w->playing;
	snprintf(m->pending.bus_name, sizeof(m->pending.bus_name), "%s", w->bus_name);
	snprintf(m->pending.title, sizeof(m->pending.title), "%s", w->title);
	snprintf(m->pending.artist, sizeof(m->pending.artist), "%s", w->artist);
	if (art_changed) {
		free(m->pending.art_pixels);
		m->pending.art_pixels = art_pixels;
		m->pending.art_w = art_w;
		m->pending.art_h = art_h;
		m->pending.art_changed = true;
	}
	m->pending_ready = true;
	int wfd = m->wake_pipe_w;
	pthread_mutex_unlock(&m->mu);

	if (wfd >= 0) {
		char b = 1;
		ssize_t ignored = write(wfd, &b, 1);
		(void)ignored;
	}
}

static void mw_poll_once(struct il_media_state *m, struct media_worker_ctx *w)
{
	if (!mw_ensure_bus(w)) {
		return;
	}
	/* Drain any pending PropertiesChanged / NameOwnerChanged signals */
	while (sd_bus_process(w->bus, NULL) > 0) {
	}

	char prev_bus[192], prev_title[192], prev_artist[160];
	bool prev_playing = w->playing;
	bool prev_has = w->has_player;
	snprintf(prev_bus, sizeof(prev_bus), "%s", w->bus_name);
	snprintf(prev_title, sizeof(prev_title), "%s", w->title);
	snprintf(prev_artist, sizeof(prev_artist), "%s", w->artist);

	char first_name[192] = {0};
	char playing_name[192] = {0};
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = sd_bus_call_method(w->bus, "org.freedesktop.DBus",
			"/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames",
			&err, &reply, "");
	if (r < 0) {
		sd_bus_error_free(&err);
		sd_bus_message_unref(reply);
		if (r == -ECONNRESET || r == -ENOTCONN || r == -EPIPE || r == -EBADF) {
			mw_close_bus(w);
		}
		return;
	}
	if (sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
		const char *nm = NULL;
		while (sd_bus_message_read(reply, "s", &nm) > 0 && nm) {
			if (strncmp(nm, "org.mpris.MediaPlayer2.", 23) == 0) {
				if (!first_name[0]) {
					snprintf(first_name, sizeof(first_name), "%s", nm);
				}
				bool pl = false;
				if (mpris_read_status(w->bus, nm, &pl) && pl && !playing_name[0]) {
					snprintf(playing_name, sizeof(playing_name), "%s", nm);
				}
			}
		}
		sd_bus_message_exit_container(reply);
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);

	const char *chosen = playing_name[0] ? playing_name : first_name;
	bool art_changed = false;
	uint32_t *art_pixels = NULL;
	int art_w = 0, art_h = 0;

	if (!chosen[0]) {
		w->has_player = false;
		w->bus_name[0] = '\0';
		w->title[0] = '\0';
		w->artist[0] = '\0';
		w->playing = false;
		mw_free_url(w);
		if (w->decoded_art_hash != 0 || w->decoded_art_len != 0) {
			w->decoded_art_hash = 0;
			w->decoded_art_len = 0;
			art_changed = true;
		}
		w->need_meta = false;
	} else {
		bool player_changed = (!prev_has || strcmp(chosen, prev_bus) != 0);
		w->has_player = true;
		snprintf(w->bus_name, sizeof(w->bus_name), "%s", chosen);
		w->playing = (playing_name[0] != '\0');
		if (!w->playing) {
			mpris_read_status(w->bus, w->bus_name, &w->playing);
		}

		int64_t now = media_now_ms();
		bool meta_due = player_changed || w->need_meta ||
		                (now - w->last_meta_ms >= MEDIA_META_FALLBACK_MS);
		if (meta_due) {
			if (mpris_read_metadata(w->bus, w)) {
				w->last_meta_ms = now;
				w->need_meta = false;
			}
			if (w->art_len != w->decoded_art_len || w->art_hash != w->decoded_art_hash) {
				w->decoded_art_hash = w->art_hash;
				w->decoded_art_len = w->art_len;
				if (w->art_url && w->art_len > 0) {
					art_pixels = decode_art_url(w->art_url, &art_w, &art_h);
				}
				art_changed = true;
			}
		}
	}
	w->need_scan = false;

	bool changed = art_changed ||
	               (prev_has != w->has_player) ||
	               (prev_playing != w->playing) ||
	               (strcmp(prev_bus, w->bus_name) != 0) ||
	               (strcmp(prev_title, w->title) != 0) ||
	               (strcmp(prev_artist, w->artist) != 0);
	if (changed) {
		mw_publish(m, w, art_changed, art_pixels, art_w, art_h);
	} else {
		free(art_pixels);
	}
}

static void *media_worker_main(void *arg)
{
	struct il_media_state *m = arg;
	struct media_worker_ctx w;
	memset(&w, 0, sizeof(w));

	for (;;) {
		char method[32] = {0};
		bool do_poll = false;

		pthread_mutex_lock(&m->mu);
		while (!m->stop && !m->req_poll && !m->req_method[0]) {
			pthread_cond_wait(&m->cond, &m->mu);
		}
		if (m->stop) {
			pthread_mutex_unlock(&m->mu);
			break;
		}
		if (m->req_method[0]) {
			snprintf(method, sizeof(method), "%s", m->req_method);
			m->req_method[0] = '\0';
		}
		if (m->req_poll) {
			do_poll = true;
			m->req_poll = false;
		}
		pthread_mutex_unlock(&m->mu);

		if (method[0] && mw_ensure_bus(&w) && w.bus_name[0]) {
			sd_bus_error err = SD_BUS_ERROR_NULL;
			sd_bus_message *reply = NULL;
			sd_bus_call_method(w.bus, w.bus_name, "/org/mpris/MediaPlayer2",
					"org.mpris.MediaPlayer2.Player", method,
					&err, &reply, "");
			sd_bus_error_free(&err);
			sd_bus_message_unref(reply);
			w.need_meta = true;
			w.need_scan = true;
			if (strcmp(method, "Next") == 0 || strcmp(method, "Previous") == 0) {
				struct timespec ts = { .tv_sec = 0, .tv_nsec = 80 * 1000 * 1000 };
				nanosleep(&ts, NULL);
			}
			do_poll = true;
		}

		if (do_poll) {
			mw_poll_once(m, &w);
		}
	}

	mw_free_url(&w);
	mw_close_bus(&w);
	return NULL;
}

static int on_media_wake(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_server *server = data;
	struct il_media_state *m = &server->widgets.media;

	char drain[64];
	while (read(fd, drain, sizeof(drain)) > 0) {
	}

	struct il_media_snapshot snap;
	bool have = false;
	pthread_mutex_lock(&m->mu);
	if (m->pending_ready) {
		snap = m->pending;
		m->pending.art_changed = false;
		m->pending.art_pixels = NULL;
		m->pending.art_w = 0;
		m->pending.art_h = 0;
		m->pending_ready = false;
		have = true;
	}
	pthread_mutex_unlock(&m->mu);

	if (!have) {
		return 0;
	}
	m->has_player = snap.has_player;
	m->playing = snap.playing;
	snprintf(m->bus_name, sizeof(m->bus_name), "%s", snap.bus_name);
	snprintf(m->title, sizeof(m->title), "%s", snap.title);
	snprintf(m->artist, sizeof(m->artist), "%s", snap.artist);

	if (snap.art_changed) {
		media_free_art_tex(m);
		if (snap.art_pixels && snap.art_w > 0 && snap.art_h > 0 && server->renderer) {
			m->art_tex = wlr_texture_from_pixels(server->renderer, DRM_FORMAT_ARGB8888,
					(uint32_t)(snap.art_w * 4), (uint32_t)snap.art_w,
					(uint32_t)snap.art_h, snap.art_pixels);
		}
		free(snap.art_pixels);
	}
	if (il_server_hud_visible(server)) {
		il_outputs_damage_all(server);
	}
	return 0;
}

static void media_request_poll(struct il_media_state *m)
{
	if (!m->worker_started) {
		return;
	}
	pthread_mutex_lock(&m->mu);
	m->req_poll = true;
	pthread_cond_signal(&m->cond);
	pthread_mutex_unlock(&m->mu);
}

void il_widgets_media_action(struct il_server *server, const char *method)
{
	struct il_media_state *m = &server->widgets.media;
	if (!m->worker_started || !method || !method[0]) {
		return;
	}
	pthread_mutex_lock(&m->mu);
	snprintf(m->req_method, sizeof(m->req_method), "%s", method);
	m->req_poll = true;
	pthread_cond_signal(&m->cond);
	pthread_mutex_unlock(&m->mu);
}

static void widget_media_render(struct il_widget_ctx *ctx, struct wlr_render_pass *pass,
		struct il_output *out, double x, double y, double w, double h)
{
	const struct il_theme *th = ctx->theme;
	const struct il_media_state *m = &ctx->server->widgets.media;
	const struct il_widget_api *a = ctx->api;
	double cr = fmin(ctx->server->config.corner_radius, fmin(w, h) * 0.25);

	/* Square rounded cover card with shadow */
	a->draw_shadow(pass, out, x, y, w, h, cr, 0.72f);
	a->draw_rounded_rect(pass, out, x, y, w, h, cr, th->surface);

	if (m->art_tex) {
		a->draw_texture(pass, out, m->art_tex, x, y, w, h, 1.0f);
	} else {
		double mw = a->measure_text("♪", 4.8);
		a->draw_text_bold(pass, out, "♪",
				x + (w - mw) * 0.5, y + h * 0.34, 4.8, w - 20.0,
				(struct il_color){th->accent.r, th->accent.g, th->accent.b, 0.55f});
	}

	/* Top translucent pill scrim + track title / artist directly over cover image */
	struct il_color scrim_bg = {0.04f, 0.05f, 0.08f, 0.72f};
	struct il_color fg_light = {0.96f, 0.97f, 1.0f, 1.0f};
	struct il_color fg_sub   = {0.78f, 0.82f, 0.88f, 0.95f};
	if (m->art_tex) {
		a->draw_rounded_rect(pass, out, x + 8.0, y + 8.0, w - 16.0, 44.0, 9.0, scrim_bg);
	} else {
		scrim_bg = th->surface_alt;
		fg_light = th->fg;
		fg_sub = th->fg_muted;
		a->draw_rounded_rect(pass, out, x + 8.0, y + 8.0, w - 16.0, 44.0, 9.0, scrim_bg);
	}
	const char *title = (m->has_player && m->title[0]) ? m->title
		: (m->has_player ? "Media Player" : "No media playing");
	const char *artist = (m->has_player && m->artist[0]) ? m->artist
		: (m->has_player ? (m->playing ? "Playing" : "Paused") : "Play music or video");
	a->draw_text_bold(pass, out, title, x + 16.0, y + 14.0, 1.45, w - 32.0, fg_light);
	a->draw_text(pass, out, artist, x + 16.0, y + 32.0, 1.2, w - 32.0, fg_sub);

	/* Bottom controls overlaid directly on cover image */
	double btn_h = 34.0, btn_gap = 8.0;
	double pad_x = 10.0;
	double btn_w = (w - pad_x * 2.0 - btn_gap * 2.0) / 3.0;
	double by = y + h - btn_h - 10.0;
	const char *lbls[3] = { "⏮", m->playing ? "⏸" : "▶", "⏭" };
	for (int i = 0; i < 3; i++) {
		double bx = x + pad_x + (double)i * (btn_w + btn_gap);
		bool mid = (i == 1);
		struct il_color bbg = mid
			? (struct il_color){th->accent.r, th->accent.g, th->accent.b, 0.90f}
			: (m->art_tex ? (struct il_color){0.06f, 0.07f, 0.11f, 0.78f} : th->surface_alt);
		struct il_color bfg = mid ? th->accent_fg : (m->art_tex ? fg_light : th->fg);
		struct il_color bbd = mid ? th->accent_border : th->border_strong;
		a->draw_rounded_rect(pass, out, bx, by, btn_w, btn_h, 10.0, bbg);
		a->draw_rounded_outline(pass, out, bx, by, btn_w, btn_h, 10.0, 1.0, bbd);
		double lw = a->measure_text(lbls[i], 1.55);
		a->draw_text_bold(pass, out, lbls[i],
				bx + (btn_w - lw) * 0.5, by + 8.5, 1.55, btn_w - 6.0, bfg);
	}

	a->draw_rounded_outline(pass, out, x, y, w, h, cr, 1.2, th->border);
}

static bool widget_media_tap(struct il_server *server, void *user_data,
		double lx, double ly, double w, double h)
{
	(void)user_data;
	double btn_h = 34.0, btn_gap = 8.0;
	double pad_x = 10.0;
	double btn_w = (w - pad_x * 2.0 - btn_gap * 2.0) / 3.0;
	double by = h - btn_h - 10.0;
	if (ly < by - 8.0 || ly > h) {
		return true;
	}
	if (lx >= pad_x && lx <= pad_x + btn_w) {
		il_widgets_media_action(server, "Previous");
		return true;
	}
	if (lx >= pad_x + btn_w + btn_gap && lx <= pad_x + btn_w * 2.0 + btn_gap) {
		il_widgets_media_action(server, "PlayPause");
		return true;
	}
	if (lx >= pad_x + (btn_w + btn_gap) * 2.0 && lx <= w - pad_x) {
		il_widgets_media_action(server, "Next");
		return true;
	}
	return true;
}

/* ---- Built-in descriptor table (legacy HUD widgets are rendered by render.c at slot pos) ---- */

static const struct il_widget_desc g_builtins[] = {
	{ IL_WIDGET_API_VERSION, "clock",     "Clock & Date",        true,  216, 26, IL_WIDGET_CENTER, 16,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "cpu",       "CPU Monitor",         true,  104, 26, 16,               16,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "ram",       "RAM Monitor",         true,  144, 26, 128,              16,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "battery",   "Battery & Stylus",    true,  152, 26, -16,              16,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "caffeine",  "Caffeine Mode",       true,  58,  26, -176,             16,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "controls",  "Volume & Brightness", true,  212, 64, -16,              48,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "wifi",      "Wi-Fi & VPN",         true,  212, 30, -16,              120, NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "bluetooth", "Bluetooth",           true,  212, 30, -16,              160, NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "islands",   "Spatial Islands",     true,  88,  24, 16,               48,  NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "minimap",   "Minimap",             true,  168, 112,-16,              -16, NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "toolbar",   "Utility Toolbar",     true,  330, 42, 16,               -16, NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "dock",      "Pinned Apps Dock",    true,  380, 50, IL_WIDGET_CENTER, -16, NULL, NULL, NULL, NULL, NULL, NULL },
	{ IL_WIDGET_API_VERSION, "media",     "Media Controls",      true,  212, 212,-16,              200, NULL, NULL, NULL, widget_media_render, widget_media_tap, NULL },
};

/* ---- Config load/save (~/.config/infiniland/widgets.conf) ---- */

static char *trim_ws(char *s)
{
	while (*s && isspace((unsigned char)*s)) s++;
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
	return s;
}

static struct il_widget_slot *find_slot(struct il_widgets *ws, const char *id)
{
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && strcmp(ws->slots[i].desc->id, id) == 0) {
			return &ws->slots[i];
		}
	}
	return NULL;
}

bool il_widgets_load_config(struct il_widgets *ws)
{
	if (!ws->conf_path[0]) {
		return false;
	}
	FILE *fp = fopen(ws->conf_path, "r");
	if (!fp) {
		return false;
	}
	char line[256];
	while (fgets(line, sizeof(line), fp)) {
		char *s = trim_ws(line);
		if (!s[0] || s[0] == '#' || s[0] == '[') continue;
		if (strncmp(s, "widget.", 7) != 0) continue;
		char *eq = strchr(s + 7, '=');
		if (!eq) continue;
		*eq = '\0';
		char *id = trim_ws(s + 7);
		char *val = trim_ws(eq + 1);
		struct il_widget_slot *slot = find_slot(ws, id);
		if (!slot) continue;

		int en = slot->enabled ? 1 : 0;
		char sx[32] = "default", sy[32] = "default";
		int got = sscanf(val, "%d,%31[^,],%31[^,]", &en, sx, sy);
		if (got >= 1) {
			slot->enabled = (en != 0);
		}
		if (got >= 3 && strcmp(sx, "default") != 0 && strcmp(sy, "default") != 0) {
			slot->has_custom_pos = true;
			slot->x = atof(sx);
			slot->y = atof(sy);
		} else if (got >= 3) {
			slot->has_custom_pos = false;
		}
	}
	fclose(fp);
	return true;
}

bool il_widgets_save_config(const struct il_widgets *ws)
{
	if (!ws->conf_path[0]) {
		return false;
	}
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", ws->conf_path);
	FILE *fp = fopen(tmp, "w");
	if (!fp) {
		return false;
	}
	fprintf(fp, "# Infiniland widget layout (widget.<id>=enabled,x,y)\n");
	for (size_t i = 0; i < ws->count; i++) {
		const struct il_widget_slot *s = &ws->slots[i];
		if (!s->desc) continue;
		if (s->has_custom_pos) {
			fprintf(fp, "widget.%s=%d,%.1f,%.1f\n",
					s->desc->id, s->enabled ? 1 : 0, s->x, s->y);
		} else {
			fprintf(fp, "widget.%s=%d,default,default\n",
					s->desc->id, s->enabled ? 1 : 0);
		}
	}
	if (fclose(fp) != 0) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, ws->conf_path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

void il_widgets_reset_layout(struct il_widgets *ws)
{
	for (size_t i = 0; i < ws->count; i++) {
		struct il_widget_slot *s = &ws->slots[i];
		if (!s->desc) continue;
		s->enabled = s->desc->default_enabled;
		s->has_custom_pos = false;
		s->x = 0.0;
		s->y = 0.0;
	}
	il_widgets_save_config(ws);
	il_outputs_damage_all(ws->server);
}

/* ---- External C plugin loader (~/.config/infiniland/widgets/ .so files) ---- */

static void load_external_plugins(struct il_widgets *ws, const char *cfg_dir)
{
	char pdir[560];
	snprintf(pdir, sizeof(pdir), "%s/widgets", cfg_dir);
	DIR *dir = opendir(pdir);
	if (!dir) {
		return;
	}
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL && ws->count < IL_WIDGET_MAX) {
		size_t n = strlen(ent->d_name);
		if (n < 4 || strcmp(ent->d_name + n - 3, ".so") != 0) {
			continue;
		}
		char full[820];
		snprintf(full, sizeof(full), "%s/%.240s", pdir, ent->d_name);
		void *dl = dlopen(full, RTLD_LAZY);
		if (!dl) {
			wlr_log(WLR_ERROR, "Failed to load widget plugin %s: %s", full, dlerror());
			continue;
		}
		il_widget_register_fn reg = (il_widget_register_fn)dlsym(dl, "il_widget_register");
		if (!reg) {
			wlr_log(WLR_ERROR, "Widget plugin %s missing il_widget_register", full);
			dlclose(dl);
			continue;
		}
		const struct il_widget_desc *desc = reg();
		if (!desc || desc->api_version != IL_WIDGET_API_VERSION || !desc->id || !desc->name) {
			wlr_log(WLR_ERROR, "Widget plugin %s incompatible ABI", full);
			dlclose(dl);
			continue;
		}
		if (find_slot(ws, desc->id)) {
			dlclose(dl);
			continue;
		}
		struct il_widget_slot *s = &ws->slots[ws->count++];
		memset(s, 0, sizeof(*s));
		s->desc = desc;
		s->dl_handle = dl;
		s->is_builtin = false;
		s->enabled = desc->default_enabled;
		if (desc->init) {
			s->user_data = desc->init(ws->server);
		}
		wlr_log(WLR_INFO, "Loaded widget plugin: %s (%s)", desc->name, desc->id);
	}
	closedir(dir);
}

static int on_widget_poll(void *data)
{
	struct il_widgets *ws = data;
	if (++ws->media.poll_div >= MEDIA_POLL_DIV) {
		ws->media.poll_div = 0;
		if (il_widgets_is_enabled(ws, "media")) {
			media_request_poll(&ws->media);
		}
	}
	wl_event_source_timer_update(ws->poll_timer, WIDGET_POLL_MS);
	return 0;
}

void il_widgets_init(struct il_widgets *ws, struct il_server *server)
{
	memset(ws, 0, sizeof(*ws));
	ws->server = server;
	ws->drag_idx = -1;
	ws->resize_idx = -1;
	ws->active_drag_idx = -1;
	ws->media.wake_pipe_r = -1;
	ws->media.wake_pipe_w = -1;

	const size_t nb = sizeof(g_builtins) / sizeof(g_builtins[0]);
	for (size_t i = 0; i < nb && ws->count < IL_WIDGET_MAX; i++) {
		struct il_widget_slot *s = &ws->slots[ws->count++];
		s->desc = &g_builtins[i];
		s->is_builtin = true;
		s->enabled = g_builtins[i].default_enabled;
	}
	const struct il_widget_desc *const desc_builtins[] = {
		il_weather_widget_desc(),
		il_progress_widget_desc(),
		il_aquarium_widget_desc(),
		il_notif_widget_desc(),
	};
	for (size_t i = 0; i < sizeof(desc_builtins) / sizeof(desc_builtins[0]) && ws->count < IL_WIDGET_MAX; i++) {
		const struct il_widget_desc *wdesc = desc_builtins[i];
		if (!wdesc) continue;
		struct il_widget_slot *s = &ws->slots[ws->count++];
		memset(s, 0, sizeof(*s));
		s->desc = wdesc;
		s->is_builtin = true;
		s->enabled = wdesc->default_enabled;
		if (wdesc->init) {
			s->user_data = wdesc->init(ws->server);
		}
	}

	if (server->config.config_dir[0]) {
		snprintf(ws->conf_path, sizeof(ws->conf_path),
				"%s/widgets.conf", server->config.config_dir);
		load_external_plugins(ws, server->config.config_dir);
	}
	if (!il_widgets_load_config(ws)) {
		il_widgets_save_config(ws);
	} else {
		/* Keep widgets.conf updated with any newly added built-in or .so plugins */
		il_widgets_save_config(ws);
	}

	/* Start async MPRIS2 + art-decoding worker thread with non-blocking wake pipe */
	int fds[2];
	if (pipe(fds) == 0) {
		fcntl(fds[0], F_SETFL, O_NONBLOCK);
		fcntl(fds[0], F_SETFD, FD_CLOEXEC);
		fcntl(fds[1], F_SETFL, O_NONBLOCK);
		fcntl(fds[1], F_SETFD, FD_CLOEXEC);
		ws->media.wake_pipe_r = fds[0];
		ws->media.wake_pipe_w = fds[1];
		ws->media.wake_ev = wl_event_loop_add_fd(server->wl_event_loop,
				ws->media.wake_pipe_r, WL_EVENT_READABLE, on_media_wake, server);
	}
	if (pthread_mutex_init(&ws->media.mu, NULL) == 0 &&
	    pthread_cond_init(&ws->media.cond, NULL) == 0) {
		ws->media.mu_inited = true;
		if (pthread_create(&ws->media.worker_thread, NULL,
				media_worker_main, &ws->media) == 0) {
			ws->media.worker_started = true;
		}
	}

	ws->poll_timer = wl_event_loop_add_timer(server->wl_event_loop, on_widget_poll, ws);
	wl_event_source_timer_update(ws->poll_timer, WIDGET_POLL_MS);
}

void il_widgets_fini(struct il_widgets *ws)
{
	if (ws->poll_timer) {
		wl_event_source_remove(ws->poll_timer);
		ws->poll_timer = NULL;
	}
	if (ws->media.worker_started) {
		pthread_mutex_lock(&ws->media.mu);
		ws->media.stop = true;
		pthread_cond_signal(&ws->media.cond);
		pthread_mutex_unlock(&ws->media.mu);
		pthread_join(ws->media.worker_thread, NULL);
		ws->media.worker_started = false;
	}
	if (ws->media.wake_ev) {
		wl_event_source_remove(ws->media.wake_ev);
		ws->media.wake_ev = NULL;
	}
	if (ws->media.wake_pipe_r >= 0) {
		close(ws->media.wake_pipe_r);
		ws->media.wake_pipe_r = -1;
	}
	if (ws->media.wake_pipe_w >= 0) {
		close(ws->media.wake_pipe_w);
		ws->media.wake_pipe_w = -1;
	}
	if (ws->media.mu_inited) {
		free(ws->media.pending.art_pixels);
		ws->media.pending.art_pixels = NULL;
		pthread_cond_destroy(&ws->media.cond);
		pthread_mutex_destroy(&ws->media.mu);
		ws->media.mu_inited = false;
	}
	media_free_art_tex(&ws->media);
	/* Keep plugin .so mapped at exit so any stray callbacks/threads cannot crash */
	for (size_t i = 0; i < ws->count; i++) {
		struct il_widget_slot *s = &ws->slots[i];
		if (s->desc && s->desc->fini) {
			s->desc->fini(s->user_data);
		}
		s->dl_handle = NULL;
	}
}

bool il_widgets_is_enabled(const struct il_widgets *ws, const char *id)
{
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && strcmp(ws->slots[i].desc->id, id) == 0) {
			return ws->slots[i].enabled;
		}
	}
	return true;
}

bool il_widgets_get_pos(struct il_widgets *ws, const char *id,
		int vp_w, int vp_h, double w, double h, double *out_x, double *out_y)
{
	struct il_widget_slot *s = find_slot(ws, id);
	if (!s || !s->desc) {
		return false;
	}
	double x = 0.0, y = 0.0;
	if (s->has_custom_pos) {
		x = s->x;
		y = s->y;
	} else {
		if (s->desc->default_x <= IL_WIDGET_CENTER + 1.0) {
			x = ((double)vp_w - w) * 0.5;
		} else if (s->desc->default_x < 0.0) {
			double dx = s->desc->default_x;
			if (strcmp(id, "caffeine") == 0 && ws->server &&
			    ws->server->system.pen.available && ws->server->system.pen.present) {
				dx -= 88.0; /* Leave clean gap for merged Stylus section inside battery widget */
			}
			x = (double)vp_w - w + dx;
		} else {
			x = s->desc->default_x;
		}
		if (s->desc->default_y < 0.0) {
			y = (double)vp_h - h + s->desc->default_y;
		} else {
			y = s->desc->default_y;
		}
	}
	/* Always align every widget onto the active grid or its half-step */
	double grid = ws->server ? fmax(4.0, ws->server->config.widget_grid_px) : 16.0;
	double step = fmax(2.0, grid * 0.5);
	x = round(x / step) * step;
	y = round(y / step) * step;

	if (x < 0.0) x = 0.0;
	if (y < 0.0) y = 0.0;
	if (x + w > (double)vp_w) x = floor(fmax(0.0, (double)vp_w - w) / step) * step;
	if (y + h > (double)vp_h) y = floor(fmax(0.0, (double)vp_h - h) / step) * step;

	s->rx = x; s->ry = y; s->rw = w; s->rh = h;
	s->visible_last = s->enabled;
	*out_x = x;
	*out_y = y;
	return s->enabled;
}

bool il_widgets_resolve_rect(struct il_widgets *ws, size_t idx,
		int vp_w, int vp_h, double *x, double *y, double *w, double *h)
{
	if (idx >= ws->count || !ws->slots[idx].desc) {
		return false;
	}
	struct il_widget_slot *s = &ws->slots[idx];
	double rw = s->desc->default_w;
	double rh = s->desc->default_h;
	if (s->desc->measure) {
		s->desc->measure(ws->server, s->user_data, vp_w, vp_h, &rw, &rh);
	} else if (s->is_builtin && s->rw > 8.0 && s->rh > 8.0) {
		rw = s->rw;
		rh = s->rh;
	}
	*w = rw;
	*h = rh;
	return il_widgets_get_pos(ws, s->desc->id, vp_w, vp_h, rw, rh, x, y);
}

void il_widgets_set_edit_mode(struct il_server *server, bool active)
{
	struct il_widgets *ws = &server->widgets;
	if (ws->edit_mode == active) {
		return;
	}
	ws->edit_mode = active;
	ws->picker_open = false;
	ws->drag_idx = -1;
	ws->resize_idx = -1;
	ws->active_drag_idx = -1;
	ws->drag_moved = false;
	if (!server->config.polish_animations) {
		ws->edit_anim = active ? 1.0 : 0.0;
	}
	if (!active) {
		il_widgets_save_config(ws);
	}
	il_outputs_damage_all(server);
}

bool il_widgets_tick(struct il_server *server, double dt)
{
	struct il_widgets *ws = &server->widgets;
	bool weather_active = il_weather_widget_tick(server, dt);
	double target = ws->edit_mode ? 1.0 : 0.0;
	if (!server->config.polish_animations) {
		ws->edit_anim = target;
		return weather_active;
	}
	double diff = target - ws->edit_anim;
	if (fabs(diff) < 0.004) {
		ws->edit_anim = target;
		return weather_active;
	}
	double step = fmin(1.0, dt * 10.0);
	ws->edit_anim += diff * step;
	return true;
}

void il_widgets_toggle_edit_mode(struct il_server *server)
{
	il_widgets_set_edit_mode(server, !server->widgets.edit_mode);
}

static bool widget_is_resizable(const char *id)
{
	return id && (strcmp(id, "weather") == 0 || strcmp(id, "aquarium") == 0);
}

static void widget_apply_resize(struct il_server *server, struct il_widget_slot *s,
		int vp_w, int vp_h, double sx, double sy)
{
	if (!s || !s->desc) return;
	double grid = fmax(4.0, server->config.widget_grid_px);
	double step = fmax(4.0, grid * 0.5);
	if (strcmp(s->desc->id, "weather") == 0) {
		double raw = fmax(sx - s->rx, sy - s->ry);
		double side = round(raw / step) * step;
		double max_side = fmin((double)IL_WEATHER_MAX_SIZE,
				fmin((double)vp_w - s->rx, (double)vp_h - s->ry));
		if (max_side < (double)IL_WEATHER_MIN_SIZE) max_side = (double)IL_WEATHER_MIN_SIZE;
		if (side < (double)IL_WEATHER_MIN_SIZE) side = (double)IL_WEATHER_MIN_SIZE;
		if (side > max_side) side = floor(max_side / step) * step;
		s->rw = side;
		s->rh = side;
		il_weather_widget_set_size(server, side, false);
	} else if (strcmp(s->desc->id, "aquarium") == 0) {
		double aspect = (double)IL_AQUARIUM_GRID_H / (double)IL_AQUARIUM_GRID_W;
		double raw_w = sx - s->rx;
		double raw_h_as_w = (sy - s->ry) / aspect;
		double raw = (fabs(raw_w - s->rw) >= fabs(raw_h_as_w - s->rw)) ? raw_w : raw_h_as_w;
		double w = round(raw / step) * step;
		double max_w = (double)IL_AQUARIUM_MAX_W;
		if ((double)vp_w - s->rx < max_w) max_w = (double)vp_w - s->rx;
		double max_h_as_w = ((double)vp_h - s->ry) / aspect;
		if (max_h_as_w < max_w) max_w = max_h_as_w;
		if (max_w < (double)IL_AQUARIUM_MIN_W) max_w = (double)IL_AQUARIUM_MIN_W;
		if (w < (double)IL_AQUARIUM_MIN_W) w = (double)IL_AQUARIUM_MIN_W;
		if (w > max_w) w = floor(max_w / step) * step;
		s->rw = w;
		s->rh = round(w * aspect);
		il_aquarium_widget_set_size(server, w, false);
	}
}

static void widget_commit_resize(struct il_server *server, struct il_widget_slot *s)
{
	if (!s || !s->desc) return;
	if (strcmp(s->desc->id, "weather") == 0) {
		il_weather_widget_set_size(server, s->rw, true);
	} else if (strcmp(s->desc->id, "aquarium") == 0) {
		il_aquarium_widget_set_size(server, s->rw, true);
	}
}

static void edit_banner_rect(int vp_w, double *bx, double *by, double *bw, double *bh)
{
	*bw = fmin(460.0, (double)vp_w - 32.0);
	*bh = 40.0;
	*bx = ((double)vp_w - *bw) * 0.5;
	*by = 54.0;
}

static void picker_modal_rect(int vp_w, int vp_h, int item_count,
		double *px, double *py, double *pw, double *ph)
{
	int rows = (item_count > 0) ? item_count : 1;
	if (rows > 8) rows = 8;
	*pw = fmin(380.0, (double)vp_w - 40.0);
	*ph = 58.0 + (double)rows * 46.0 + 14.0;
	if (*ph > (double)vp_h - 140.0) {
		*ph = fmax(160.0, (double)vp_h - 140.0);
	}
	*px = ((double)vp_w - *pw) * 0.5;
	*py = ((double)vp_h - *ph) * 0.5;
}

static int count_disabled_widgets(const struct il_widgets *ws)
{
	int n = 0;
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && !ws->slots[i].enabled) {
			n++;
		}
	}
	return n;
}

bool il_widgets_handle_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_widgets *ws = &server->widgets;
	if (ws->edit_mode) {
		if (ws->picker_open) {
			int dis_n = count_disabled_widgets(ws);
			double px, py, pw, ph;
			picker_modal_rect(vp_w, vp_h, dis_n, &px, &py, &pw, &ph);
			/* Close [×] button */
			if (sx >= px + pw - 38.0 && sx <= px + pw - 8.0 &&
			    sy >= py + 10.0 && sy <= py + 40.0) {
				ws->picker_open = false;
				il_outputs_damage_all(server);
				return true;
			}
			/* Tap outside picker closes picker */
			if (sx < px || sx > px + pw || sy < py || sy > py + ph) {
				ws->picker_open = false;
				il_outputs_damage_all(server);
				return true;
			}
			/* Tap a disabled widget row to add it back */
			double ry = py + 54.0;
			int added = 0;
			for (size_t i = 0; i < ws->count && added < 8; i++) {
				struct il_widget_slot *s = &ws->slots[i];
				if (!s->desc || s->enabled) continue;
				if (sx >= px + 14.0 && sx <= px + pw - 14.0 &&
				    sy >= ry && sy <= ry + 40.0) {
					s->enabled = true;
					il_widgets_save_config(ws);
					if (count_disabled_widgets(ws) == 0) {
						ws->picker_open = false;
					}
					il_outputs_damage_all(server);
					return true;
				}
				ry += 46.0;
				added++;
			}
			return true;
		}

		double bx, by, bw, bh;
		edit_banner_rect(vp_w, &bx, &by, &bw, &bh);
		if (sx >= bx && sx <= bx + bw && sy >= by && sy <= by + bh) {
			/* Left [+ ADD] opens widget picker; right [DONE] exits edit mode */
			if (sx <= bx + 92.0) {
				ws->picker_open = !ws->picker_open;
				il_outputs_damage_all(server);
				return true;
			}
			il_widgets_set_edit_mode(server, false);
			return true;
		}
		for (int i = (int)ws->count - 1; i >= 0; i--) {
			struct il_widget_slot *s = &ws->slots[i];
			if (!s->enabled) continue;
			double rx, ry, rw, rh;
			if (!il_widgets_resolve_rect(ws, (size_t)i, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
				continue;
			}
			/* Hide [x] badge on top-right corner */
			if (sx >= rx + rw - 16.0 && sx <= rx + rw + 10.0 &&
			    sy >= ry - 10.0 && sy <= ry + 16.0) {
				s->enabled = false;
				il_widgets_save_config(ws);
				il_outputs_damage_all(server);
				return true;
			}
			/* Bottom-right corner resize grip for resizable widgets (weather, aquarium) */
			if (s->desc && widget_is_resizable(s->desc->id) &&
			    sx >= rx + rw - 28.0 && sx <= rx + rw + 12.0 &&
			    sy >= ry + rh - 28.0 && sy <= ry + rh + 12.0) {
				ws->resize_idx = i;
				ws->drag_moved = false;
				return true;
			}
			if (sx >= rx && sx <= rx + rw && sy >= ry && sy <= ry + rh) {
				ws->drag_idx = i;
				ws->drag_off_x = sx - rx;
				ws->drag_off_y = sy - ry;
				ws->drag_moved = false;
				return true;
			}
		}
		/* Tap empty canvas exits edit mode */
		il_widgets_set_edit_mode(server, false);
		return true;
	}

	/* Normal mode: route taps to non-legacy widgets (media + external plugins) */
	if (!il_server_hud_visible(server)) {
		return false;
	}
	for (int i = (int)ws->count - 1; i >= 0; i--) {
		struct il_widget_slot *s = &ws->slots[i];
		if (!s->enabled || !s->desc || (!s->desc->on_tap && !s->desc->on_drag)) {
			continue;
		}
		double rx, ry, rw, rh;
		if (!il_widgets_resolve_rect(ws, (size_t)i, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
			continue;
		}
		if (sx >= rx && sx <= rx + rw && sy >= ry && sy <= ry + rh) {
			if (s->desc->on_drag &&
			    s->desc->on_drag(server, s->user_data, sx - rx, sy - ry, rw, rh, false)) {
				ws->active_drag_idx = i;
				return true;
			}
			if (s->desc->on_tap) {
				return s->desc->on_tap(server, s->user_data, sx - rx, sy - ry, rw, rh);
			}
			return false;
		}
	}
	return false;
}

bool il_widgets_handle_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_widgets *ws = &server->widgets;
	if (!ws->edit_mode) {
		if (ws->active_drag_idx >= 0 && (size_t)ws->active_drag_idx < ws->count) {
			struct il_widget_slot *s = &ws->slots[ws->active_drag_idx];
			if (s->enabled && s->desc && s->desc->on_drag) {
				double rx, ry, rw, rh;
				if (il_widgets_resolve_rect(ws, (size_t)ws->active_drag_idx, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
					return s->desc->on_drag(server, s->user_data, sx - rx, sy - ry, rw, rh, false);
				}
			}
		}
		return false;
	}
	if (ws->resize_idx >= 0 && (size_t)ws->resize_idx < ws->count) {
		struct il_widget_slot *s = &ws->slots[ws->resize_idx];
		widget_apply_resize(server, s, vp_w, vp_h, sx, sy);
		ws->drag_moved = true;
		il_outputs_damage_all(server);
		return true;
	}
	if (ws->drag_idx < 0 || (size_t)ws->drag_idx >= ws->count) {
		return false;
	}
	struct il_widget_slot *s = &ws->slots[ws->drag_idx];
	double grid = fmax(4.0, server->config.widget_grid_px);
	double step = fmax(2.0, grid * 0.5); /* Allow half-step placement between grid lines */
	double nx = round((sx - ws->drag_off_x) / step) * step;
	double ny = round((sy - ws->drag_off_y) / step) * step;
	if (nx < 0.0) nx = 0.0;
	if (ny < 0.0) ny = 0.0;
	if (s->rw > 0.0 && nx + s->rw > (double)vp_w) nx = fmax(0.0, (double)vp_w - s->rw);
	if (s->rh > 0.0 && ny + s->rh > (double)vp_h) ny = fmax(0.0, (double)vp_h - s->rh);
	s->has_custom_pos = true;
	s->x = nx;
	s->y = ny;
	s->rx = nx;
	s->ry = ny;
	ws->drag_moved = true;
	il_outputs_damage_all(server);
	return true;
}

bool il_widgets_handle_up(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_widgets *ws = &server->widgets;
	if (!ws->edit_mode) {
		if (ws->active_drag_idx >= 0 && (size_t)ws->active_drag_idx < ws->count) {
			int idx = ws->active_drag_idx;
			ws->active_drag_idx = -1;
			struct il_widget_slot *s = &ws->slots[idx];
			if (s->enabled && s->desc && s->desc->on_drag) {
				double rx, ry, rw, rh;
				if (il_widgets_resolve_rect(ws, (size_t)idx, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
					s->desc->on_drag(server, s->user_data, sx - rx, sy - ry, rw, rh, true);
				}
			}
			return true;
		}
		return false;
	}
	if (ws->resize_idx >= 0) {
		if ((size_t)ws->resize_idx < ws->count) {
			widget_commit_resize(server, &ws->slots[ws->resize_idx]);
		}
		ws->resize_idx = -1;
		ws->drag_moved = false;
	}
	if (ws->drag_idx >= 0) {
		if (ws->drag_moved) {
			il_widgets_save_config(ws);
		}
		ws->drag_idx = -1;
		ws->drag_moved = false;
	}
	il_outputs_damage_all(server);
	return true;
}

void il_widgets_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	struct il_widgets *ws = &server->widgets;
	const struct il_theme *th = &server->config.theme;
	for (size_t i = 0; i < ws->count; i++) {
		struct il_widget_slot *s = &ws->slots[i];
		if (!s->enabled || !s->desc || !s->desc->render) {
			continue;
		}
		double rx, ry, rw, rh;
		if (!il_widgets_resolve_rect(ws, i, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
			continue;
		}
		struct il_widget_ctx ctx = {
			.server = server,
			.theme = th,
			.api = &g_widget_api,
			.user_data = s->user_data,
		};
		s->desc->render(&ctx, pass, output, rx, ry, rw, rh);
	}
}

void il_widgets_render_edit_overlay(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	struct il_widgets *ws = &server->widgets;
	if (!ws->edit_mode && ws->edit_anim < 0.01) {
		return;
	}
	const struct il_theme *th = &server->config.theme;
	struct wlr_output *wo = output->wlr_output;
	float ea = (float)fmax(0.0, fmin(1.0, ws->edit_mode ? (ws->edit_anim > 0.0 ? ws->edit_anim : 1.0) : ws->edit_anim));
	if (server->config.polish_animations) {
		ea = (float)ws->edit_anim;
	}
	if (ea <= 0.01f) {
		return;
	}

	/* Fine snap grid across entire viewport */
	double g = fmax(4.0, server->config.widget_grid_px);
	struct wlr_render_color gcol = il_wlr_col_a(th->accent, 0.22f * ea);
	for (double x = g; x < (double)vp_w; x += g) {
		il_render_add_rect(pass, wo, x, 0.0, 1.0, (double)vp_h, gcol);
	}
	for (double y = g; y < (double)vp_h; y += g) {
		il_render_add_rect(pass, wo, 0.0, y, (double)vp_w, 1.0, gcol);
	}

	/* Highlight every enabled widget with rounded frame + name tag + hide [x] badge */
	for (size_t i = 0; i < ws->count; i++) {
		struct il_widget_slot *s = &ws->slots[i];
		if (!s->enabled || !s->desc) continue;
		double rx, ry, rw, rh;
		if (!il_widgets_resolve_rect(ws, i, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
			continue;
		}
		bool dragging = ((int)i == ws->drag_idx || (int)i == ws->resize_idx);
		double r = fmin(server->config.corner_radius, fmin(rw, rh) * 0.45);
		il_render_add_rounded_outline(pass, wo, rx - 2.0, ry - 2.0, rw + 4.0, rh + 4.0,
				r + 2.0, dragging ? 2.6 : 1.8,
				il_wlr_col_a(th->accent_border, (dragging ? 1.0f : 0.85f) * ea));
		/* Top-right circular hide [x] badge */
		il_render_add_rounded_rect(pass, wo, rx + rw - 11.0, ry - 9.0, 20.0, 20.0, 10.0,
				il_wlr_col_a(th->danger, ea));
		il_font_draw_bold(pass, wo, "×", rx + rw - 5.0, ry - 6.0, 1.4, 16.0,
				il_wlr_col_a(th->fg, ea));
		/* Bottom-right corner resize badge (aspect-locked) for resizable widgets */
		if (widget_is_resizable(s->desc->id)) {
			il_render_add_rounded_rect(pass, wo, rx + rw - 12.0, ry + rh - 12.0, 22.0, 22.0, 11.0,
					il_wlr_col_a(th->accent, ea));
			il_font_draw_bold(pass, wo, "↘", rx + rw - 6.5, ry + rh - 9.0, 1.3, 18.0,
					il_wlr_col_a(th->accent_fg, ea));
			if ((int)i == ws->resize_idx) {
				char sz_txt[32];
				snprintf(sz_txt, sizeof(sz_txt), "%.0f×%.0f", rw, rh);
				double sw = il_font_measure_width_bold(sz_txt, 1.3) + 18.0;
				double sxp = rx + (rw - sw) * 0.5;
				double syp = ry + (rh - 26.0) * 0.5;
				il_render_add_rounded_rect(pass, wo, sxp, syp, sw, 26.0, 8.0,
						il_wlr_col_a(th->surface, 0.92f * ea));
				il_render_add_rounded_outline(pass, wo, sxp, syp, sw, 26.0, 8.0, 1.0,
						il_wlr_col_a(th->accent_border, ea));
				il_font_draw_bold(pass, wo, sz_txt, sxp + 9.0, syp + 6.0, 1.3, sw - 12.0,
						il_wlr_col_a(th->fg, ea));
			}
		}
	}

	/* Floating Edit Mode banner: [+ ADD] | title | [DONE] */
	double bx, by, bw, bh;
	edit_banner_rect(vp_w, &bx, &by, &bw, &bh);
	double slide = (1.0 - (double)ea) * -10.0;
	by += slide;
	double br = fmin(server->config.corner_radius + 2.0, bh * 0.45);
	il_render_add_shadow(pass, wo, bx, by, bw, bh, br, 0.8f * ea);
	il_render_add_rounded_rect(pass, wo, bx, by, bw, bh, br, il_wlr_col_a(th->surface, ea));
	il_render_add_rounded_outline(pass, wo, bx, by, bw, bh, br, 1.5, il_wlr_col_a(th->accent_border, ea));

	/* [+ ADD] pill button */
	il_render_add_rounded_rect(pass, wo, bx + 6.0, by + 6.0, 82.0, bh - 12.0, 8.0,
			il_wlr_col_a(ws->picker_open ? th->accent : th->accent_soft, ea));
	double aw = il_font_measure_width_bold("+ ADD", 1.3);
	il_font_draw_bold(pass, wo, "+ ADD", bx + 6.0 + (82.0 - aw) * 0.5, by + 12.5, 1.3, 76.0,
			il_wlr_col_a(ws->picker_open ? th->accent_fg : th->accent, ea));

	/* Center hint */
	const char *mid = "drag widgets to move";
	double mw = il_font_measure_width(mid, 1.25);
	il_font_draw(pass, wo, mid, bx + (bw - mw) * 0.5, by + 13.0, 1.25, bw - 190.0,
			il_wlr_col_a(th->fg_muted, ea));

	/* [DONE] pill button */
	double dx = bx + bw - 82.0;
	il_render_add_rounded_rect(pass, wo, dx, by + 6.0, 76.0, bh - 12.0, 8.0,
			il_wlr_col_a(th->surface_alt, ea));
	double dw = il_font_measure_width_bold("DONE", 1.3);
	il_font_draw_bold(pass, wo, "DONE", dx + (76.0 - dw) * 0.5, by + 12.5, 1.3, 70.0,
			il_wlr_col_a(th->fg, ea));

	/* In-compositor Widget Picker modal */
	if (ws->picker_open) {
		int dis_n = count_disabled_widgets(ws);
		double px, py, pw, ph;
		picker_modal_rect(vp_w, vp_h, dis_n, &px, &py, &pw, &ph);
		double pr = fmin(server->config.corner_radius + 4.0, 18.0);
		il_render_add_rect(pass, wo, 0.0, 0.0, (double)vp_w, (double)vp_h,
				il_wlr_col_a(th->scrim, 0.55f * ea));
		il_render_add_shadow(pass, wo, px, py, pw, ph, pr, 1.0f * ea);
		il_render_add_rounded_rect(pass, wo, px, py, pw, ph, pr, il_wlr_col_a(th->surface, ea));
		il_render_add_rounded_outline(pass, wo, px, py, pw, ph, pr, 1.5, il_wlr_col_a(th->border_strong, ea));

		il_font_draw_bold(pass, wo, "Add Widget", px + 18.0, py + 16.0, 1.75, pw - 70.0,
				il_wlr_col_a(th->fg, ea));
		il_render_add_rounded_rect(pass, wo, px + pw - 38.0, py + 12.0, 26.0, 26.0, 7.0,
				il_wlr_col_a(th->danger_soft, ea));
		il_font_draw_bold(pass, wo, "×", px + pw - 30.0, py + 16.0, 1.5, 16.0,
				il_wlr_col_a(th->danger, ea));

		if (dis_n == 0) {
			const char *empty = "All widgets are already enabled";
			double ew = il_font_measure_width(empty, 1.35);
			il_font_draw(pass, wo, empty, px + (pw - ew) * 0.5, py + 66.0, 1.35, pw - 32.0,
					il_wlr_col_a(th->fg_muted, ea));
		} else {
			double ry = py + 54.0;
			int shown = 0;
			for (size_t i = 0; i < ws->count && shown < 8; i++) {
				const struct il_widget_slot *s = &ws->slots[i];
				if (!s->desc || s->enabled) continue;
				il_render_add_rounded_rect(pass, wo, px + 14.0, ry, pw - 28.0, 40.0, 8.0,
						il_wlr_col_a(th->surface_alt, ea));
				il_font_draw_bold(pass, wo, s->desc->name, px + 26.0, ry + 12.5, 1.4, pw - 116.0,
						il_wlr_col_a(th->fg, ea));
				il_render_add_rounded_rect(pass, wo, px + pw - 76.0, ry + 8.0, 52.0, 24.0, 6.0,
						il_wlr_col_a(th->accent_soft, ea));
				il_font_draw_bold(pass, wo, "ADD", px + pw - 64.0, ry + 13.0, 1.25, 40.0,
						il_wlr_col_a(th->accent, ea));
				ry += 46.0;
				shown++;
			}
		}
	}
}
