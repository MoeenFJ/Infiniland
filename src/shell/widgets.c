#include "infiniland/widgets.h"
#include "infiniland/bluetooth_panel.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/network_panel.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/system.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <wayland-server-core.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define WIDGET_POLL_MS 1000
#define MEDIA_POLL_DIV 2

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

static const struct il_widget_api g_widget_api = {
	.draw_rect = api_draw_rect,
	.draw_rounded_rect = api_draw_rounded_rect,
	.draw_rounded_outline = api_draw_rounded_outline,
	.draw_shadow = api_draw_shadow,
	.draw_pill = api_draw_pill,
	.draw_text = api_draw_text,
	.draw_text_bold = api_draw_text_bold,
	.measure_text = api_measure_text,
};

/* ---- MPRIS2 Media Control Built-in Widget ---- */

static uint64_t fnv1a_hash(const char *s, size_t n)
{
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < n; i++) {
		h ^= (uint8_t)s[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static void media_free_art(struct il_media_state *m)
{
	if (m->art_tex) {
		wlr_texture_destroy(m->art_tex);
		m->art_tex = NULL;
	}
	m->loaded_art_hash = 0;
	m->loaded_art_len = 0;
}

static void media_free_url(struct il_media_state *m)
{
	free(m->art_url);
	m->art_url = NULL;
	m->art_hash = 0;
	m->art_len = 0;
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

static GdkPixbuf *crop_square_pixbuf(GdkPixbuf *pb, int target)
{
	int sw = gdk_pixbuf_get_width(pb);
	int sh = gdk_pixbuf_get_height(pb);
	if (sw <= 0 || sh <= 0) {
		return NULL;
	}
	int side = (sw < sh) ? sw : sh;
	int ox = (sw - side) / 2;
	int oy = (sh - side) / 2;
	GdkPixbuf *sub = gdk_pixbuf_new_subpixbuf(pb, ox, oy, side, side);
	if (!sub) {
		return NULL;
	}
	GdkPixbuf *scaled = gdk_pixbuf_scale_simple(sub, target, target, GDK_INTERP_BILINEAR);
	g_object_unref(sub);
	return scaled;
}

static GdkPixbuf *load_art_pixbuf(const char *url)
{
	if (strncmp(url, "file://", 7) == 0) {
		char local_path[512];
		if (!decode_url_path(url, local_path, sizeof(local_path))) {
			return NULL;
		}
		GError *err = NULL;
		GdkPixbuf *raw = gdk_pixbuf_new_from_file(local_path, &err);
		if (!raw) {
			if (err) g_error_free(err);
			return NULL;
		}
		GdkPixbuf *sq = crop_square_pixbuf(raw, 256);
		g_object_unref(raw);
		return sq;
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
		GdkPixbuf *sq = NULL;
		if (ok) {
			GdkPixbuf *pb = gdk_pixbuf_loader_get_pixbuf(loader);
			if (pb) {
				sq = crop_square_pixbuf(pb, 256);
			}
		}
		g_object_unref(loader);
		return sq;
	}
	return NULL;
}

static void media_ensure_art_tex(struct il_server *server, struct il_media_state *m)
{
	if (m->art_len == m->loaded_art_len && m->art_hash == m->loaded_art_hash) {
		return;
	}
	media_free_art(m);
	m->loaded_art_hash = m->art_hash;
	m->loaded_art_len = m->art_len;
	if (!m->art_url || m->art_len == 0 || !server->renderer) {
		return;
	}
	GdkPixbuf *pb = load_art_pixbuf(m->art_url);
	if (!pb) {
		return;
	}
	int w = gdk_pixbuf_get_width(pb);
	int h = gdk_pixbuf_get_height(pb);
	int stride = gdk_pixbuf_get_rowstride(pb);
	int nch = gdk_pixbuf_get_n_channels(pb);
	const guchar *src = gdk_pixbuf_get_pixels(pb);

	if (w > 0 && h > 0 && nch >= 3) {
		uint32_t *argb = malloc((size_t)w * (size_t)h * 4);
		if (argb) {
			double rad = fmin(14.0, (double)w * 0.08);
			for (int y = 0; y < h; y++) {
				const guchar *row = src + y * stride;
				for (int x = 0; x < w; x++) {
					double qx = fmax(0.0, fabs((double)x + 0.5 - (double)w * 0.5) - ((double)w * 0.5 - rad));
					double qy = fmax(0.0, fabs((double)y + 0.5 - (double)h * 0.5) - ((double)h * 0.5 - rad));
					double sdf = hypot(qx, qy) - rad;
					double mask = 1.0;
					if (sdf > 0.5) mask = 0.0;
					else if (sdf > -0.5) mask = 0.5 - sdf;

					uint8_t r = row[x * nch + 0];
					uint8_t g = row[x * nch + 1];
					uint8_t b = row[x * nch + 2];
					uint8_t a_src = (nch >= 4) ? row[x * nch + 3] : 255;
					uint8_t a = (uint8_t)llround((double)a_src * mask);
					uint8_t rp = (uint8_t)((r * a) / 255);
					uint8_t gp = (uint8_t)((g * a) / 255);
					uint8_t bp = (uint8_t)((b * a) / 255);
					argb[y * w + x] = ((uint32_t)a << 24) |
					                  ((uint32_t)rp << 16) |
					                  ((uint32_t)gp << 8) |
					                  (uint32_t)bp;
				}
			}
			m->art_tex = wlr_texture_from_pixels(server->renderer, DRM_FORMAT_ARGB8888,
					(uint32_t)(w * 4), (uint32_t)w, (uint32_t)h, argb);
			free(argb);
		}
	}
	g_object_unref(pb);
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

static void mpris_read_metadata(struct sd_bus *bus, struct il_media_state *m)
{
	m->title[0] = '\0';
	m->artist[0] = '\0';
	media_free_url(m);

	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r = sd_bus_get_property(bus, m->bus_name, "/org/mpris/MediaPlayer2",
			"org.mpris.MediaPlayer2.Player", "Metadata",
			&err, &reply, "a{sv}");
	if (r >= 0 && sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
		while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
			const char *key = NULL;
			if (sd_bus_message_read(reply, "s", &key) >= 0 && key) {
				if (strcmp(key, "xesam:title") == 0) {
					const char *val = NULL;
					if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
						if (sd_bus_message_read(reply, "s", &val) >= 0 && val) {
							snprintf(m->title, sizeof(m->title), "%s", val);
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
								media_free_url(m);
								m->art_url = malloc(vlen + 1);
								if (m->art_url) {
									memcpy(m->art_url, val, vlen + 1);
									m->art_len = vlen;
									m->art_hash = fnv1a_hash(val, vlen);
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
								snprintf(m->artist, sizeof(m->artist), "%s", val);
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
}

static bool media_poll(struct il_server *server)
{
	struct il_media_state *m = &server->widgets.media;
	if (!m->session_bus) {
		if (sd_bus_open_user(&m->session_bus) < 0) {
			m->session_bus = NULL;
			return false;
		}
	}

	char prev_title[192], prev_artist[160];
	uint64_t prev_art_hash = m->art_hash;
	size_t prev_art_len = m->art_len;
	bool prev_playing = m->playing, prev_has = m->has_player;
	snprintf(prev_title, sizeof(prev_title), "%s", m->title);
	snprintf(prev_artist, sizeof(prev_artist), "%s", m->artist);

	char first_name[192] = {0};
	char playing_name[192] = {0};
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	if (sd_bus_call_method(m->session_bus, "org.freedesktop.DBus",
			"/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames",
			&err, &reply, "") >= 0 &&
	    sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
		const char *nm = NULL;
		while (sd_bus_message_read(reply, "s", &nm) > 0 && nm) {
			if (strncmp(nm, "org.mpris.MediaPlayer2.", 23) == 0) {
				if (!first_name[0]) {
					snprintf(first_name, sizeof(first_name), "%s", nm);
				}
				bool pl = false;
				if (mpris_read_status(m->session_bus, nm, &pl) && pl && !playing_name[0]) {
					snprintf(playing_name, sizeof(playing_name), "%s", nm);
				}
			}
		}
		sd_bus_message_exit_container(reply);
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);

	const char *chosen = playing_name[0] ? playing_name : first_name;
	if (!chosen[0]) {
		m->has_player = false;
		m->bus_name[0] = '\0';
		m->title[0] = '\0';
		m->artist[0] = '\0';
		media_free_url(m);
		m->playing = false;
		media_free_art(m);
	} else {
		m->has_player = true;
		snprintf(m->bus_name, sizeof(m->bus_name), "%s", chosen);
		m->playing = false;
		mpris_read_status(m->session_bus, m->bus_name, &m->playing);
		mpris_read_metadata(m->session_bus, m);
		media_ensure_art_tex(server, m);
	}

	return (prev_has != m->has_player || prev_playing != m->playing ||
	        strcmp(prev_title, m->title) != 0 ||
	        strcmp(prev_artist, m->artist) != 0 ||
	        prev_art_hash != m->art_hash ||
	        prev_art_len != m->art_len);
}

void il_widgets_media_action(struct il_server *server, const char *method)
{
	struct il_media_state *m = &server->widgets.media;
	if (!m->session_bus || !m->bus_name[0]) {
		return;
	}
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	sd_bus_call_method(m->session_bus, m->bus_name, "/org/mpris/MediaPlayer2",
			"org.mpris.MediaPlayer2.Player", method, &err, &reply, "");
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
	media_poll(server);
	il_outputs_damage_all(server);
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
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = m->art_tex,
			.src_box = { 0, 0, m->art_tex->width, m->art_tex->height },
			.dst_box = il_render_to_buffer_box(out->wlr_output, x, y, w, h),
			.clip = il_render_current_clip(),
			.transform = out->wlr_output->transform,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		});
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
	{ IL_WIDGET_API_VERSION, "battery",   "Battery & Wattage",   true,  152, 26, -16,              16,  NULL, NULL, NULL, NULL, NULL, NULL },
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
			fprintf(fp, "widget.%s=%d,%.0f,%.0f\n",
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
	return rename(tmp, ws->conf_path) == 0;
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
		char full[640];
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
		if (il_widgets_is_enabled(ws, "media") && media_poll(ws->server) &&
		    il_server_hud_visible(ws->server)) {
			il_outputs_damage_all(ws->server);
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

	const size_t nb = sizeof(g_builtins) / sizeof(g_builtins[0]);
	for (size_t i = 0; i < nb && ws->count < IL_WIDGET_MAX; i++) {
		struct il_widget_slot *s = &ws->slots[ws->count++];
		s->desc = &g_builtins[i];
		s->is_builtin = true;
		s->enabled = g_builtins[i].default_enabled;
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

	ws->poll_timer = wl_event_loop_add_timer(server->wl_event_loop, on_widget_poll, ws);
	wl_event_source_timer_update(ws->poll_timer, WIDGET_POLL_MS);
}

void il_widgets_fini(struct il_widgets *ws)
{
	if (ws->poll_timer) {
		wl_event_source_remove(ws->poll_timer);
		ws->poll_timer = NULL;
	}
	media_free_art(&ws->media);
	media_free_url(&ws->media);
	if (ws->media.session_bus) {
		sd_bus_unref(ws->media.session_bus);
		ws->media.session_bus = NULL;
	}
	for (size_t i = 0; i < ws->count; i++) {
		struct il_widget_slot *s = &ws->slots[i];
		if (s->desc && s->desc->fini) {
			s->desc->fini(s->user_data);
		}
		if (s->dl_handle) {
			dlclose(s->dl_handle);
			s->dl_handle = NULL;
		}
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
			x = (double)vp_w - w + s->desc->default_x;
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
	ws->drag_idx = -1;
	ws->drag_moved = false;
	if (!active) {
		il_widgets_save_config(ws);
	}
	il_outputs_damage_all(server);
}

void il_widgets_toggle_edit_mode(struct il_server *server)
{
	il_widgets_set_edit_mode(server, !server->widgets.edit_mode);
}

static void edit_banner_rect(int vp_w, double *bx, double *by, double *bw, double *bh)
{
	*bw = fmin(420.0, (double)vp_w - 32.0);
	*bh = 36.0;
	*bx = ((double)vp_w - *bw) * 0.5;
	*by = 54.0;
}

bool il_widgets_handle_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_widgets *ws = &server->widgets;
	if (ws->edit_mode) {
		double bx, by, bw, bh;
		edit_banner_rect(vp_w, &bx, &by, &bw, &bh);
		if (sx >= bx && sx <= bx + bw && sy >= by && sy <= by + bh) {
			/* Tapping DONE (or banner) exits edit mode */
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
		if (!s->enabled || !s->desc || !s->desc->on_tap) {
			continue;
		}
		double rx, ry, rw, rh;
		if (!il_widgets_resolve_rect(ws, (size_t)i, vp_w, vp_h, &rx, &ry, &rw, &rh)) {
			continue;
		}
		if (sx >= rx && sx <= rx + rw && sy >= ry && sy <= ry + rh) {
			return s->desc->on_tap(server, s->user_data, sx - rx, sy - ry, rw, rh);
		}
	}
	return false;
}

bool il_widgets_handle_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_widgets *ws = &server->widgets;
	if (!ws->edit_mode || ws->drag_idx < 0 || (size_t)ws->drag_idx >= ws->count) {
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
	(void)vp_w; (void)vp_h; (void)sx; (void)sy;
	struct il_widgets *ws = &server->widgets;
	if (!ws->edit_mode) {
		return false;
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
	if (!ws->edit_mode) {
		return;
	}
	const struct il_theme *th = &server->config.theme;
	struct wlr_output *wo = output->wlr_output;

	/* Fine snap grid across entire viewport */
	double g = fmax(8.0, server->config.widget_grid_px);
	struct wlr_render_color gcol = il_wlr_col_a(th->accent, 0.22f);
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
		bool dragging = ((int)i == ws->drag_idx);
		double r = fmin(server->config.corner_radius, fmin(rw, rh) * 0.45);
		il_render_add_rounded_outline(pass, wo, rx - 2.0, ry - 2.0, rw + 4.0, rh + 4.0,
				r + 2.0, dragging ? 2.6 : 1.8,
				il_wlr_col_a(th->accent_border, dragging ? 1.0f : 0.85f));
		/* Top-right circular hide [x] badge */
		il_render_add_rounded_rect(pass, wo, rx + rw - 11.0, ry - 9.0, 20.0, 20.0, 10.0,
				il_wlr_col(th->danger));
		il_font_draw_bold(pass, wo, "×", rx + rw - 5.0, ry - 6.0, 1.4, 16.0,
				il_wlr_col(th->fg));
	}

	/* Floating Edit Mode banner */
	double bx, by, bw, bh;
	edit_banner_rect(vp_w, &bx, &by, &bw, &bh);
	il_render_add_shadow(pass, wo, bx, by, bw, bh, 12.0, 0.8f);
	il_render_add_rounded_rect(pass, wo, bx, by, bw, bh, 12.0, il_wlr_col(th->surface));
	il_render_add_rounded_outline(pass, wo, bx, by, bw, bh, 12.0, 1.5, il_wlr_col(th->accent_border));
	const char *txt = "WIDGET EDIT MODE  ·  drag to move  ·  DONE";
	double tw = il_font_measure_width(txt, 1.35);
	il_font_draw_bold(pass, wo, txt, bx + (bw - tw) * 0.5, by + 11.0, 1.35, bw - 20.0,
			il_wlr_col(th->accent));
}
