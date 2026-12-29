/*
 * Built-in Pixel Weather widget for Infiniland.
 *
 * Rewritten and adapted for Infiniland's Wayland compositor widget system
 * from pixel-weather (https://github.com/ravenZ3/pixel-weather).
 * Original pixel-weather: MIT License, Copyright (c) 2026 Ramjan Khandelwal.
 *
 * Zero GTK4 / json-glib / layer-shell / X11 dependencies:
 *  - All 7 procedural pixel-art scenes (coast, castle, rivendale, fuji, paris,
 *    san-francisco, da-nang) rendered directly to an ARGB8888 texture buffer.
 *  - Non-blocking background worker thread fetches Open-Meteo forecasts and
 *    geocoding via curl (fork/execvp, no shell) with a tiny pure-C JSON parser.
 *  - Cached Cairo/Pango text overlay, SDF rounded corners, theme border/shadow.
 *  - Interactive touch/mouse/stylus hour scrubbing, tap to toggle C/F or cycle
 *    scenes, and live reload of ~/.config/infiniland/weather.conf.
 */

#include "infiniland/weather_widget.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/widgets.h"

#include <cairo.h>
#include <ctype.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define PW_PI 3.14159265358979323846
#define PW_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define PW_MIN(a, b) (((a) < (b)) ? (a) : (b))
#define PW_MAX(a, b) (((a) > (b)) ? (a) : (b))
#define PW_CLAMP(x, lo, hi) (((x) < (lo)) ? (lo) : (((x) > (hi)) ? (hi) : (x)))

/* Layout is in units of 1/230 of the card's width; each unit is 2x2 art pixels. */
#define W          230
#define H          230
#define FW         (W * 2)
#define FH         (H * 2)
#define SKY        125
#define SCENE      181
#define FS         (SCENE * 2)
#define CHART_X    16.5
#define CHART_STEP 8.4
#define CHART_Y    217
#define LID        6
#define GW         66
#define GH         112
#define NONE       255
#define SHORE      158
#define PW_FONT    "Inter, Cantarell, Noto Sans, Sans"

#define PW_REFRESH_SEC       (30 * 60)
#define PW_RETRY_SEC         60
#define PW_CALM_MS           125
#define PW_WET_MS            80
#define PW_SCRUB_MIN_SEC     (1.0 / 30.0) /* Cap interactive scrub/roll recompute to ~30 FPS */
#define PW_SCRUB_IDLE_SEC    10.0
#define PW_TOAST_SEC         1.8
#define PW_MAX_HTTP_BYTES    (256 * 1024)

enum { COAST, CASTLE, RIVENDALE, FUJI, PARIS, FRISCO, DANANG, PW_SCENE_COUNT };
static const char *const k_pw_scenes[PW_SCENE_COUNT] = {
	"coast", "castle", "rivendale", "fuji", "paris", "san-francisco", "da-nang"
};
static const char *const k_pw_scene_labels[PW_SCENE_COUNT] = {
	"Coast", "Castle", "Rivendale", "Mount Fuji", "Paris", "San Francisco", "Da Nang"
};

enum { DAWN, MORNING, NOON, GOLDEN, DUSK, NIGHT, STORM, RAIN, GRAY, FOG, SNOW, SCENES };
enum {
	AIR, STONE, ROOF, ROCK, GRASS, WINDOW, FAR, HILL, WOOD, LAKE, FRONT,
	SAND, CLIFF, MEADOW, LEAF, FALL, RED, BLOOM, CAP, IRON, ROAD, AZURE,
	BUTTER, WORN, PLANK, MOSS
};

typedef struct { double temp; int code; } Hour;
typedef struct { double rain, snow, storm, fog, cover, night; } Mood;
typedef struct {
	uint32_t ink[4];
	uint32_t sky[8];
	uint32_t cloud[2];
} Colors;
typedef struct {
	uint32_t stone[3], roof[3], rock[3], grass[3], far[3], wood[3], lake[2], glint;
	double lit;
} Paints;

static const Colors k_pw_colors0[SCENES] = {
	[DAWN]    = { { 0x3d3a59, 0xd2566a, 0xf5a585, 0xfdf0d5 }, { 0xe88a8d, 0xee9694, 0xed9b95, 0xeea098, 0xf4ac9e, 0xf6b8a4, 0xf9c3a8, 0xfbceae }, { 0xe98d8e, 0xf7ab98 } },
	[MORNING] = { { 0x244c4c, 0x4c9a83, 0xf0c48a, 0xfdf0d5 }, { 0x74b39c, 0x7cbaa2, 0x86bfa6, 0x96c5ab, 0xacccb0, 0xc6d8b7, 0xe2e2bf, 0xf1e9c7 }, { 0xd3dcbb, 0xfaf0d2 } },
	[NOON]    = { { 0x133f61, 0x1f7dbb, 0x8accdf, 0xfdf3dc }, { 0x1b78b8, 0x1f80be, 0x2a8cc6, 0x3f9ccf, 0x5db0d8, 0x82c6dd, 0xa5d6e4, 0xb8dfe8 }, { 0xa4d5ea, 0xfbf8ee } },
	[GOLDEN]  = { { 0x1a323a, 0x2f8579, 0xecb45f, 0xfdeec2 }, { 0x43918c, 0x47948e, 0x4f968c, 0x6b9c87, 0x91a482, 0xc8b77d, 0xe0bc7a, 0xe6c683 }, { 0xdcb474, 0xfbdc97 } },
	[DUSK]    = { { 0x2b161d, 0xb5302a, 0xf0953c, 0xfde6a2 }, { 0xa83227, 0xb1382a, 0xb8402a, 0xc34d2d, 0xd56435, 0xe3773b, 0xee923f, 0xf5aa4c }, { 0xb8452e, 0xd9653a } },
	[NIGHT]   = { { 0x0a1227, 0x24508c, 0x5b97cf, 0xfbeec4 }, { 0x07132c, 0x091835, 0x0b1c3d, 0x0f2348, 0x10264e, 0x142c55, 0x183361, 0x1c3a6b }, { 0x142a50, 0x24436f } },
	[STORM]   = { { 0x121d29, 0x3a4f61, 0x8b9ba8, 0xf0ead8 }, { 0x17222f, 0x1f2d3b, 0x293a49, 0x344857, 0x415766, 0x4f6674, 0x5f7682, 0x71878f }, { 0, 0 } },
	[RAIN]    = { { 0x1b2f3c, 0x47697b, 0x9db6bf, 0xf3ecd9 }, { 0x3b515f, 0x465e6c, 0x526b7a, 0x5f7987, 0x6c8693, 0x7a939f, 0x89a0aa, 0x9aafb6 }, { 0, 0 } },
	[GRAY]    = { { 0x22343f, 0x587d8c, 0xb1c6cc, 0xf7efdc }, { 0x64798a, 0x71869a, 0x7f94a6, 0x8fa2b1, 0x9fb0bb, 0xafbdc4, 0xc0cacc, 0xd2d7d3 }, { 0, 0 } },
	[FOG]     = { { 0x33464f, 0x6f8c96, 0xbccccf, 0xfaf4e4 }, { 0x95a6ab, 0x9dadb1, 0xa5b4b7, 0xadbbbd, 0xb5c2c2, 0xbec9c7, 0xc7d0cc, 0xd1d7d1 }, { 0, 0 } },
	[SNOW]    = { { 0x243250, 0x5d7396, 0xb3c1d4, 0xffffff }, { 0x6b86a5, 0x7892b0, 0x86a0bb, 0x95adc5, 0xa4bacd, 0xb3c6d6, 0xc3d2de, 0xd3dee6 }, { 0, 0 } },
};

static const Paints k_pw_paints0[SCENES] = {
	[DAWN]    = { { 0x5a3a5c, 0xc07c80, 0xffc49c }, { 0x3f3258, 0x80507a, 0xcf7f8a }, { 0x453456, 0x8f5c68, 0xdc9680 }, { 0x4b3d5a, 0x8d6670, 0xc99a7c }, { 0xb8788e, 0xd98f92, 0xf5ae98 }, { 0x6d5073, 0x8a5f7e, 0xa8708a }, { 0x8a6284, 0xf7b9a2 }, 0xffe3c8, .2 },
	[MORNING] = { { 0x42564f, 0xb99c70, 0xfde2a8 }, { 0x20494c, 0x3f7f76, 0x8cb898 }, { 0x2c5058, 0x7c7660, 0xc9a878 }, { 0x31594c, 0x6f8a56, 0xb5bd70 }, { 0x78b09a, 0x98c4a4, 0xc9dcae }, { 0x2f6a5c, 0x458573, 0x68a488 }, { 0x3a7f74, 0xb9dcbc }, 0xfdf3d4, 0 },
	[NOON]    = { { 0x4b5666, 0xbd9d7a, 0xfde3b0 }, { 0x1c3a5c, 0x35699a, 0x7fabc8 }, { 0x2a4763, 0x80695f, 0xc9a07a }, { 0x2d5660, 0x648a50, 0xaebb62 }, { 0x3f92c6, 0x6bb2d2, 0xb0d6d8 }, { 0x1c5f92, 0x3078ac, 0x4794c0 }, { 0x1b639b, 0x86c6df }, 0xfffbe8, 0 },
	[GOLDEN]  = { { 0x4a3a34, 0xc08a4c, 0xffd883 }, { 0x20363f, 0x40686a, 0x90a282 }, { 0x2d3338, 0x80583a, 0xd3965a }, { 0x30452f, 0x6f7a3c, 0xc0a94c }, { 0x7c9478, 0xa3a578, 0xdcb878 }, { 0x2a5a54, 0x457064, 0x68886a }, { 0x2a625f, 0xc9a868 }, 0xffe9a6, .15 },
	[DUSK]    = { { 0x31141f, 0x91402a, 0xec8238 }, { 0x28141f, 0x58232b, 0x9c4436 }, { 0x24111b, 0x5c2820, 0xb0562e }, { 0x27141b, 0x5a2c1e, 0x9c5228 }, { 0x98352c, 0xb84c2f, 0xe07238 }, { 0x4e1c26, 0x6c2529, 0x90312c }, { 0x5a1f28, 0xe57834 }, 0xffe08c, .45 },
	[NIGHT]   = { { 0x0c1730, 0x263b60, 0x5a7ba6 }, { 0x0a1530, 0x1d3a66, 0x44709f }, { 0x0a1328, 0x1d2f4e, 0x42597c }, { 0x0a1629, 0x1c3448, 0x34556a }, { 0x122a55, 0x1c3866, 0x2f5185 }, { 0x0b1c3c, 0x11284d, 0x183561 }, { 0x0c1d40, 0x274a7d }, 0xfbeec4, .72 },
	[STORM]   = { { 0x141f2b, 0x3c4c58, 0x7c8b90 }, { 0x101d2a, 0x263b4b, 0x4e6675 }, { 0x111c26, 0x2c3942, 0x5e6d72 }, { 0x14252b, 0x2b3f41, 0x4d625d }, { 0x283d4b, 0x364e5d, 0x496372 }, { 0x182a37, 0x213643, 0x2d4452 }, { 0x172b38, 0x5b7985 }, 0xb5c8ca, .5 },
	[RAIN]    = { { 0x2a3946, 0x66757b, 0xafb6b0 }, { 0x20364a, 0x3f5f76, 0x7a99aa }, { 0x25343f, 0x545c5a, 0x8f9488 }, { 0x263f3a, 0x4a6b4c, 0x7f9a68 }, { 0x5b7584, 0x6e8896, 0x88a3ad }, { 0x30495a, 0x3f5c6d, 0x547384 }, { 0x31505f, 0x8baab3 }, 0xc0d0d0, .28 },
	[FOG]     = { { 0x56666c, 0x8f9d9e, 0xc6cdc6 }, { 0x4b6069, 0x6d848c, 0x9aadb1 }, { 0x52636a, 0x7a898a, 0xa6b0ab }, { 0x546a66, 0x78908a, 0xa2b3a4 }, { 0x9cadb1, 0xa9b8ba, 0xb8c4c3 }, { 0x73888f, 0x84989d, 0x96a8ab }, { 0x7d939a, 0xb9c7c7 }, 0xe0e4dd, .25 },
	[GRAY]    = { { 0x3c4a56, 0x8b9294, 0xd3d3c6 }, { 0x2c4559, 0x4f6f86, 0x8aa5b3 }, { 0x33434f, 0x6b7070, 0xa7a698 }, { 0x34504a, 0x5f7f5a, 0x9bae78 }, { 0x7690a0, 0x8ba3b0, 0xa9bcc3 }, { 0x40596a, 0x546f80, 0x6d8897 }, { 0x48677a, 0xa9bfc7 }, 0xcfdadb, .08 },
	[SNOW]    = { { 0x35456a, 0x7f8dab, 0xd3dae4 }, { 0x5f789e, 0xa9bcd2, 0xffffff }, { 0x33405f, 0x8593b0, 0xf6fafd }, { 0x8fa5c0, 0xc6d3e0, 0xffffff }, { 0x7f9abb, 0xa9bfd3, 0xe4ecf2 }, { 0x465f86, 0x7089aa, 0x9fb4ca }, { 0x44648c, 0xb4c9d8 }, 0xf0f6fa, .3 },
};

struct pw_conf {
	char city[128];
	char searched[128];
	char name[128];
	double lat;
	double lon;
	int scene;
	int size_px; /* square side in logical px (default 212, matches media widget) */
	bool set;
	bool fahrenheit;
	bool clock24;
};

struct pw_star {
	short x, y;
	float size, beat;
};

struct pw_cur_state {
	Mood m;
	int s[2];
	bool dim[2];
	double f, sx, sy, mx, my;
	uint8_t pick[4][4];
};

struct pw_engine {
	struct pw_conf conf;
	Hour hours[24];
	double sunrise, sunset;
	int utc_offset, day;
	bool have_data;
	bool lost;
	bool searching;

	double shown, target;
	double roll;
	char digits[8], digits_old[8];
	int forecast;
	int horizon, shore, drawn;
	int scene_built;

	Colors colors[SCENES];
	Paints paints[SCENES];
	uint32_t leaves[SCENES][3];
	Colors colors0[SCENES];
	Paints paints0[SCENES];
	uint32_t leaves0[SCENES][3];

	uint8_t mat[FS][FW];
	float tone[FS][FW];
	uint32_t art[SCENES][FS][FW];
	uint8_t surf[FS][FW];
	uint8_t halo[SCENES + 1][FS][FW];
	uint8_t bitmap[11][GH][GW];
	uint8_t level[FH][FW];
	float cloud[SKY * 2][FW];
	float lid[SCENE * 2 / LID + 2][FW / LID + 2];
	float mist[FS / LID + 2][FW / LID + 2];
	float grain4[4][4];
	uint32_t base[FH * FW];
	uint8_t bare[FS][FW];
	uint8_t shine[2][FS][FW];
	uint32_t shine_color[2];
	uint8_t touched[FS];
	uint32_t *canvas;
	struct pw_cur_state cur;

	/* Working scratch & per-scene caches (previously function-local statics) */
	float blur_sums[FW];
	float halo_close[FS * FW];
	float halo_wide[FS * FW];
	float halo_spare[FS * FW];
	double last_cover, last_drift;
	double shine_was[2][5];
	float sea_sand[FW];
	int sea_made;
	short falls_span[FS][2];
	int falls_made;
	short lake_span[FS][2];
	int lake_made;
	char render_key[128];
	short skyline[FW];
	int sky_measured;
	struct pw_star stars[700];
	int star_count;

	/* Final composited buffers */
	uint32_t px[FH * FW];
	uint32_t text_layer[FH * FW];
	uint32_t out_argb[FH * FW];
	uint8_t fresh[FH];
	char text_key[256];
	bool full_recomp;
	double last_corner_rad;
};

static struct pw_engine *g_pw = NULL;

#define conf       (g_pw->conf)
#define hours      (g_pw->hours)
#define sunrise    (g_pw->sunrise)
#define sunset     (g_pw->sunset)
#define utc_offset (g_pw->utc_offset)
#define day        (g_pw->day)
#define have_data  (g_pw->have_data)
#define digits     (g_pw->digits)
#define digits_old (g_pw->digits_old)
#define roll       (g_pw->roll)
#define forecast   (g_pw->forecast)
#define horizon    (g_pw->horizon)
#define shore      (g_pw->shore)
#define drawn      (g_pw->drawn)
#define colors     (g_pw->colors)
#define paints     (g_pw->paints)
#define leaves     (g_pw->leaves)
#define mat        (g_pw->mat)
#define tone       (g_pw->tone)
#define art        (g_pw->art)
#define surf       (g_pw->surf)
#define halo       (g_pw->halo)
#define bitmap     (g_pw->bitmap)
#define level      (g_pw->level)
#define lid        (g_pw->lid)
#define mist       (g_pw->mist)
#define grain4     (g_pw->grain4)
#define bare       (g_pw->bare)
#define shine      (g_pw->shine)
#define shine_color (g_pw->shine_color)
#define touched    (g_pw->touched)
#define canvas     (g_pw->canvas)

static int pw_scene_named(const char *s)
{
	if (!s || !s[0]) return COAST;
	if (strcmp(s, "valley") == 0) return RIVENDALE;
	for (int i = 0; i < PW_SCENE_COUNT; i++) {
		if (strcasecmp(s, k_pw_scenes[i]) == 0) return i;
	}
	return COAST;
}

static double mix(double a, double b, double t) { return a + (b - a) * t; }
static double smooth(double t) { t = PW_CLAMP(t, 0, 1); return t * t * (3 - 2 * t); }

static double hash(int x, int y)
{
	uint32_t n = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
	n = (n ^ (n >> 13)) * 1274126177u;
	return ((n ^ (n >> 16)) & 0xffff) / 65536.0;
}

static double noise(double x, double y)
{
	int ix = (int)floor(x), iy = (int)floor(y);
	double fx = smooth(x - ix), fy = smooth(y - iy);
	return mix(mix(hash(ix, iy), hash(ix + 1, iy), fx),
	           mix(hash(ix, iy + 1), hash(ix + 1, iy + 1), fx), fy);
}

static double fbm(double x, double y)
{
	return noise(x, y) * .55 + noise(x * 2.1, y * 2.1) * .3 + noise(x * 4.3, y * 4.3) * .15;
}

static double bayer(int x, int y)
{
	static const int m[4][4] = {
		{ 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 }
	};
	return (m[y & 3][x & 3] + .5) / 16.0;
}

static time_t local_now(void)
{
	if (have_data) return time(NULL) + utc_offset;
	return time(NULL);
}

static int hour_now(void)
{
	time_t t = local_now();
	struct tm tmb;
	if (have_data) gmtime_r(&t, &tmb);
	else localtime_r(&t, &tmb);
	return tmb.tm_hour;
}

static int yday_now(void)
{
	time_t t = local_now();
	struct tm tmb;
	if (have_data) gmtime_r(&t, &tmb);
	else localtime_r(&t, &tmb);
	return tmb.tm_yday;
}

static bool is_night(double t) { return t < sunrise - .5 || t > sunset + .7; }

static Mood mood(int h)
{
	h = (int)PW_CLAMP(h, 0, 23);
	int c = hours[h].code;
	Mood m = { .night = is_night(h) };
	m.cover = c == 0 ? .08 : c == 1 ? .3 : c == 2 ? .6 : 1;
	if (c == 45 || c == 48) m.fog = 1;
	if ((c >= 71 && c <= 77) || c == 85 || c == 86)
		m.snow = c == 71 || c == 77 || c == 85 ? .5 : 1;
	else if (c >= 95)
		m.rain = m.storm = 1;
	else if (c >= 51)
		m.rain = c <= 55 ? .25 : c == 61 || c == 80 || c == 56 ? .45 : c == 65 || c == 82 ? 1 : .7;
	return m;
}

static const char *describe(int h)
{
	h = (int)PW_CLAMP(h, 0, 23);
	int c = hours[h].code;
	bool n = is_night(h);
	if (c >= 95) return "Thunderstorm";
	if (c == 85 || c == 86) return "Snow showers";
	if (c >= 80) return c == 82 ? "Heavy showers" : "Showers";
	if (c >= 71) return c == 75 ? "Heavy snow" : c == 71 ? "Light snow" : "Snow";
	if (c == 66 || c == 67 || c == 56 || c == 57) return "Freezing rain";
	if (c >= 61) return c == 65 ? "Heavy rain" : c == 61 ? "Light rain" : "Rain";
	if (c >= 51) return "Drizzle";
	if (c >= 45) return "Fog";
	if (c == 3) return "Overcast";
	if (c == 2) return n ? "Some clouds" : "Bright spells";
	return n ? "Clear night" : "Sunny";
}

static void clock_text(char *out, size_t n, double t, bool minutes)
{
	int total = (int)round(t * 60), h = (total / 60) % 24, m = total % 60;
	if (h < 0) h += 24;
	if (m < 0) m += 60;
	if (conf.clock24) snprintf(out, n, "%02d:%02d", h, m);
	else if (minutes) snprintf(out, n, "%d:%02d %s", (h + 11) % 12 + 1, m, h < 12 ? "am" : "pm");
	else if (h == 12) snprintf(out, n, "Noon");
	else snprintf(out, n, "%d %s", (h + 11) % 12 + 1, h < 12 ? "am" : "pm");
}

static int scene_of(int h)
{
	Mood m = mood(h);
	if (m.snow) return SNOW;
	if (m.rain) return m.storm || m.rain > .9 ? STORM : RAIN;
	if (m.fog) return FOG;
	if (m.night) return NIGHT;
	if (m.cover >= 1) return GRAY;
	if (h < sunrise + .8) return DAWN;
	if (h < sunrise + 2.8) return MORNING;
	if (h < sunset - 2.2) return NOON;
	if (h < sunset - .7) return GOLDEN;
	return DUSK;
}
#define scene(h) scene_of(h)

static bool dimmed(int h) { return is_night(h) && scene_of(h) != NIGHT; }

static inline uint32_t blend(uint32_t a, uint32_t b, double t)
{
	uint32_t k = (uint32_t)(t * 256.0);
	uint32_t rb = ((a & 0xff00ff) * (256 - k) + (b & 0xff00ff) * k) >> 8 & 0xff00ff;
	return rb | (((a & 0xff00) * (256 - k) + (b & 0xff00) * k) >> 8 & 0xff00);
}

static uint32_t dim(uint32_t c)
{
	return (uint32_t)((c >> 16 & 255) * .27 + 4) << 16 |
	       (uint32_t)((c >> 8 & 255) * .36 + 7) << 8 |
	       (uint32_t)((c & 255) * .52 + 16);
}

static bool open_sky(int x, int y) { return y >= 0 && y < SKY * 2 && x >= 0 && x < FW && mat[y][x] == AIR; }
static bool water(int x, int y) { return y >= 0 && y < FS && x >= 0 && x < FW && mat[y][x] == LAKE; }


// From here to paint_scene, coordinates are layout units in steps of a half.
#define EACH(x0, x1, y0, y1) for (double y = (y0); y < (y1); y += .5) for (double x = (x0); x < (x1); x += .5)
static double half(double v) { return floor(v * 2) / 2; }
static double speck(double x, double y) { return hash((int)floor(x * 2), (int)floor(y * 2)) - .5; }
static void put(double x, double y, int m, double t) {
    int i = floor(x * 2), j = floor(y * 2);
    if (i >= 0 && i < FW && j >= 0 && j < FS) { mat[j][i] = m; tone[j][i] = PW_CLAMP(t, 0, 1); }
}
static int mat_at(double x, double y) { int i = floor(x * 2), j = floor(y * 2); return i >= 0 && i < FW && j >= 0 && j < FS ? mat[j][i] : AIR; }
static void box(double x0, double x1, double y0, double y1, int m, double t) { EACH(x0, x1, y0, y1) put(x, y, m, t); }

static double masonry(double x, double y) { // courses of blocks with thin joints
    int row = floor(y / 2), i = floor(x * 2) + row % 2 * 3, block = floor(i / 6.0);
    double t = (hash(block, row + 400) - .5) * .17;
    if (fmod(y, 2) >= 1.5) t -= .1; else if (i % 6 == 0) t -= .08;
    return t + speck(x, y) * .05;
}
static void window(double x0, double y0, double w, double h) { // pointed arch, bars, sill
    double lamp = hash((int)(x0 * 3) + 1, (int)y0 + 77), mid = x0 + half(w / 2);
    EACH(x0, x0 + w, y0, y0 + h) {
        double in = w < 2 ? 0 : PW_MAX(0, w / 2 - .5 - (y - y0) * .9);
        if (x < x0 + in || x >= x0 + w - in) { if (w >= 3) put(x, y, STONE, .22); continue; }
        bool bar = (w >= 2 && x == mid && y > y0 + 1) || (w >= 3 && h >= 6 && fmod(y - y0, 3) == 2.5);
        put(x, y, bar ? ROOF : WINDOW, bar ? .08 : lamp);
    }
    if (w >= 2) box(x0 - .5, x0 + w + .5, y0 + h, y0 + h + .5, STONE, 1);
}
static double round_light(double x, double x0, double x1) { // sun from the left; x1 is past the end
    double u = (x + .25 - x0) / (x1 - x0);
    return u < .26 ? .72 + u * 1.05 : .99 - (u - .26) * 1.15;
}
static void drum(double x0, double x1, double top, double base) { // round tower
    EACH(x0, x1, top, base) put(x, y, STONE, x >= x1 - .5 ? .03 : round_light(x, x0, x1) + masonry(x, y));
}
static void ring(double x0, double x1, double y0) { // moulding: a lit edge and its shadow
    for (double x = x0; x < x1; x += .5) { put(x, y0, STONE, round_light(x, x0, x1) + .2); put(x, y0 + .5, STONE, round_light(x, x0, x1)); put(x, y0 + 1, STONE, .06); }
}
static void spire(double cx, double r, double tip, double base) { // shingled roof with a dark eave; cx is its middle
    for (double y = tip; y < base + 1; y += .5) {
        double k = (y - tip) / (base - tip), wide = .3 + (r + .2) * (k * .93 + .07 * pow(k, 6)), a = half(cx - wide + .25), b = half(cx + wide + .25);
        int row = floor((y - tip) / 1.5);
        for (double x = a; x < b; x += .5) {
            double u = b - a > .5 ? (x - a) / (b - a - .5) : .4, turn = asin(PW_CLAMP(u * 2 - 1, -1, 1)) * r * .75; // shingles bunch up toward the edges
            double t = .98 - u * .92 + (hash((int)floor(turn + row % 2 * .5 + 50), row) - .5) * .2;
            if (fmod(y - tip, 1.5) >= 1) t -= .13;
            put(x, y, ROOF, y >= base + .5 ? .02 : y >= base ? .2 - u * .1 : x >= b - .5 && b - a > 1 ? .02 : t);
        }
    }
    for (double y = tip - 3; y < tip; y += .5) put(cx, y, ROOF, y == half(tip - 2) ? .75 : .2);
}
static void turret(double c, double r, double tip, double eaves, double base, double collar) { // roof, wider collar, shaft
    double a = half(c + .5 - r - .5), b = half(c + .5 + r + .5), in = collar > 0 ? .5 : 0;
    drum(a + in, b - in, eaves + 1, base);
    if (collar > 0) { drum(a, b, eaves + 1, eaves + collar); ring(a, b, eaves + collar - .5); ring(a, b, eaves + 1.5); }
    spire(c + .5, r + 1.4, tip, eaves);
}
static void wall(double x0, double x1, double top, double base, double light) {
    EACH(x0, x1, top, base) put(x, y, STONE, (y < top + 1 ? light - .35 : x >= x1 - .5 ? .15 : light) + masonry(x, y));
}
static void gable(double c, double r, double tip, double eaves, double base) { // steep front with coping stones
    double cx = c + .5;
    for (double y = tip; y < base; y += .5) {
        double w = y < eaves ? .3 + (r + .2) * (y - tip) / (eaves - tip) : r + .5, a = half(cx - w + .25), b = half(cx + w + .25);
        for (double x = a; x < b; x += .5)
            put(x, y, STONE, x >= b - .5 ? .05 : y < eaves ? x < a + 1 ? 1 : x >= b - 1 ? .3 : x < a + 1.5 ? .3 : .8 + masonry(x, y) : x < a + .5 ? 1 : .8 + masonry(x, y) - (x >= b - 1.5 ? .25 : 0));
    }
    for (double y = tip - 2; y < tip; y += .5) put(cx, y, STONE, y == half(tip - 1.5) ? 1 : .4);
}
static void shingles(double x, double y, double top, double light) { // one pixel of a flat roof
    int row = floor((y - top) / 1.5);
    put(x, y, ROOF, light + (hash((int)floor(x * .8 + row % 2 * .5), row + 7) - .5) * .22 - (fmod(y - top, 1.5) >= 1 ? .14 : 0));
}
static double along(const double (*p)[2], int n, double at) { // height of an outline given as points
    for (int i = 1; i < n; i++) if (at <= p[i][0]) return mix(p[i - 1][1], p[i][1], PW_CLAMP((at - p[i - 1][0]) / (p[i][0] - p[i - 1][0]), 0, 1));
    return p[n - 1][1];
}

// Rock made of slanted slabs that lean away from the middle: lit on the upper left, a deep crack under each.
static void crag(const double (*edge)[2], int n, int middle) {
    for (double x = edge[0][0]; x < edge[n - 1][0]; x += .5) {
        double from = half(along(edge, n, x) + (noise(x / 1.3, 51) - .5) * 2);
        for (double y = from; y < SHORE; y += .5) {
            double joint = middle + (y - 134) * .15 + (noise(y / 5, middle) - .5) * 6;
            bool left = x < joint;
            double wob = (noise(x / 9, y / 9 + 40) - .5) * 7 + (noise(x / 2.2, y / 2.2 + 9) - .5) * 1.8, slant = left ? x + y * .95 : 400 - x + y * .8;
            double p = (slant + wob) / 10.5;
            int slab = floor(p);
            double fp = p - slab, q = (left ? y - x * .5 : y + x * .5) / 13 + hash(slab, left) * 7 + (noise(x / 2, y / 2 + 80) - .5) * .12, fq = q - floor(q);
            double rank = hash(slab, (int)floor(q) + 300), t;
            if (left) t = fp < .1 ? .02 : fp < .3 ? .26 : fp < .36 ? 1 : fp < .62 ? .92 - rank * .3 : .62 - rank * .2 - (fp - .62) * .7;
            else t = fp < .1 ? .02 : fp < .42 ? .28 : fp < .8 ? .8 - rank * .35 : fp > .94 ? .75 : .42;
            if (fq > .93) t = .06; else if (fq > .76) t *= .6; else if (fq < .06) t += .15;
            if (fabs(x - joint) < 1) t = .05;
            double vein = noise((x + (left ? y : -y)) / 1.6, (left ? y - x : y + x) / 7); // strata and hairline cracks
            t += (vein - .5) * .26;
            if (fabs(noise(x / 4 + 30, y / 4) - .5) < .025 && t > .3) t *= .5;
            t *= 1 - .4 * smooth((y - 140) / 18);
            double moss = noise(x / 7, y / 4 + 70) + (noise(x / 1.5, y / 1.2 + 70) - .5) * .35 - (y - from) / 24 - (y - 136) / 40;
            bool green = moss > .22 && t > .1;
            put(x, y, green ? GRASS : ROCK, y >= SHORE - .5 ? .02 : t + speck(x, y) * (green ? .3 : .1));
        }
    }
}
static void fir(double cx, double base, double height, int m, double t) {
    double step = PW_MAX(1.5, height / 9);
    for (double y = 0; y < height; y += .5) {
        double k = y / height, tier = fmod(y, step) / step, wide = y < 1.5 ? .25 : height * .25 * k * (.45 + .7 * tier);
        double l = wide + speck(cx * 3, y) * 1.6 * k, r = wide + speck(cx * 5 + 9, y) * 1.6 * k;
        if (y > height - 1.5) l = r = PW_MAX(.5, height * .02);
        for (double x = -half(PW_MAX(l, 0)); x <= PW_MAX(r, 0); x += .5)
            if (y < 2 || tier < .85 || hash((int)((cx + x) * 2), (int)(y * 2)) > .35) put(cx + x, base - height + y, m, t + (x < 0 ? .12 : 0) * (m != FRONT));
    }
}

static void build_castle(void) {
    // mountains on both sides, then wooded hills, then the lake
    for (double x = 0; x < W; x += .5) {
        double l = x < 14 ? 105 + fabs(x - 11) * .55 : 107 + (x - 14) * .72, r = x > 214 ? 101 + (x - 214) * .25 : 101 + (214 - x) * .68;
        double top = PW_MIN(l, r) + (noise(x / 3, 11) - .5) * 5 + (noise(x, 12) - .5) * 1.2;
        double second = PW_MIN(118 + x * .33, 116 + (230 - x) * .3) + (noise(x / 5, 21) - .5) * 5 + (noise(x / .8, 22) - .5) * 1.2;
        for (double y = half(PW_MAX(top, 0)); y < SHORE; y += .5) {
            double spine = (x < 115 ? 11 : 214) + (y - 102) * .35 + (noise(y / 4, 8) - .5) * 9;
            double gully = noise((x + y) / 4, y / 6) * .6 + noise((x - y * .6) / 1.4, y / 3 + 30) * .4;
            put(x, y, FAR, (x < spine ? .85 : .42) + (gully - .5) * .6 + (y - 120) * .008);
            if (y > second) put(x, y, FAR, .14 + (y - second) * .008 + (noise(x / 2, y / 2) - .5) * .12);
        }
        double woods = PW_MIN(126 + x * .12, 124 + (230 - x) * .1);
        for (double y = half(woods + 6); y < SHORE; y += .5) put(x, y, HILL, .15 + (y - woods) * .014);
    }
    for (int row = 0; row < 3; row++) for (double x = row * .7; x < W; x += 1.8) {
        double base = PW_MIN(131 + x * .12, 129 + (230 - x) * .1) + row * 4;
        fir(half(x + hash(x * 2, 60 + row)), base + 2, 7 + hash(x * 2, 61 + row) * 7, HILL, .62 - row * .2 + hash(x * 2, 62) * .16);
    }
    box(0, W, 143, SCENE, LAKE, 0);

    // viaduct: rail, deck, a forest of thin piers
    for (double x = 98; x < 143; x += .5) for (double y = 133; y < SHORE - .5; y += .5) {
        double bay = fmod(x - 97, 4);
        if (y < 133.5) put(x, y, STONE, 1);
        else if (y < 134) put(x, y, STONE, .5);
        else if (y < 136.5) put(x, y, fmod(x, 1.5) == 0 ? STONE : WINDOW, fmod(x, 1.5) == 0 ? .7 : 1);
        else if (y < 137) put(x, y, STONE, 1);
        else if (y < 139) put(x, y, STONE, (y >= 138.5 ? .15 : .68) + masonry(x, y));
        else {
            double in = PW_MAX(0, 1.2 - (y - 139) * .8); // pointed heads between the piers
            if (bay >= 1 - in && bay < 3 + in) put(x, y, STONE, (bay < 1.5 ? .95 : bay < 2.5 ? .6 : .22) - (y - 139) * .012 + masonry(x, y) * .6);
            else put(x, y, WINDOW, 1);
        }
    }
    static const double west[][2] = { { 23, 157 }, { 27, 150 }, { 31, 144 }, { 35, 138 }, { 37, 134 }, { 100, 134 }, { 105, 141 }, { 109, 149 }, { 115, 158 } };
    static const double east[][2] = { { 126, 157 }, { 133, 149 }, { 138, 142 }, { 142, 135 }, { 208, 135 }, { 213, 141 }, { 217, 147 }, { 223, 158 } };
    crag(west, PW_ARRAY_LEN(west), 78);
    crag(east, PW_ARRAY_LEN(east), 172);

    // great hall: tall narrow buttresses that end in pinnacles against the roof
    for (double y = 103; y < 116; y += .5) for (double x = half(44 - (y - 103) * 7 / 12); x < 73; x += .5)
        if (y < 104) put(x, y, ROOF, y == 103 ? .05 : .95); else shingles(x, y, 103, .9 - (y - 103) * .035 - (x - 37) * .006);
    for (int i = 0; i < 5; i++) { // dormers
        double x0 = 45 + i * 5.5, y0 = 106.5;
        for (double y = 0; y < 3; y += .5) for (double x = -y * .5; x <= y * .5; x += .5) put(x0 + x, y0 + y - 1, ROOF, x < 0 ? 1 : .1);
        put(x0, y0 + 1.5, WINDOW, hash(i, 5)); put(x0, y0 + 1, WINDOW, hash(i, 5));
    }
    wall(37, 70, 116, 132, .55);
    ring(37, 70, 117); box(37, 70, 126, 126.5, STONE, .9);
    for (double x = 38; x < 70; x += 3) {
        double lamp = hash((int)x, 118);
        for (double y = 119; y < 126; y += .5) for (double i = 0; i < 1.5; i += .5) if (y > 119 || i == .5) put(x + i - .5, y, i == .5 && fmod(y, 2) == 1 ? ROOF : WINDOW, i == .5 && fmod(y, 2) == 1 ? .1 : lamp);
        box(x - .5, x + 1, 127.5, 131, STONE, .12);
        double top = 110.5 + fmod(x, 2) * 1.5;
        for (double y = top; y < 132; y += .5) {
            put(x + 1, y, STONE, y < top + 1.5 ? .8 : 1);
            if (y > top + 1) put(x + 1.5, y, STONE, .72 + masonry(x, y));
            if (y > top + 2) put(x + 2, y, STONE, y < 116 ? .05 : .22);
            if (y > 122) put(x + .5, y, STONE, .9); // stepped foot
        }
    }
    for (double y = 104; y < 118; y += .5) { double x = half(73 - (y - 104) * 5 / 13); put(x - 1, y, STONE, 1); put(x - .5, y, STONE, .9); put(x, y, STONE, .6); put(x + .5, y, STONE, .35); put(x + 1, y, STONE, .05); }
    turret(42, 1, 94, 100, 106, 0);
    turret(56, 1.5, 85, 99, 106, 0);
    turret(72.5, 1, 94, 100, 109, 0);
    window(42, 102.5, 1, 2); window(56, 102, 1, 2.5);

    // the great tower
    drum(75, 94, 97, 134);
    for (int row = 0; row < 7; row++) for (int i = 0; i < 5; i++) { // windows follow the curve
        double x = half(84.5 + 8.6 * sin((i - 2) * .52 + (row % 2) * .26));
        if (hash(i, row + 60) > .2 && x < 92.5) { window(x, 101 + row * 3.5, x < 78 || x > 90 ? .5 : 1, 1.5); }
    }
    for (double x = 74; x < 95; x += .5) { put(x, 115, STONE, x < 81 ? .5 : 1); if (x > 80) { put(x, 115.5, STONE, .6); put(x, 116, STONE, .08); } }
    drum(73, 96, 90, 98);
    ring(73, 96, 90.5); ring(73, 96, 95.5);
    for (int i = -4; i <= 4; i++) { double x = half(84.5 + 11 * sin(i * .33)); window(x, 92, abs(i) > 3 ? .5 : 1, 2.5); }
    for (double x = 74; x < 95; x += .5) if (fmod(x, 1.5) < 1) put(x, 97, STONE, round_light(x, 74, 95)); else { put(x, 97, STONE, .05); put(x, 97.5, STONE, .05); } // corbels
    box(75, 94, 98, 98.5, STONE, .12);
    spire(84.5, 11.8, 54, 89);
    for (int row = 0; row < 7; row++) for (int i = -2; i <= 2; i++) { // little dormers in rows round the roof
        double y = 61 + row * 4, x = half(84.5 + (y - 54) / 35 * 11 * sin(i * .55 + (row % 2) * .27));
        if (mat_at(x + 1, y) != ROOF || mat_at(x - 1, y) != ROOF || hash(i + 9, row + 20) < .3) continue;
        put(x, y - .5, ROOF, 1); put(x + .5, y, ROOF, .05); put(x - .5, y, ROOF, .9); put(x, y, WINDOW, hash(i + 9, row)); put(x, y + .5, WINDOW, hash(i + 9, row));
    }
    // a small round turret standing out from its roof
    for (double y = 71; y < 83; y += .5) for (double x = 78; x < 79.5 - PW_MAX(0, y - 78) * .5; x += .5) // the shadow it throws on the shingles
        if (mat_at(x, y) == ROOF) put(x, y, ROOF, .1);
    for (double y = 77.5; y < 83; y += .5) for (double x = half(73.5 + pow((y - 77.5) / 5.5, 1.4) * 3); x < 78 - (y - 77.5) * .2; x += .5) // stone bracket
        put(x, y, STONE, round_light(x, 73, 78.5) - .12 - (y - 77.5) * .05 - (fmod(y, 2) >= 1.5 ? .2 : 0));
    drum(73, 78.5, 71, 77.5);
    ring(72.5, 79, 76.5);
    spire(75.5, 3.3, 62, 70.5);
    window(75, 73, 1, 2.5); window(77.5, 73, .5, 2.5);

    // chapel leaning on the tower
    for (double y = 108; y < 119; y += .5) for (double x = half(72 - (y - 108) / 4); x < 77 - (y - 108) / 3; x += .5) shingles(x, y, 108, y < 108.5 ? .1 : .72 - (y - 108) * .03);
    wall(69, 73, 117, 128, .7); window(70, 120, 1, 5);
    gable(77, 5, 107, 119, 128);
    put(77, 110.5, WINDOW, .3); put(77.5, 110.5, WINDOW, .3); put(77, 111, WINDOW, .3); put(77.5, 111, WINDOW, .3); // rose
    window(76, 114, 3, 12.5);
    for (int i = 0; i < 2; i++) { double x = i ? 82 : 72; box(x, x + .5, 116, 128, STONE, 1); box(x + .5, x + 1, 116.5, 128, STONE, .6); box(x + 1, x + 1.5, 117, 128, STONE, .1); put(x, 115.5, STONE, .8); }

    // middle court
    EACH(94, 114, 109, 117) shingles(x, y, 109, y < 109.5 ? .1 : y >= 116.5 ? 0 : .78 - (y - 109) * .05);
    turret(98, 1, 103, 107, 110, 0);
    turret(109, 1, 102, 107, 111, 0);
    wall(94, 114, 117, 134, .72);
    ring(94, 114, 118);
    window(104, 121.5, 5, 9);
    window(98, 122.5, 2, 6);
    window(111, 122.5, 1, 5);
    box(94, 114, 132, 132.5, STONE, .95); box(94, 114, 132.5, 133, STONE, .3);
    turret(120, 1.4, 98, 106, 134, 0);
    window(120, 109, 1, 2);
    turret(116, 3.6, 88, 113, 134, 5);
    window(113.5, 115.5, 1, 1.5); window(116, 115.5, 1, 1.5); window(118.5, 115.5, .5, 1.5);
    window(115.5, 122, 1.5, 4); window(117, 128, 1, 3);
    wall(121, 128, 125, 134, .62);
    for (double x = 120; x < 128; x += .5) { put(x, 124.5, GRASS, .8); put(x, 125, GRASS, .4); if (fmod(x, 1.5) < .5) put(x, 124, GRASS, .9); }
    ring(120.5, 128, 126.5);
    window(121.5, 129, 2, 4); window(124.5, 129, 2, 4);

    // the tall keep and the crowd of spires around it
    turret(131, 3.4, 98, 112, 134, 5);
    window(129, 114.5, 1, 1.5); window(131.5, 114.5, 1, 1.5);
    window(130, 120, 1, 4); window(132, 126, 1, 4);
    turret(153, 1.8, 70, 84, 112, 4);
    turret(157, 1.2, 74, 83, 112, 0);
    window(153, 86, 1, 1.5);
    drum(140, 155, 90, 134);
    for (double y = 80; y < 100; y += .5) for (double x = half(147 + (y - 80) / 5); x < PW_MIN(150 + (y - 80) / 2, 154.5); x += .5) shingles(x, y, 80, x < 148.5 + (y - 80) / 5 ? .8 : .32);
    for (double y = 91; y < 112; y += 6) { ring(150, 156, y); window(152, y + 2, 1, 3); window(154, y + 2, .5, 3); }
    gable(146, 4, 80, 88, 118);
    window(145, 86, 3, 3.5); window(146, 94, 1.5, 5); window(146, 102, 1.5, 5);
    ring(142.5, 150.5, 91);
    box(142, 142.5, 88, 118, STONE, 1);
    box(140, 141, 86, 118, STONE, .55); box(141, 142, 86, 118, STONE, .06);
    turret(141.5, 1, 81, 87, 92, 0);
    turret(159, 3.6, 85, 102, 134, 6);
    window(157, 104.5, 1, 2); window(159.5, 104.5, 1, 2);
    ring(156, 163, 117.5);
    window(158, 111, 1, 4); window(160, 121, 1, 4); window(157, 124, 1, 4);
    turret(139, 1, 104, 111, 114, 0);
    gable(139, 3, 113, 119, 134);
    window(138, 119, 3, 6); window(138, 128.5, 3, 4.5);
    ring(136.5, 142.5, 126.5);

    // east wing
    turret(178, 4, 87, 104, 134, 0);
    turret(190, 4.4, 84, 103, 134, 0);
    for (double y0 = 109; y0 < 122; y0 += 6) { ring(173.5, 183, y0); ring(185, 195, y0); }
    for (double y0 = 105.5; y0 < 130; y0 += 6) { window(175.5, y0, 1, 3); window(178, y0, 1, 3); window(180.5, y0, .5, 3); window(187, y0, 1, 3); window(189.5, y0, 1, 3); window(192, y0, 1, 3); }
    for (double y = 115; y < 124; y += .5) for (double x = half(163 - (y - 115) / 3); x < 187 + (y - 119) / 2; x += .5) if (x < 166 || (x > 171 && y >= 117)) {
        if (fabs(y - 117) < .4 || y == 120.5 || y >= 123.5) put(x, y, ROOF, .03); else shingles(x, y, 115, y == 121 ? 1 : .8 - (y - 115) * .03);
    }
    wall(161, 190, 124, 134, .7);
    ring(173, 189, 125);
    for (double x = 174; x < 188; x += 2) { window(x, 127.5, 1, 4.5); box(x + 1.5, x + 2, 127, 132.5, STONE, 1); }
    window(162, 126, 1.5, 5);
    turret(169, 1, 104, 114, 116, 0);
    gable(169, 4, 114, 121, 136);
    window(168, 120, 3, 8); window(168, 130, 3, 5.5);
    ring(164.5, 174.5, 128.5);
    turret(150, 3.7, 95, 110, 142, 6);
    window(148, 112.5, 1, 2); window(150, 112.5, 1, 2); window(152, 112.5, .5, 2);
    window(149, 119, 1, 4); window(151, 126, 1, 4); window(149, 133, 1, 4);

    // terraces along the cliff
    EACH(171, 210, 133, 137) put(x, y, STONE, y < 133.5 ? 1 : y < 134 ? .8 : y < 134.5 ? .2 : y >= 136 ? .1 : .62 + masonry(x, y));
    for (double x = 171; x < 210; x += 1.5) { put(x, 132.5, STONE, .9); put(x + .5, 132.5, STONE, .5); }
    fir(202, 133, 9, WOOD, .05); fir(198, 133, 5, WOOD, .2); fir(206, 133, 4, WOOD, .15);
    EACH(34, 58, 131, 135) put(x, y, STONE, y < 131.5 ? .4 : y < 132.5 ? 1 : y >= 134 ? .04 : .75 + masonry(x, y));
    EACH(65, 100, 127, 134) {
        double post = fmod(x, 1.5);
        put(x, y, STONE, y < 127.5 ? 1 : y < 128 ? .75 : y < 128.5 ? .1 : y < 129 ? 1 : y < 129.5 ? .7 : y >= 133 ? .6 + masonry(x, y) : post == 0 ? .85 : post == .5 && (y == 130.5 || y == 131) ? .5 : .08);
    }
    for (double x = 73; x < 100; x += 12.5) { box(x, x + .5, 126.5, 135, STONE, 1); box(x + .5, x + 1.5, 126.5, 135, STONE, .7); box(x + 1.5, x + 2, 127, 135, STONE, .1); }
    turret(61, 3, 120, 127, 139, 0);
    ring(57.5, 65.5, 128.5); window(60, 131, 1, 3); window(63, 131, 1, 3);
    for (double x = 101; x < 142; x += 8) { box(x, x + .5, 130.5, 133, ROOF, .1); put(x, 130, WINDOW, .01); put(x, 129.5, WINDOW, .01); put(x + .5, 130, WINDOW, .01); } // lanterns

    // boathouse
    EACH(82, 92, 149, 161) if (y > 153 || x > 82 + (153 - y) / 3) {
        if (y < 149.5) put(x, y, ROOF, 1); else if (y < 153) shingles(x, y, 149, .66); else put(x, y, y < 154 ? ROOF : STONE, y < 154 ? .03 : .32 + masonry(x, y));
    }
    window(84, 155.5, 1, 2.5); window(87.5, 155.5, 1, 2.5);
    gable(94, 3, 149, 155, 161);
    window(93, 153.5, 3, 7.5);
    box(97, 104, 158, 158.5, STONE, .7); for (double x = 98; x < 104; x += 2) box(x, x + .5, 158.5, 160, ROOF, .1); // jetty

    // our side of the lake
    for (double x = 0; x < W; x += .5) {
        double edge = SCENE - 14 * (1 - smooth(x / 70)) - 12 * smooth((x - 165) / 65) - 1 + noise(x / 2, 90);
        for (double y = half(edge); y < SCENE; y += .5) put(x, y, FRONT, 0);
        if (x < 60 || x > 174) for (int n = 0; n < 2; n++) if (speck(x, 20 + n) > -.1) {
            double lean = speck(x, 40 + n) * .9, len = 2 + hash((int)(x * 2), 30 + n) * 8;
            for (double i = 0; i < len; i += .5) put(x + lean * i * i / len, edge - i, FRONT, 0);
        }
    }
    static const double firs[][3] = { { 8, 174, 44 }, { 22, 175, 27 }, { 33, 176, 13 }, { 221, 175, 45 }, { 207, 176, 29 }, { 197, 177, 13 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(firs); i++) fir(firs[i][0], firs[i][1], firs[i][2], FRONT, 0);
}

// ---------- drawing the coast ----------
#define SEA 122
static double beach(double x) { return 166 - 5 * smooth((x - 120) / 90) + 2.5 * smooth((60 - x) / 60) + (noise(x / 13, 71) - .5) * 3; } // where the sand begins

// A sea stack: columns of basalt, lit from the left, wet and dark at the foot, green on top. An arch leaves a hole.
static void stack(double cx, double r, double top, double foot, double lean, double arch_x, double arch_r, double arch_h) {
    for (double y = top - 3; y < foot; y += .5) {
        double k = PW_CLAMP((y - top) / (foot - top), 0, 1), w = r * (.5 + .5 * pow(k, .8)), mid = cx + lean * (1 - k);
        double l = mid - w - (noise(y / 5, cx) - .5) * r * .34, e = mid + w + (noise(y / 4, cx + 9) - .5) * r * .34;
        for (double x = half(l); x < e; x += .5) {
            double crown = top + (noise(x / 3.5, cx + 20) - .5) * 6 + pow(fabs(x - mid) / (w + .1), 3) * 5, u = (x - l) / (e - l);
            if (y < crown) continue;
            double ax = (x - arch_x) / PW_MAX(arch_r, .1), ay = (foot - y) / PW_MAX(arch_h, .1);
            if (arch_r > 0 && fabs(ax) < 1 && ay < sqrt(1 - ax * ax) + (noise(x, y / 2) - .5) * .12) continue;
            double column = noise(x / 1.5 + (y - top) * .05, y / 13 + cx), ledge = noise(x / 6, y / 2.1 + cx), t = u < .16 ? .95 : .84 - u * .74;
            t += (column - .5) * .55 + (ledge - .5) * .3;
            if (column < .3) t -= .2;
            if (arch_r > 0 && ax >= 1 && ax < 1.35 && ay < .9) t = .85; // light through the arch
            if (y > foot - 4 - noise(x / 2, 5) * 2) t = t * .4;
            double moss = 3 + noise(x / 2, cx + 40) * 6 - (y - crown);
            put(x, y, moss > 0 ? GRASS : ROCK, moss > 0 ? .85 - u * .55 + speck(x, y) * .3 : t + speck(x, y) * .1);
        }
    }
}
static double ground(double x) { for (double y = 60; y < SHORE; y += .5) if (mat_at(x, y) == ROCK || mat_at(x, y) == GRASS) return y; return SHORE; }
static void grove(double x0, double x1, double step, double low, double high, int seed) { // firs standing on whatever rock is there
    for (double x = x0; x < x1; x += step * (.7 + hash(x * 2, seed) * .6)) {
        double size = low + hash(x * 2, seed + 1) * (high - low), mid = 1 - fabs((x - x0) / (x1 - x0) - .5);
        fir(half(x), ground(x) + 1.5, size * (.55 + .5 * mid), HILL, .3 + hash(x * 2, seed + 2) * .35);
    }
}
static void driftwood(double x0, double y0, double len, double thick, double slope, int m) {
    for (double u = 0; u < len; u += .25) {
        double y = y0 + u * slope + (noise(u / 6, x0) - .5) * 1.6, w = thick * (1 - .45 * u / len);
        for (double v = 0; v < w; v += .5) put(x0 + u, y - v, m, m == FRONT ? 0 : v >= w - .5 ? 1 : v < .5 ? .1 : .82 - .5 * (1 - v / w) + (noise(u / 3, v * 2 + x0) - .5) * .5);
    }
}

static void build_coast(void) {
    for (double x = 0; x < W; x += .5) { // headlands fading into the distance
        double a = SEA - 15 * smooth((x - 128) / 60) - (noise(x / 9, 31) - .3) * 6 * smooth((x - 118) / 26) - noise(x / 1.3, 32) * 2 * smooth((x - 124) / 12);
        double b = SEA - 8 * smooth((36 - x) / 34) - noise(x / 7, 33) * 4 * smooth((44 - x) / 26);
        for (double y = half(a); y < SEA; y += .5) put(x, y, FAR, .75 - (x - 128) * .003 + (noise(x / 3, y / 3) - .5) * .4);
        for (double y = half(b); y < SEA; y += .5) put(x, y, FAR, .55 + (noise(x / 3, y / 3 + 9) - .5) * .3);
        double c = SEA + 1 - 11 * smooth((x - 160) / 40) - noise(x / 5, 35) * 4 * smooth((x - 152) / 16);
        for (double y = half(c); y < SEA + 1; y += .5) put(x, y, FAR, .12 + (noise(x / 2, y / 2) - .5) * .12);
    }
    box(0, W, SEA, SCENE, LAKE, 0);

    stack(121, 3.4, 113, 128, 0, 0, 0, 0); // far ones first
    stack(130, 2.2, 117, 127, .5, 0, 0, 0);
    stack(152, 13, 101, 134, 2, 148, 5.2, 21);
    grove(145, 163, 2.6, 5, 10, 300);
    stack(20, 6, 108, 135, 1.5, 0, 0, 0);
    grove(17, 26, 2.4, 4, 8, 310);
    stack(44, 4.2, 103, 140, -1.5, 0, 0, 0);
    stack(70, 19, 88, 143, -2, 0, 0, 0); // the big one
    grove(57, 81, 2.1, 8, 16, 320);
    stack(94, 3.6, 109, 145, 1.5, 0, 0, 0);
    stack(100, 1.8, 126, 146, 0, 0, 0, 0);
    stack(34, 2.6, 131, 144, 0, 0, 0, 0);

    // the near bluff: forest, keeper's house, lighthouse
    static const double bluff[][2] = { { 171, 157 }, { 174, 149 }, { 177, 141 }, { 180, 131 }, { 184, 121 }, { 188, 115 }, { 194, 112 }, { 214, 111 }, { 222, 107 }, { 230.5, 104 } };
    crag(bluff, PW_ARRAY_LEN(bluff), 150);
    for (double x = 184; x < W; x += .5) for (double y = half(along(bluff, PW_ARRAY_LEN(bluff), x)) - .5, end = y + 3 + noise(x / 2, 44) * 4; y < end; y += .5) put(x, y, GRASS, .85 - (end - y < 2 ? .5 : 0) + speck(x, y) * .3);
    grove(207, 231, 2.2, 15, 27, 330);
    grove(213, 231, 2.6, 9, 15, 340);
    EACH(203, 213, 104.5, 112) { // house
        double roof = 104.5 + fabs(x - 204) * 0;
        if (y < 108) { if (x > 203 + (108 - y) * .3 && x < 213 - (108 - y) * .3) shingles(x, y, roof, .75 - (x - 203) * .03); }
        else if (x >= 203.5 && x < 212.5) put(x, y, STONE, y < 108.5 ? .1 : x < 204 ? 1 : .72 - (x - 203) * .02);
    }
    box(210, 211, 102.5, 105, STONE, .5);
    window(205, 109, 1, 1.5); window(207.5, 109, 1, 1.5); window(210, 109, 1, 1.5);
    for (double y = 90; y < 113; y += .5) { // tower, wider at the foot, with a red band
        double w = 2.3 + (y - 90) * .055;
        for (double x = half(196.5 - w); x < 196.5 + w; x += .5) { double u = (x - 196.5 + w) / (2 * w); put(x, y, y >= 97 && y < 102 ? ROOF : STONE, (u < .3 ? 1 : 1.05 - u * .85)); }
    }
    window(196, 104, 1, 2); window(196, 94, 1, 2);
    box(193, 200, 89, 90, STONE, .95); box(193, 200, 90, 90.5, STONE, .1);
    for (double x = 193; x < 200; x += 1) put(x, 88, ROOF, .1);
    box(194.5, 198.5, 85, 89, WINDOW, .001);
    box(194.5, 195, 85, 89, ROOF, .1); box(198, 198.5, 85, 89, ROOF, .05);
    for (double y = 81.5; y < 85; y += .5) { double w = .4 + (y - 81.5) * .75; for (double x = half(196.5 - w); x < 196.5 + w; x += .5) put(x, y, ROOF, x < 196.5 ? .85 : .3); }
    box(196, 196.5, 80, 81.5, ROOF, .2);

    // foam lives where rock meets water
    memset(surf, 0, sizeof surf);
    for (int x = 0; x < FW; x++) for (int y = SEA * 2, since = 99; y < FS; y++) { if (mat[y][x] == ROCK) since = 0; else if (mat[y][x] == LAKE && since < 6) surf[y][x] = ++since; }

    // sand, pebbles, logs
    for (double x = 0; x < W; x += .5) for (double y = half(beach(x)); y < SCENE; y += .5) {
        double wet = y - beach(x);
        put(x, y, SAND, (wet < 5 ? .16 + wet * .05 : .52) + (noise(x / 9, y / 1.6) - .5) * .35 + speck(x, y) * .22);
    }
    for (int i = 0; i < 26; i++) { double x = hash(i, 401) * W, y = beach(x) + 2 + hash(i, 402) * 9; put(x, y, ROCK, .7); put(x + .5, y, ROCK, .25); put(x, y + .5, SAND, .05); }
    box(116, 152, 176.5, 177.5, SAND, 0); box(88, 106, 173.5, 174.5, SAND, 0);
    driftwood(116, 177, 36, 4, -.05, STONE); driftwood(134, 173, 12, 2, -.4, STONE); driftwood(88, 174, 18, 2.5, .03, STONE);

    // the dune we stand on
    for (double x = 0; x < W; x += .5) {
        double edge = SCENE - 15 * (1 - smooth(x / 80)) - 9 * smooth((x - 170) / 60) - 1.5 + noise(x / 2, 90);
        for (double y = half(edge); y < SCENE; y += .5) put(x, y, FRONT, 0);
        if (x < 74 || x > 168) for (int n = 0; n < 2; n++) if (speck(x, 20 + n) > -.05) { // beach grass, bent by the wind
            double lean = .5 + speck(x, 40 + n) * .7, len = 3 + hash((int)(x * 2), 30 + n) * 8;
            for (double i = 0; i < len; i += .5) put(x + lean * i * i / len, edge - i, FRONT, 0);
        }
    }
    fir(9, 172, 50, FRONT, 0); fir(20, 174, 25, FRONT, 0); fir(224, 176, 30, FRONT, 0);
    driftwood(30, 173, 40, 3.5, .09, FRONT); driftwood(52, 172, 11, 1.5, -.55, FRONT);
}

// ---------- drawing Rivendale ----------
#define POOL 165 // where the banks meet the pool
static const uint32_t k_pw_leaves0[SCENES][3] = { // trees that turn pink at sunrise and orange at sunset
    [DAWN] = { 0x74405f, 0xc96c76, 0xf7b094 }, [MORNING] = { 0x2a5a46, 0x6f9a4c, 0xd0d272 }, [NOON] = { 0x1d5a4a, 0x4f9a40, 0xb4d850 },
    [GOLDEN] = { 0x35502e, 0x8c903a, 0xe8ca54 }, [DUSK] = { 0x571d1c, 0xb24a24, 0xf49038 }, [NIGHT] = { 0x0a1a30, 0x17384c, 0x336272 },
    [STORM] = { 0x11262a, 0x274440, 0x4d6c58 }, [RAIN] = { 0x22423c, 0x46704e, 0x86a86a }, [GRAY] = { 0x2c5245, 0x578a50, 0xa4c072 },
    [FOG] = { 0x5b726a, 0x81998c, 0xaabda8 }, [SNOW] = { 0x5d7696, 0xaec0d4, 0xffffff },
};
static uint32_t foam_color(int s) { return s == NIGHT ? 0x9db4d0 : s == DAWN ? 0xfff0e2 : s == DUSK ? 0xffe2b0 : s == STORM ? 0xb4c4cc : 0xffffff; }
static const double landings[][3] = { { 71, 171, 9 }, { 117, 164, 7 }, { 133, 165, 8 }, { 149, 164, 7 }, { 193, 171, 8 } }; // x, y, width of each waterfall's foot

// A mountain wall: steep faces between gullies, green on the ledges, paler toward the foot.
static void mountain(const double (*edge)[2], int n, int seed, double haze, double green) {
    for (double x = edge[0][0]; x < edge[n - 1][0]; x += .5) {
        double rough = (noise(x / 4, seed) - .5) * 5 + (noise(x / 1.2, seed + 1) - .5) * 1.8, top = along(edge, n, x) + rough;
        for (double y = half(top); y < 146; y += .5) {
            double deep = y - top, bend = (noise(x / 14, y / 30 + seed) - .5) * 9, u = x + bend + deep * .12;
            double face = noise(u / 8, y / 60 + seed), groove = noise(u / 2.2, y / 16 + seed + 5), fine = noise(u / .9, y / 6 + seed + 9);
            double turn = noise((u + 2.5) / 8, y / 60 + seed) - face; // which way this face looks
            double slope = along(edge, n, x + 5) - along(edge, n, x - 5);
            double t = .5 + PW_CLAMP(turn * 2.6, -.36, .36) - PW_CLAMP(slope * .012, -.16, .2) + (groove - .5) * .5 + (fine - .5) * .22;
            if (groove < .26) t -= .16;
            double ledge = noise(x / 7 + deep * .06, y / 8 + seed + 20) + (noise(x / 1.6, y / 1.3 + seed) - .5) * .4;
            bool grass = deep < 2.5 + noise(x / 3, seed + 30) * 6 || ledge > 1.02 - green - deep * .0015;
            if (grass) t = .38 + (t - .5) * .5 + (noise(x / 1.3, y / 1.1 + seed) - .5) * .7 + (deep < 1.5 ? .25 : 0);
            double fade = PW_CLAMP(haze + smooth((y - 104) / 40) * .45, 0, 1);
            put(x, y, bayer(floor(x * 2), floor(y * 2)) < fade * .9 - .25 ? FAR : grass ? MEADOW : CLIFF, mix(t, .55, fade * .6));
        }
    }
}
// Leaves in round clumps, each lit from the upper left; the lower ones stand in front.
static void tree(double cx, double cy, double rx, double ry, int seed, int m) {
    int n = m == LEAF ? 7 + rx * ry / 9 : 8 + 3.2 * PW_MAX(rx, ry) / PW_MIN(rx, ry) + rx * ry / 5;
    for (int i = 0; i < n; i++) {
        double v = (i + .5) / n * 2 - 1, a = hash(i, seed) * 2 - 1, r = PW_MIN(rx, ry) * (.3 + hash(i, seed + 1) * .22);
        double px = cx + a * (rx - r * .6) * sqrt(1 - v * v * .8), py = cy + v * (ry - r * .5);
        for (double y = half(py - r * 1.2); y < py + r * 1.2; y += .5) for (double x = half(px - r * 1.25); x < px + r * 1.25; x += .5) {
            double dx = (x - px) / r, dy = (y - py) / r, d = hypot(dx, dy) + (noise(x / .9 + seed, y / .9) - .5) * .55;
            if (d > 1) continue;
            double t = .56 - dx * .2 - dy * .4 - (y - cy) / ry * .14 - a * .1 + (noise(x / 1.1, y / .8 + seed) - .5) * .55;
            if (m == GRASS) t = t * .8 - .1; // pine needles are darker
            put(x, y, m, d > .86 && dy > .1 ? (m == BLOOM ? .15 : .04) : t);
        }
    }
}
// A boulder: a few flat faces, a bright shoulder, a dark foot, moss on top.
static void boulder(double cx, double cy, double rx, double ry, int seed) {
    double lean = (hash(seed, 1) - .5) * .5;
    for (double y = half(cy - ry); y < cy + ry; y += .5) for (double x = half(cx - rx * 1.3); x < cx + rx * 1.3; x += .5) {
        double dy = (y - cy) / ry, dx = (x - cx) / rx + dy * lean, d = pow(pow(fabs(dx), 2.6) + pow(fabs(dy), 2.6), 1 / 2.6) + (noise(x / 2.5, y / 2.5 + seed) - .5) * .22;
        if (d > 1) continue;
        double ridge = dx - .1 - (noise(y / 3, seed) - .5) * .5, t = ridge < 0 ? .78 + ridge * .15 - dy * .28 : .42 - dy * .22;
        if (fabs(ridge) < .07) t += .15;
        t += (noise(x / 1.4 + y * .3, y / 3 + seed) - .5) * .34;
        if (d > .85) t = dy > 0 || dx > .4 ? .02 : t + .12;
        if (noise(x / 3 + seed, y / 5) < .22) t *= .45; // cracks
        bool moss = dy < -.45 + (noise(x / 2, seed + 3) - .5) * .7;
        put(x, y, moss ? GRASS : ROCK, moss ? .72 - dx * .25 + speck(x, y) * .4 : t + speck(x, y) * .08);
    }
}
static void cascade(double x0, double x1, double top, double foot, double flare, double drift) { // a waterfall, wider and further along at the foot
    for (double y = top; y < foot; y += .5) {
        double k = (y - top) / (foot - top), a = x0 - flare * k + drift * k * k + (noise(y / 3, x0) - .5) * 1.4, b = x1 + flare * k + drift * k * k + (noise(y / 3, x1 + 7) - .5) * 1.4;
        for (double x = half(a); x < b; x += .5) {
            double u = (x - a) / (b - a), side = PW_MIN(u, 1 - u);
            put(x, y, FALL, y < top + 1 ? 1 : (side < .12 ? .3 : .62) + (noise(x / 1.6, x0) - .5) * .35 + k * .12);
        }
    }
}
static void lancets(double x0, double x1, double y0, double h, double step) { for (double x = x0; x < x1; x += step) { window(x, y0, 1, h); put(x - .5, y0, STONE, .95); } }
// A long hall seen from its corner: slate roof, a row of windows, and a gable with a pale frame at one end.
static void hall(double x0, double c, double r, double ridge, double eaves, double base, int lights) {
    for (double y = ridge; y < eaves; y += .5) {
        double k = (y - ridge) / (eaves - ridge), a = half(x0 + 7 * (1 - k)), b = c + r * k;
        for (double x = a; x < b; x += .5) if (y < ridge + 1) put(x, y, STONE, y == ridge ? 1 : .35); else if (x < a + 1.5) put(x, y, STONE, x < a + 1 ? 1 : .25); else shingles(x, y, ridge, .82 - k * .32 + (noise(x / 5, y / 3) - .5) * .2);
    }
    wall(x0 + 1.5, c, eaves, base, .56);
    EACH(x0 + 1.5, c, eaves, eaves + 1.5) put(x, y, y < eaves + .5 ? ROOF : STONE, .08);
    for (double x = x0 + 1.5; x < c - r; x += 5) { box(x, x + .5, eaves + 1.5, base, STONE, .95); box(x + .5, x + 1, eaves + 1.5, base, STONE, .2); }
    if (lights) lancets(x0 + 4, c - r - 1, eaves + 3, PW_MIN(base - eaves - 5, 5), 2.5);
    double tip = ridge - 2;
    gable(c, r, tip, eaves + 1, base);
    for (double y = tip + 1; y < eaves + 1.5; y += .5) { // the frame overhangs, with a shadow under it
        double w = .8 + (r + 1.4) * (y - tip) / (eaves + 1 - tip);
        for (int side = -1; side <= 1; side += 2) for (double i = 0; i < 2.5; i += .5) put(c + .5 + side * (w - i) - (side > 0 ? .5 : 0), y, STONE, i < 1 ? (side < 0 ? 1 : .8) : i < 1.5 ? .5 : .1);
    }
    double mid = tip + (eaves - tip) * .5;
    window(c - .5, mid - 1, 2, 3.5); // three small lights under the point
    if (r > 6) { window(c - 3, mid + 1, 1, 2.5); window(c + 3, mid + 1, 1, 2.5); }
    box(c - r + 1, c + r, eaves + 1, eaves + 1.5, STONE, 1); box(c - r + 1, c + r, eaves + 1.5, eaves + 2, STONE, .15);
    if (base - eaves > 6) for (double x = c - r + 2; x < c + r - 1.5; x += 3) window(x, eaves + 3, 2, PW_MIN(base - eaves - 4.5, 7));
}
static void belfry(double c, double r, double tip, double eaves, double base) { // slim tower with an open lantern
    drum(c - r + .5, c + r, eaves + 9, base);
    drum(c - r - .5, c + r + 1, eaves + 1, eaves + 9);
    for (int i = -1; i <= 1; i++) window(half(c + i * r * .72), eaves + 2.5, i ? .5 : 1, 4.5);
    ring(c - r - 1, c + r + 1.5, eaves + 8); ring(c - r - 1, c + r + 1.5, eaves + 1);
    ring(c - r, c + r + .5, eaves + 17);
    spire(c + .5, r + 1.2, tip, eaves);
    window(c, eaves + 12, 1, 3);
}
static double bank_top(double x) {
    static const double west[][2] = { { -1, 118 }, { 14, 126 }, { 36, 136 }, { 62, 139 }, { 98, 137 }, { 105, 142 }, { 110, 152 }, { 114, 167 } };
    static const double east[][2] = { { 151, 167 }, { 156, 152 }, { 161, 141 }, { 166, 136 }, { 200, 135 }, { 216, 130 }, { 231, 122 } };
    return x < 114 ? along(west, PW_ARRAY_LEN(west), x) : x < 151 ? 999 : along(east, PW_ARRAY_LEN(east), x);
}

static void build_rivendale(void) {
    // from the far end of the valley toward us
    static const double end[][2] = { { 100, 112 }, { 128, 106 }, { 140, 103 }, { 152, 98 }, { 166, 91 }, { 180, 96 }, { 231, 88 } };
    static const double right[][2] = { { 143, 126 }, { 158, 108 }, { 172, 98 }, { 186, 87 }, { 198, 92 }, { 208, 80 }, { 220, 71 }, { 231, 68 } };
    static const double middle[][2] = { { 60, 84 }, { 78, 80 }, { 90, 75 }, { 102, 79 }, { 112, 92 }, { 121, 95 }, { 130, 105 }, { 138, 119 }, { 146, 130 } };
    static const double left[][2] = { { 14, 74 }, { 26, 62 }, { 38, 56 }, { 50, 52 }, { 60, 60 }, { 68, 74 }, { 77, 84 }, { 86, 104 }, { 94, 118 } };
    static const double near[][2] = { { -1, 56 }, { 8, 60 }, { 18, 66 }, { 26, 76 }, { 32, 92 }, { 40, 112 } };
    for (double x = 0; x < W; x += .5) for (double y = 112; y < 146; y += .5) put(x, y, FAR, .8 - (y - 112) * .01);
    mountain(end, PW_ARRAY_LEN(end), 11, .95, 0);
    mountain(right, PW_ARRAY_LEN(right), 23, .42, .42);
    mountain(middle, PW_ARRAY_LEN(middle), 37, .3, .38);
    mountain(left, PW_ARRAY_LEN(left), 53, .16, .3);
    mountain(near, PW_ARRAY_LEN(near), 71, .08, .3);
    for (double x = 0; x < 24; x += 1.6) fir(half(x), along(near, PW_ARRAY_LEN(near), x) + 3, 5 + hash(x * 2, 81) * 6, HILL, .3 + hash(x * 2, 82) * .3);
    cascade(20.5, 23, 71, 104, 1.8, 3);
    for (int i = 0; i < 7; i++) fir(2 + i * 4.2, 112 + hash(i, 91) * 6, 17 + hash(i, 92) * 11, HILL, .22 + hash(i, 93) * .3);
    for (int i = 0; i < 7; i++) fir(204 + i * 4.4, 119 - i * .8 + hash(i, 94) * 4, 15 + hash(i, 95) * 12, HILL, .22 + hash(i, 96) * .3);

    // the river above the falls, and the pool below
    box(100, 164, 133, 147, LAKE, 0);
    box(0, W, POOL, SCENE, LAKE, 0);
    cascade(109, 157, 146, POOL + .5, 0, 0);

    // the banks: dark rock that the boulders sit on
    for (double x = 0; x < W; x += .5) for (double y = half(bank_top(x) + (noise(x / 2, 61) - .5) * 2); y < POOL + 1 + noise(x / 3, 62) * 2; y += .5) {
        double t = .2 + (noise(x / 2.5, y / 5) - .5) * .5, moss = noise(x / 6, y / 5 + 60);
        put(x, y, moss > .5 ? GRASS : ROCK, moss > .5 ? .25 + (noise(x / 1.2, y) - .5) * .6 : t);
    }

    // bridge: three round arches on piers that stand in the river
    static const double arches[] = { 117, 133, 149 };
    for (double x = 101; x < 165; x += .5) {
        double hump = 128.5 + pow((x - 133) / 32, 2) * 2;
        for (double y = half(hump); y < 158; y += .5) {
            double d = 99, side = 0;
            for (int i = 0; i < 3; i++) { double q = y < 141 ? hypot(x + .25 - arches[i], y - 141) : fabs(x + .25 - arches[i]); if (q < d) { d = q; side = x - arches[i]; } }
            if (d < 6.3) continue;
            double deep = y - hump, t = deep < .5 ? 1 : deep < 1 ? .8 : deep < 1.5 ? .25 : deep < 3 ? .72 + masonry(x, y) : deep < 3.5 ? .12 : .56 + masonry(x, y);
            if (d < 7.6 && deep > 3.5) t = side > 0 ? .95 : y < 141 ? .7 : .4; // ring of cut stone; the light comes from the left
            if (d < 6.8) t = side < 0 ? .1 : .7;
            if (y > 141) t -= (y - 141) * .02;
            put(x, y, y > 146 + noise(x / 2, 7) * 2 ? ROCK : STONE, t);
        }
    }
    for (int i = 0; i < 2; i++) { boulder(125 + i * 16, 156, 3.4, 7, 700 + i); boulder(123.5 + i * 18, 162, 2.6, 4, 704 + i); }

    // left: the great hall with its tower, two houses in front
    tree(107, 119, 8, 8.5, 210, LEAF);
    hall(84, 97, 5, 107, 114, 126, 0);
    hall(17, 78, 9, 96, 109, 128, 1);
    gable(57, 5, 99, 108, 112); window(56, 102.5, 1, 4); window(58, 102.5, 1, 4); // dormer
    belfry(40.5, 4, 65, 75, 118);
    for (double y = 104; y < 118; y += .5) { double w = 5 * sqrt(PW_MAX(0, 1 - pow((y - 109) / 5, 2) * (y < 109))); for (double x = 41 - w; x < 41 + w; x += .5) put(half(x), y, STONE, w > 4.5 && x < 37 ? 1 : .72 - (x - 36) * .05 + masonry(x, y)); }
    window(40, 107, 2, 8);
    box(58, 66, 124, 142, STONE, .12);
    tree(107, 129, 4.5, 4, 212, LEAF); tree(159, 129, 4, 4, 222, LEAF);
    hall(15, 51, 8.5, 111, 124, 141, 1);
    hall(62, 95, 8, 115, 127, 142, 0);
    lancets(65, 86, 130, 6, 2.5);
    box(63.5, 87, 137.5, 138, STONE, .95); box(63.5, 87, 138, 138.5, STONE, .15);

    // right: a hall with a cross gable and a slim tower
    tree(158, 119, 6.5, 8, 220, LEAF);
    belfry(196.5, 3.2, 79, 89, 114);
    hall(174, 214, 7, 111, 122, 136, 1);
    for (double y = 109; y < 122; y += .5) for (double x = half(166 + (y - 109) * .55); x < 209 - (y - 109) * .2; x += .5) if (y < 110) put(x, y, STONE, y == 109 ? 1 : .35); else if (mat_at(x, y) != STONE || x < 190) shingles(x, y, 109, .86 - (y - 109) * .03);
    gable(167, 7, 107, 122, 137);
    for (double y = 108; y < 123; y += .5) { double w = .8 + 8.2 * (y - 107) / 15; for (int side = -1; side <= 1; side += 2) for (double i = 0; i < 2; i += .5) put(167.5 + side * (w - i), y, STONE, i < 1 ? 1 : i < 1.5 ? .5 : .1); }
    window(166.5, 112, 2, 4); window(164, 115, 1, 2.5); window(170, 115, 1, 2.5);
    for (double x = 162.5; x < 173; x += 3) window(x, 124.5, 2, 9);
    gable(190, 5, 114, 124, 137); window(189, 118, 2, 3.5); window(187, 127, 1.5, 6); window(190, 127, 1.5, 6); window(193, 127, 1, 6);
    EACH(160, 215, 135.5, 139) put(x, y, STONE, y < 136 ? 1 : y < 136.5 ? .2 : .45 + masonry(x, y));

    // boulders down to the water, then the two side falls
    static const double rocks[][4] = { { 106, 150, 6, 8 }, { 109, 160, 6, 7 }, { 97, 148, 6, 7 }, { 99, 160, 7, 7 }, { 88, 152, 7, 8 }, { 89, 163, 7, 5 }, { 79, 151, 6, 7 }, { 81, 163, 5, 5 },
        { 52, 148, 7, 6 }, { 44, 155, 7, 7 }, { 53, 161, 6, 7 }, { 60, 144, 5, 4 }, { 34, 151, 7, 6 }, { 36, 163, 8, 6 }, { 47, 169, 8, 5 },
        { 161, 149, 5, 8 }, { 156, 160, 6, 7 }, { 170, 150, 6, 9 }, { 167, 162, 7, 6 }, { 180, 149, 6, 8 }, { 178, 163, 6, 6 }, { 206, 147, 8, 8 }, { 203, 160, 5, 8 }, { 214, 156, 9, 9 }, { 209, 169, 8, 5 }, { 222, 144, 8, 8 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(rocks); i++) boulder(rocks[i][0], rocks[i][1], rocks[i][2], rocks[i][3], 720 + i);
    cascade(58, 66, 148, 171, 1, 9);
    cascade(191, 200, 143, 171, .8, -3);
    boulder(56, 152, 4, 5, 760); boulder(203, 148, 4, 5, 761); boulder(82, 169, 4, 2.6, 762); boulder(181, 169, 4, 2.6, 763); boulder(188, 147, 3, 5, 764);

    // round trees and bushes
    static const double bushes[][4] = { { 6, 118, 11, 13 }, { 4, 138, 12, 12 }, { 19, 140, 9, 9 }, { 32, 146, 7, 6 }, { 45, 144, 7, 5.5 }, { 58, 142, 4.5, 4 }, { 74, 147, 6, 5.5 }, { 95, 145, 6, 6.5 }, { 104, 141, 4, 5 },
        { 86, 145, 4, 3 }, { 29, 158, 8, 5 }, { 164, 142, 6, 5 }, { 174, 140, 5, 4 }, { 185, 141, 6, 4 }, { 207, 137, 7, 6 }, { 221, 126, 12, 14 }, { 226, 145, 9, 10 }, { 171, 164, 4, 3 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(bushes); i++) tree(bushes[i][0], bushes[i][1], bushes[i][2], bushes[i][3], 230 + i * 3, LEAF);

    // our side: grassy corners, then dark firs
    for (double x = 0; x < W; x += .5) {
        double edge = 184 - 22 * smooth((78 - x) / 66) - 20 * smooth((x - 162) / 60) + (noise(x / 5, 95) - .5) * 3, dark = edge + 5 + noise(x / 4, 96) * 5;
        for (double y = half(edge); y < SCENE; y += .5) {
            double t = .62 - (y - edge) * .07 + (noise(x / 1.4, y / .9) - .5) * .8;
            put(x, y, y > dark ? FRONT : LEAF, t);
        }
    }
    static const double firs[][3] = { { 9, 178, 53 }, { 27, 178, 34 }, { 40, 180, 15 }, { 222, 178, 46 }, { 206, 179, 30 }, { 194, 181, 13 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(firs); i++) fir(firs[i][0], firs[i][1], firs[i][2], FRONT, 0);
    for (double x = 0; x < W; x += .5) for (double y = half(179.5 - 3 * smooth((60 - x) / 60) - 3 * smooth((x - 175) / 55) + noise(x / 2, 97) * 1.5); y < SCENE; y += .5) put(x, y, FRONT, 0);
}

// ---------- drawing Mount Fuji ----------
#define BAY 139 // the far shore of the lake
static const uint32_t reds[SCENES][3] = { // painted wood
    [DAWN] = { 0x6a2a48, 0xc8505a, 0xf59a80 }, [MORNING] = { 0x6a2c34, 0xc2563e, 0xf2a070 }, [NOON] = { 0x6e2430, 0xcc4034, 0xf58a62 },
    [GOLDEN] = { 0x5e2620, 0xc2502c, 0xf29a50 }, [DUSK] = { 0x3c1018, 0x9c2c1e, 0xe8642c }, [NIGHT] = { 0x1c1228, 0x4c2438, 0x8a4650 },
    [STORM] = { 0x2a1c26, 0x64343a, 0x965450 }, [RAIN] = { 0x48303a, 0x944844, 0xc47a6c }, [GRAY] = { 0x58323a, 0xb04c44, 0xdc8a76 },
    [FOG] = { 0x7c6a6c, 0xac827c, 0xccaaa0 }, [SNOW] = { 0x50344e, 0xb0505a, 0xe49a94 },
};
static const uint32_t blooms[SCENES][3] = { // cherry blossom
    [DAWN] = { 0xa85878, 0xee94a4, 0xffd6cc }, [MORNING] = { 0x9c5a72, 0xe8a0a8, 0xfde0d0 }, [NOON] = { 0xb0567e, 0xf29cba, 0xffe0ea },
    [GOLDEN] = { 0x95505a, 0xe89c90, 0xffdcb0 }, [DUSK] = { 0x6a2030, 0xcc5a48, 0xf8a068 }, [NIGHT] = { 0x2a2448, 0x5a4a78, 0x9884ac },
    [STORM] = { 0x3c3444, 0x74627a, 0xaa94a4 }, [RAIN] = { 0x6e5668, 0xb08a9c, 0xdcbcc6 }, [GRAY] = { 0x80566e, 0xd094aa, 0xf2ccd6 },
    [FOG] = { 0x94888e, 0xbcaab0, 0xd8cacc }, [SNOW] = { 0x7e86a8, 0xc8cede, 0xffffff },
};
static void limb(double x0, double y0, double x1, double y1, double w0, double w1, double sag) { // a crooked branch
    double len = hypot(x1 - x0, y1 - y0);
    for (double u = 0; u <= 1; u += .25 / len) {
        double x = mix(x0, x1, u) + (noise(u * len / 7, x0 + y1) - .5) * 4 * sin(u * PW_PI), y = mix(y0, y1, u) + sag * sin(u * PW_PI) + (noise(u * len / 6, y0 + x1) - .5) * 3 * sin(u * PW_PI), w = mix(w0, w1, u);
        for (double i = -w / 2; i <= w / 2; i += .5) {
            bool steep = fabs(y1 - y0) > fabs(x1 - x0);
            put(x + (steep ? i : 0), y + (steep ? 0 : i), ROCK, i < -w / 4 && w > 1 ? .62 : .16 + (noise(x * 1.5, y / 2) - .5) * .25);
        }
    }
}
static void eave(double c, double w, double y0, double h) { // a tiled roof that sweeps up at the corners
    for (double x = half(c - w); x <= c + w; x += .5) {
        double u = fabs(x - c) / w, lift = 2.6 * pow(u, 4), top = y0 + (u < .3 ? 0 : h * pow((u - .3) / .7, .62)) - lift, foot = y0 + h + .8 - lift;
        for (double y = half(top); y < foot; y += .5)
            put(x, y, ROOF, y < half(top) + .5 ? .95 - u * .2 : y >= foot - .5 ? .02 : y >= foot - 1 ? .6 : (x < c ? .62 : .4) - (fmod(fabs(x - c), 2) < .5 ? .26 : 0));
        if (u < .93) { put(x, foot, RED, fmod(fabs(x - c), 1.5) < .5 ? .5 : .05); put(x, foot + .5, RED, .04); }
    }
}
static void storey(double c, double w, double y0, double y1) { // red posts, pale panels, lit windows
    EACH(half(c - w), c + w, y0, y1) {
        double at = x - c + w, bay = fmod(at, w / 2.5), u = at / (2 * w);
        if (bay < 1 || y > y1 - 1 || y < y0 + 1) put(x, y, RED, (bay < .5 ? .85 : .6) - u * .3);
        else if (bay > w / 2.5 - 2.6 && y > y0 + 1.5 && y < y1 - 1.5) put(x, y, WINDOW, hash((int)(at / (w / 2.5)), (int)y0) * .8);
        else put(x, y, RED, .34 - u * .15 + (noise(x, y) - .5) * .1);
    }
    for (double x = half(c - w - 1); x < c + w + 1; x += .5) { put(x, y1 - 1.5, RED, 1 - .4 * (x > c)); put(x, y1 - 1, RED, .12); } // balcony rail
}
static void build_fuji(void) {
    // the mountain: concave slopes, a notched crater, snow that runs down the gullies
    for (double x = 0; x < W; x += .5) for (double y = 122; y < BAY; y += .5) put(x, y, FAR, .6);
    for (double x = 20; x < 226; x += .5) {
        double d = fabs(x - 118), top = 77 + (d < 6 ? 1.2 * (noise(x / 1.5, 3) - .3) * 2 : 49 * (1 - exp(-(d - 6) / 47)) * 1.12) + (noise(x / 2.5, 13) - .5) * PW_MIN(d / 12, 2.2);
        for (double y = half(top); y < 130; y += .5) {
            double fall = (x - 118) / (y - 62), rib = noise(fall * 11 + 40, y / 40), fine = noise(fall * 34 + 90, y / 11), left = x < 118 - (y - 77) * .12 + (rib - .5) * 12;
            double t = (left ? .72 : .4) + (rib - .5) * .7 + (fine - .5) * .4;
            double line = 99 + (noise(fall * 9 + 7, 5) - .5) * 26 + (noise(fall * 26 + 7, 6) - .5) * 12 + d * .05;
            if (y < line) put(x, y, CAP, t + .12);
            else put(x, y, FAR, .1 + t * .42 + smooth((y - 108) / 22) * .3);
        }
    }
    // foothills and the trees on the far shore
    for (double x = 0; x < W; x += .5) {
        double hill = 121 - 7 * smooth((60 - x) / 60) - 8 * smooth((x - 150) / 70) + (noise(x / 16, 31) - .5) * 5 + (noise(x / 1.5, 32) - .5) * 1.4;
        for (double y = half(hill); y < BAY; y += .5) put(x, y, bayer(floor(x * 2), floor(y * 2)) < .42 - (y - hill) * .02 ? FAR : MEADOW, .3 + (noise(x / 5, y / 2) - .5) * .5);
    }
    for (int i = 0; i < 54; i++) { double x = i * 4.3 + hash(i, 41) * 3; tree(x, 134 + hash(i, 42) * 2, 3.5 + hash(i, 43) * 2.5, 3 + hash(i, 44) * 1.6, 800 + i, MEADOW); }
    static const double pink[] = { 74, 81, 88, 105, 124, 131, 137, 143 };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(pink); i++) tree(pink[i], 135.5, 3.6, 2.6, 860 + i, BLOOM);
    for (double x = 0; x < W; x += .5) { put(x, BAY - 1, LEAF, .1); put(x, BAY - .5, ROCK, .05); }
    box(0, W, BAY, SCENE, LAKE, 0);

    // the banks on both sides
    for (int i = 0; i < 5; i++) fir(2 + i * 5.5, 142, 19 + hash(i, 51) * 9, HILL, .2 + hash(i, 52) * .25);
    for (int i = 0; i < 5; i++) fir(209 + i * 5.2, 142, 22 + hash(i, 53) * 11, HILL, .2 + hash(i, 54) * .25);
    for (double x = 0; x < W; x += .5) {
        double l = 72 - x, r = x - 170, in = PW_MAX(l, r);
        if (in < 0) continue;
        double top = 147 - 5.5 * smooth(in / 26) + (noise(x / 3, 55) - .5) * 1.5, foot = 148 + 4 * smooth(in / 22) + (noise(x / 2.5, 56) - .5) * 1.6;
        for (double y = half(top); y < foot; y += .5) put(x, y, y > foot - 1.5 ? ROCK : GRASS, y > foot - 1.5 ? .15 : .8 - (y - top) * .09 + (noise(x / 1.6, y / .8) - .5) * .6);
    }

    // a thatched hut and a small pine
    for (double y = 121; y < 134; y += .5) {
        double k = (y - 121) / 13, a = 32 - 10 * pow(k, 1.3), b = 45 + 10 * pow(k, 1.3);
        for (double x = half(a); x < b; x += .5) put(x, y, SAND, y < 122 ? .1 : y > 132.5 ? .05 : (x < 38 + k * 2 ? .62 : .4) + (noise(x / .8, y / 4) - .5) * .5);
    }
    EACH(25, 52, 134, 145) {
        double post = fmod(x - 25, 6.5);
        put(x, y, post < 1 || y < 135 || y > 143.5 ? SAND : post > 2 && post < 5.5 && y > 136 && y < 141.5 ? WINDOW : SAND, post < 1 ? .55 : post > 2 && post < 5.5 && y > 136 && y < 141.5 ? (fmod(post, 1.5) < .5 ? .75 : .3) : y < 135 ? .02 : .24);
    }
    limb(61, 146, 60, 121, 2, 1, 0); limb(60, 134, 68, 129, 1.2, .6, 0); limb(60, 131, 53, 127, 1.2, .6, 0);
    tree(60, 119, 7.5, 3, 900, GRASS); tree(68, 127, 5.5, 2.3, 901, GRASS); tree(53, 125.5, 5, 2.2, 902, GRASS);

    // pagoda, from the bottom roof up so that each one overlaps the storey below
    tree(178, 139, 7.5, 6.5, 910, BLOOM); tree(222, 134, 11, 10, 911, BLOOM);
    EACH(184, 213, 142, 147) put(x, y, STONE, y < 142.5 ? 1 : y < 143 ? .3 : .6 - (x - 184) * .01 + masonry(x, y));
    for (int i = 3; i >= 0; i--) {
        double y0 = 94 + i * 12, w = 15.5 + i * 1.3;
        storey(198.5, 9 + i * .8, y0 + 5.5, i == 3 ? 142.5 : y0 + 13);
        eave(198.5, w, y0, 6);
    }
    for (double y = 73; y < 95; y += .5) { double w = y < 76 ? .5 : fmod(y, 2) < 1 && y < 91 ? 1.2 + (y - 76) * .06 : y > 91 ? 2 : .5; for (double x = half(198.5 - w); x < 198.5 + w; x += .5) put(x, y, ROOF, x < 198.5 ? .7 : .15); }

    // the gate in the water
    for (int side = -1; side <= 1; side += 2) {
        double c = 158.5 + side * 9;
        for (int k = -1; k <= 1; k += 2) box(half(c + k * 4.5 - .75), half(c + k * 4.5 + .75), 139, 152, RED, k < 0 ? .5 : .22);
        for (double x = c - 6; x < c + 6; x += .5) for (int j = 0; j < 2; j++) { put(x, 141 + j * 5, RED, .8); put(x, 141.5 + j * 5, RED, .2); }
        for (double y = 124; y < 153; y += .5) for (double i = -1.5; i < 1.5; i += .5) put(c + i + side * (y - 124) * .03, y, RED, i < -.5 ? .95 : i < .5 ? .55 : .15);
    }
    EACH(145.5, 172, 130, 132) put(x, y, RED, y < 130.5 ? .95 : y < 131.5 ? .5 : .06);
    box(157.5, 160, 126, 130, RED, .3);
    for (double x = 141.5; x < 176; x += .5) { double lift = 3 * pow(fabs(x - 158.5) / 17, 3); for (double y = 0; y < 4; y += .5) put(x, 122.5 - lift + y, y < 1.5 ? ROOF : RED, y < .5 ? .7 : y < 1.5 ? .15 : y < 2 ? 1 : y < 3 ? .5 : .06); }

    // the old pine on our left
    limb(13, 149, 18, 112, 5.5, 4, 0); limb(18, 114, 27, 76, 4, 1.8, 0);
    limb(22, 100, 46, 97, 2.2, 1, -2); limb(20, 106, 3, 96, 2, 1, 0); limb(25, 86, 44, 80, 1.8, .8, 0); limb(24, 90, 9, 83, 1.8, .8, 0); limb(18, 114, 34, 112, 1.6, .7, 0);
    tree(27, 70, 17, 6.5, 920, GRASS); tree(44, 78, 11, 4.4, 921, GRASS); tree(9, 81, 12, 5, 922, GRASS); tree(46, 95, 14, 5, 923, GRASS); tree(4, 94, 10, 5, 924, GRASS); tree(35, 110, 8, 3.4, 925, GRASS);
    for (int i = 0; i < 40; i++) { double x = i * 1.6; tree(x, 150 + hash(i, 57) * 1.5, 2, 1.3, 940 + i, GRASS); }

    // blossom close by, and the edge we stand on
    for (double x = 0; x < W; x += .5) for (double y = half(180 - 12 * smooth((44 - x) / 44) - 2 * smooth((x - 200) / 30) + noise(x / 2, 97)); y < SCENE; y += .5) put(x, y, FRONT, 0);
    limb(-2, 176, 34, 163, 2.2, .8, -2); limb(6, 172, 24, 154, 1.6, .7, 0); limb(20, 171, 52, 173, 1.6, .7, 0); limb(-1, 164, 12, 152, 1.6, .7, 0);
    static const double sprays[][3] = { { 3, 156, 7 }, { 13, 153, 5.5 }, { 24, 154, 4.5 }, { 8, 166, 9 }, { 20, 163, 6 }, { 32, 162, 5.5 }, { 27, 171, 7 }, { 41, 172, 6.5 }, { 52, 173, 5 }, { 60, 176, 3.5 }, { 13, 176, 9 }, { 36, 179, 7 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(sprays); i++) tree(sprays[i][0], sprays[i][1], sprays[i][2], sprays[i][2] * .72, 960 + i, BLOOM);
    for (int i = 0; i < 90; i++) { double a = hash(i, 71), x = a * 66, y = 183 - 34 * (1 - a) * hash(i, 72) - 6; if (mat_at(x, y) == LAKE) { put(x, y, BLOOM, .8); if (i % 2) put(x + .5, y, BLOOM, .5); } } // loose petals
}

// ---------- drawing Paris ----------
#define SEINE 142 // the river's far end, seen through the bridge
static const uint32_t irons[SCENES][3] = { // the tower; floodlit at night
    [DAWN] = { 0x5e3c50, 0xa86a68, 0xe8a886 }, [MORNING] = { 0x4e4038, 0x9a7654, 0xdcb27c }, [NOON] = { 0x54403a, 0x9a7058, 0xdcb088 },
    [GOLDEN] = { 0x4a3428, 0x9c6c3c, 0xe8b460 }, [DUSK] = { 0x34161c, 0x7c3826, 0xd87a38 }, [NIGHT] = { 0x7a4414, 0xe09a30, 0xffe48c },
    [STORM] = { 0x1a222a, 0x3e464c, 0x70787a }, [RAIN] = { 0x2e383e, 0x5c6466, 0x98a09c }, [GRAY] = { 0x40444a, 0x7c7672, 0xb8aea0 },
    [FOG] = { 0x7c8686, 0x98a2a0, 0xb8c0ba }, [SNOW] = { 0x3c4660, 0x76829c, 0xc6d0dc },
};
static const double lamps[][3] = { { 42, 135, 172 }, { 58, 134, 160 }, { 72, 132, 146 }, { 111, 129, 138 }, { 132, 128.5, 138 }, { 153, 129, 138 }, { 190, 131, 140 }, { 214, 137, 144 }, { 227, 138, 146 } }; // x, light, foot
static double lerp(double x, double x0, double x1, double a, double b) { return mix(a, b, (x - x0) / (x1 - x0)); }

// A street front in perspective: slate mansard with dormers, a cornice, floors of tall windows, two of them with balconies.
static void front(double x0, double x1, double roof0, double roof1, double top0, double top1, double base, int floors, double step, double light) {
    for (double x = x0; x < x1; x += .5) {
        double roof = lerp(x, x0, x1, roof0, roof1), top = lerp(x, x0, x1, top0, top1), at = (x - x0) / step, u = at - floor(at);
        int col = floor(at);
        for (double y = half(roof); y < base; y += .5) {
            if (y < top) {
                double k = (y - roof) / (top - roof);
                bool dormer = k > .3 && k < .92 && u > .22 && u < .78;
                if (dormer) put(x, y, u > .36 && u < .66 && k > .42 ? WINDOW : STONE, u > .36 && u < .66 && k > .42 ? hash(col + x0, 7) : k < .42 ? 1 : light);
                else put(x, y, ROOF, k < .06 ? .9 : light - .12 - k * .2 + (noise(x, y * 1.5) - .5) * .2);
                continue;
            }
            double v = (y - top) / (base - top) * floors, f = v - floor(v);
            int row = floor(v);
            double lamp = hash(col * 7 + x0, row + 31), t = light + (noise(x / 2, y / 2 + x0) - .5) * .12;
            if (y < top + 1) put(x, y, STONE, 1);
            else if (y < top + 2) put(x, y, STONE, .12);
            else if (row == floors - 1) { // shops
                if (f < .12) put(x, y, STONE, .95); else if (u > .15 && u < .85 && f > .28) put(x, y, f < .42 ? RED : WINDOW, f < .42 ? .3 : lamp * .6); else put(x, y, STONE, t - .15);
            } else if ((row == 0 || row == 3) && f > .74) put(x, y, f < .8 || fmod(x, 1) < .5 ? ROOF : STONE, f < .8 ? .02 : fmod(x, 1) < .5 ? .1 : t - .2); // balcony
            else if (f < .1) put(x, y, STONE, .95);
            else if (f < .18) put(x, y, STONE, t - .22);
            else if (u > .3 && u < .7 && f > .28) put(x, y, WINDOW, lamp);
            else if (u > .2 && u < .8 && f > .22) put(x, y, STONE, u < .5 ? 1 : .3);
            else put(x, y, STONE, t);
        }
    }
}
static void chimney(double x0, double x1, double top, double base) {
    EACH(x0, x1, top, base) put(x, y, STONE, y < top + 1 ? 1 : (x < x1 - 1 ? .6 : .2) + masonry(x, y));
    for (double x = x0 + .5; x < x1 - .5; x += 1.5) { box(x, x + .5, top - 2, top, RED, .5); box(x + .5, x + 1, top - 2, top, RED, .15); }
}
static double iron_width(double y) { return y < 40 ? 1.6 : y < 94 ? 2.2 + 6 * pow((y - 40) / 54, 1.5) : y < 115 ? 9 + 7.2 * pow((y - 94) / 21, 1.15) : 16.4 + 8 * pow((y - 115) / 17, 1.1); }
static void build_tower(double c) {
    for (double y = 40; y < 133; y += .5) {
        double w = iron_width(y), in = y < 74 ? 0 : y < 94 ? (y - 74) * .11 : y < 98 ? 0 : y < 115 ? 2.6 + (y - 98) * .32 : y < 118.5 ? 0 : 13.5 * sqrt(PW_MAX(0, 1 - pow((133 - y) / 14, 2))); // the opening between the legs
        for (double x = half(c - w); x < c + w; x += .5) {
            double d = fabs(x + .25 - c), side = x < c ? 1 : 0, cell = y < 74 ? 3 : 4;
            if (d < in) { if (y > 118 && d > in - 1.2) put(x, y, IRON, .85 - .4 * !side); continue; }
            bool rail = d > w - 1 || d < in + .7 || (y < 74 && d < .4), brace = fmod(x - c + y + 400, cell) < .5 || fmod(y - (x - c) + 400, cell) < .5 || fmod(y, cell * 1.5) < .5;
            if (rail) put(x, y, IRON, side ? .92 : .5);
            else if (brace) put(x, y, IRON, (side ? .66 : .4) + speck(x, y) * .2);
            else if (y < 62) put(x, y, IRON, .14 + speck(x, y) * .1);
        }
    }
    static const double decks[][3] = { { 93, 97, 10.5 }, { 114, 118.5, 18.5 }, { 38, 41, 3.4 } };
    for (int i = 0; i < 3; i++) EACH(c - decks[i][2], c + decks[i][2], decks[i][0], decks[i][1]) put(x, y, IRON, y < decks[i][0] + .5 ? 1 : y >= decks[i][1] - .5 ? .05 : fmod(y, 2) < 1 && fmod(x, 1.5) < .5 ? .2 : .72 - (x - c) * .015);
    box(c - 2, c + 2, 34, 38, IRON, .55); box(c - 2, c - 1, 34, 38, IRON, .95); box(c - 1, c + 1, 31.5, 34, IRON, .7);
    box(c - .5, c + .5, 25, 31.5, IRON, .6); box(c, c + .5, 21.5, 25, IRON, .4);
}
static double quay(double y) { return y < 153 ? 0 : y < 160 ? 83 + sin((y - 153) / 7 * PW_PI / 2) * 2 : 85 - pow((y - 160) / 21, 1.1) * 31; } // where the near quay ends
static void build_paris(void) {
    for (double x = 0; x < W; x += .5) for (double y = 125; y < SEINE; y += .5) put(x, y, FAR, .95);
    for (int i = 0; i < 26; i++) { // roofs of the city behind
        double x0 = 48 + i * 5.4, tall = 8 * hash(i, 11) + (x0 > 140 ? 7 : 0) - fabs(x0 - 165) * .04, top = 125 - tall;
        EACH(x0, x0 + 6, half(top), 134) put(x, y, FAR, y < top + 2 ? .22 : fmod(x, 1.5) < .5 && fmod(y, 2.5) < 1 ? .3 : .72 + hash(i, 12) * .2);
        box(x0 + 1, x0 + 2.5, half(top) - 1.5, half(top), FAR, .35);
    }
    build_tower(115);
    for (int i = 0; i < 24; i++) tree(66 + i * 5.2, 133 - hash(i, 21) * 3, 5.5 + hash(i, 22) * 2, 5 + hash(i, 23) * 2.5, 400 + i, LEAF);
    tree(170, 127, 9, 9, 430, LEAF); tree(155, 130, 7, 7, 431, LEAF);

    // the two banks
    chimney(217, 227, 81, 92); chimney(199, 206, 90, 98); chimney(184, 189, 93, 100);
    front(213, 230.5, 88, 84, 98, 95, 144, 6, 4.4, .56);
    front(181, 194, 98, 96, 106, 105, 141, 5, 4.4, .8); front(194, 213, 96, 97, 105, 106.5, 141, 5, 4.8, .5);
    chimney(12, 22, 62, 74); chimney(33, 42, 72, 88);
    front(0, 27, 68, 73, 82, 87, 148, 6, 6.8, .8); front(27, 48, 73, 86, 87, 98, 145, 6, 5.3, .5);
    box(26.5, 27, 88, 146, STONE, 1);
    limb(62, 146, 62, 126, 1.8, 1.2, 0); tree(62, 119, 12, 14, 440, LEAF);
    limb(205, 146, 205, 134, 1.5, 1, 0); tree(205, 127, 8.5, 10, 441, LEAF);

    // the river, then the bridge on two piers with three flat arches
    box(60, W, SEINE, SCENE, LAKE, 0);
    static const double arches[] = { 89, 131.5, 174 };
    for (double x = 66; x < 204; x += .5) {
        double deck = 136 + pow((x - 131) / 68, 2) * 1.6;
        for (double y = half(deck); y < 156; y += .5) {
            double q = 9, side = 0;
            for (int i = 0; i < 3; i++) { double e = hypot((x + .25 - arches[i]) / 18, (PW_MIN(y, 153) - 153) / 9.5); if (e < q) { q = e; side = x - arches[i]; } }
            if (q < 1) { if (q > .86 && y < 150) put(x, y, STONE, .06); continue; } // the vault underneath
            double deep = y - deck, t = deep < .5 ? 1 : deep < 2.5 ? (fmod(x, 1.5) < .5 ? .2 : .74) : deep < 3 ? 1 : deep < 4 ? .22 : .6 + masonry(x, y);
            if (deep > 4 && q < 1.12) t = .92 - .25 * (side > 0);
            if (y > 151) t -= .3;
            put(x, y, STONE, t);
        }
    }
    for (int i = 0; i < 2; i++) { double c = 110.3 + i * 42.4; EACH(c - 2.5, c + 2.5, 137, 157) put(x, y, STONE, y < 138 ? 1 : (x < c - 1 ? .9 : x < c + 1 ? .62 : .25) - (y > 153 ? .3 : 0)); }

    // right bank: a wall and a strip of quay
    for (double x = 192; x < W; x += .5) {
        double top = 139.5 + (x - 192) * .08, foot = 150 + (x - 192) * .11;
        for (double y = half(top); y < foot + 4; y += .5) put(x, y, y < foot ? STONE : y < foot + 2.5 ? SAND : STONE, y < top + 1 ? 1 : y < top + 1.5 ? .2 : y < foot ? .5 + masonry(x, y) : y < foot + 2.5 ? .85 : .08);
    }
    limb(223, 148, 223, 136, 2, 1.4, 0); tree(224, 127, 12, 13, 442, LEAF);

    // near bank: the wall under the street, ivy, and the paved quay
    for (double x = 0; x < 84; x += .5) {
        double top = 146 - x * .1, foot = 166 - x * .155;
        for (double y = half(top); y < foot; y += .5) put(x, y, STONE, y < top + 1 ? 1 : y < top + 2 ? .75 : y < top + 2.5 ? .15 : .5 + masonry(x, y) * 1.3 + (noise(x / 5, y / 4) - .5) * .25 - (y > foot - 2 ? .2 : 0));
    }
    for (double y = 153; y < SCENE; y += .5) for (double x = 0; x < quay(y) + 1; x += .5) {
        if (y < 166 - x * .155) continue;
        double e = quay(y) - x, slab = fmod(x + y * 1.3, 9);
        put(x, y, SAND, e < 1.5 ? 1 : e < 2 ? .4 : (slab < .5 || fmod(y, 5) < .5 ? .55 : .8) + (noise(x / 6, y / 2) - .5) * .2);
    }
    for (double x = 0; x < 86; x += .5) for (double y = 180; y > 154; y -= .5) if (mat_at(x, y) == LAKE && mat_at(x, y - 3) == SAND) put(x, y, STONE, .12 + (fmod(x + y, 3) < .5 ? .15 : 0)); // the drop to the water
    for (int i = 0; i < 9; i++) tree(30 + i * 1.9, 159 - i * 1.1 + hash(i, 24) * 3, 3.2, 3.4, 450 + i, LEAF);
    limb(12, 174, 12, 134, 2.8, 2.2, 0); limb(12, 146, 4, 132, 1.4, .8, 0); limb(12, 144, 21, 131, 1.4, .8, 0);
    tree(12, 123, 14, 16, 443, LEAF);
    EACH(8, 17, 173, 175) put(x, y, GRASS, .5 + speck(x, y) * .5);
    for (unsigned int i = 0; i < PW_ARRAY_LEN(lamps); i++) { // street lamps, smaller further off
        double x = lamps[i][0], y = lamps[i][1], foot = lamps[i][2], big = foot - y > 20 ? 1 : .5;
        box(x, x + big, y + 1.5, foot, ROOF, .03);
        box(x - .5, x + big + .5, foot - big * 2, foot, ROOF, .06);
        box(x - big, x + big * 2, y - 2 * big, y + 1.5, WINDOW, .001);
        box(x - big, x + big * 2, y - 2 * big - .5, y - 2 * big, ROOF, .03); if (big == 1) box(x, x + 1, y - 3.5, y - 2.5, ROOF, .03);
    }
}

// ---------- drawing San Francisco ----------
#define GATE 116 // the far side of the water
static const double street[][3] = { { 41, 124, 172 } };
static double cable_y(double x) { return x < 60 ? 62 + 45 * (1 - pow(x / 60, 1.25)) : x < 72 ? 62 : x < 119 ? 105 - 43 * pow((119 - x) / 47, 1.9) : x < 143 ? 105 - 17 * pow((x - 119) / 24, 1.8) : x < 149 ? 88 : 88 + 22 * pow((x - 149) / 16, .8); }
static double deck_y(double x) { return 107 + pow(fabs(x - 88) / 70, 2) * 2.4; }
static void build_bridge(void) {
    for (double x = 4; x < 164; x += .5) { // hangers, then the two cables
        bool far = x > 119;
        if (fmod(x, far ? 2.5 : 3.5) < .5) for (double y = half(cable_y(x)); y < deck_y(x); y += .5) if (fmod(y, 1) < .5 || far) put(x, y, RED, .3);
        double y = cable_y(x), y2 = half(y + (deck_y(x) - y) * .27);
        if (x < 150) put(x, y2, RED, .28);
        for (double v = 0; v < (far ? 1 : 1.5); v += .5) put(x, y + v, RED, v ? .35 : .85);
    }
    for (double x = 0; x < 161; x += .5) for (double y = half(deck_y(x)); y < deck_y(x) + (x > 119 ? 3 : 4); y += .5) { // stiffened by a truss
        double v = y - half(deck_y(x));
        put(x, y, RED, v < .5 ? 1 : v < 1 ? .6 : v >= (x > 119 ? 2.5 : 3.5) ? .4 : fmod(x + v, 2) < .5 || fmod(x - v + 200, 2) < .5 ? .55 : .1);
    }
    for (int n = 0; n < 2; n++) { // towers: two legs that step in, joined by struts
        double x0 = n ? 143 : 60, x1 = n ? 149.5 : 72.5, top = n ? 87 : 60, foot = n ? 119 : 130, leg = n ? 1.5 : 3.5;
        for (double y = top; y < foot; y += .5) {
            double k = (y - top) / (foot - top), step = n ? 0 : floor((1 - k) * 4) * .3, a = half(x0 + step), b = half(x1 - step);
            bool strut = fmod((y - top) * (n ? 2.1 : 1), 10.5) < (n ? 2.5 : 3.5) && y < deck_y(x0);
            for (double x = a; x < b; x += .5) {
                double in = PW_MIN(x - a, b - .5 - x);
                if (in < leg) put(x, y, RED, x < a + .5 || (x >= b - leg && x < b - leg + .5) ? 1 : x >= b - .5 || (x < a + leg && x >= a + leg - .5) ? .15 : .62 - (fmod(y, 4) < .5 ? .15 : 0));
                else if (strut) { double v = fmod((y - top) * (n ? 2.1 : 1), 10.5); put(x, y, RED, v < 1 ? .95 : v < (n ? 1.6 : 2.5) ? .55 : .2); }
                else if (y > deck_y(x) + 3 && (fabs(fmod(y - 111, 6) - (x - a - leg)) < .6 || fabs(6 - fmod(y - 111, 6) - (x - a - leg)) < .6)) put(x, y, RED, .5);
            }
        }
        if (!n) { box(x0 - .5, x0 + 2, top - 1.5, top, RED, .9); box(x1 - 2, x1 + .5, top - 1.5, top, RED, .5); }
        else box(x0, x1, top - .5, top, RED, .9);
        double r = n ? 5 : 12;
        EACH((x0 + x1) / 2 - r, (x0 + x1) / 2 + r, foot - 1.5, foot + (n ? .5 : 1.5)) put(x, y, STONE, y < foot - 1 ? .95 : y < foot ? .5 : .12);
    }
    for (double x = 0; x < 25; x += .5) for (double y = 111; y < 127; y += .5) { // the arch over the old fort
        double q = hypot((x - 12) / 12, (y - 127) / 12);
        if (q > 1.12 && (fmod(x, 3) < .5 || fabs(fmod(x + y, 6) - 3) < .4)) put(x, y, RED, .45); else if (q > .98 && q <= 1.12) put(x, y, RED, q > 1.06 ? .85 : .3);
    }
    EACH(23, 28, 104, 129) put(x, y, STONE, y < 105 ? 1 : (x < 24.5 ? .9 : x < 26.5 ? .6 : .25) + masonry(x, y) * .5);
    EACH(0, 2.5, 104, 129) put(x, y, STONE, y < 105 ? 1 : .55 + masonry(x, y) * .5);
}
// A painted wooden house: clapboard gable with white trim, bay windows, a porch, and its dark roof going back to the right.
static void lady(double c, double r, double tip, double eaves, double base, int m, double back) {
    double cx = c + .25, mid = half(mix(eaves, base, .52));
    for (double y = tip; y < base; y += .5) {
        double k = PW_CLAMP((y - tip) / (eaves - tip), 0, 1), from = cx + r * k;
        for (double x = half(from); x < cx + r + back; x += .5) {
            if (y < eaves) { if (x < cx + back + r * PW_MIN(k * 3, 1)) shingles(x, y, tip, .42 - k * .15); }
            else put(x, y, m, .26 - (fmod(y, 1.5) < .5 ? .1 : 0));
        }
        double w = y < eaves ? .5 + r * k : r;
        for (double x = half(cx - w); x < cx + w; x += .5) put(x, y, m, (x < cx + r * .4 ? .8 : .64) - (fmod(y, 1.5) < .5 ? .12 : 0));
        if (y < eaves + 1) for (int side = -1; side <= 1; side += 2) for (double i = -.5; i < 1.5; i += .5) put(cx + side * (.5 + (r + .7) * k - i) - (side > 0 ? .5 : 0), y, STONE, i < 1 ? (side < 0 ? 1 : .85) : .1);
    }
    double beams[] = { eaves, mid };
    for (int i = 0; i < 2; i++) for (double x = half(cx - r - .5); x < cx + r + .5; x += .5) { put(x, beams[i], STONE, 1); if (r > 5) put(x, beams[i] + .5, STONE, .75); put(x, beams[i] + (r > 5 ? 1 : .5), STONE, .1); }
    box(half(cx - r), half(cx - r) + .5, eaves + 1, base, STONE, 1);
    if (r < 5) { for (int i = 0; i < 2; i++) for (double x = cx - r + 1; x < cx + r - 1; x += 2.5) box(half(x), half(x) + 1, beams[i] + 1.5, beams[i] + 1.5 + (mid - eaves) * .5, WINDOW, hash(x * 2, i + 3)); put(c, (tip + eaves) / 2 + 1, WINDOW, .3); return; }
    double bay = r > 9 ? 2.5 : 1.5, tall = (mid - eaves) * .62;
    double at[] = { cx - r + 1.5, cx - r + 2.5 + bay, cx + r - 2.5 - bay * 2, cx + r - 1.5 - bay };
    for (int row = 0; row < 2; row++) for (int i = 0; i < 4; i++) {
        double x0 = half(at[i]), y0 = beams[row] + 2.5;
        if (row && i < 2) continue; // the porch is there
        box(x0 - .5, x0 + bay + .5, y0 - .5, y0 + tall + .5, STONE, 1);
        double lamp = hash(x0 * 2, row + 9);
        EACH(x0, x0 + bay, y0, y0 + tall) put(x, y, y == half(y0 + tall * .45) ? STONE : WINDOW, y == half(y0 + tall * .45) ? .8 : lamp);
    }
    double y0 = half(mix(tip, eaves, .5)); // attic
    box(c - 1.5, c + 2, y0, y0 + r * .42, STONE, 1); box(c - 1, c + 1.5, y0 + .5, y0 + r * .42 - .5, WINDOW, hash(c, 3));
    double d = half(cx - r + 2); // porch, door, steps
    box(d - 1, d + 4.5, mid + 1.5, mid + 2.5, STONE, .95); box(d - 1, d - .5, mid + 2, base, STONE, 1); box(d + 4, d + 4.5, mid + 2, base, STONE, .9);
    box(d - .5, d + 4, mid + 2.5, base - 2, ROOF, .06); box(d + .5, d + 3, mid + 4, base - 2, RED, .32); box(d + 1, d + 2.5, mid + 4.5, mid + 6.5, WINDOW, .2);
    for (double y = base - 2; y < base + 5; y += .5) for (double x = d - 1 - (y - base + 2) * .75; x < d + 4 - (y - base + 2) * .55; x += .5) put(x, y, STONE, fmod(y, 1.5) < .5 ? .3 : .9);
}
static void car(double x0, double y0, double w, int m) { // seen from behind, y0 is the road
    double h = w * .52;
    for (double y = 0; y < h; y += .5) for (double x = 0; x < w; x += .5) {
        double k = y / h, in = k < .45 ? w * (.2 - k * .22) : k > .85 ? 0 : 0;
        if (x < in || x >= w - in) continue;
        bool tyre = k > .82 && (x < w * .2 || x >= w * .8);
        if (k > .82 && !tyre) { put(x0 + x, y0 - h + y, ROAD, .02); continue; }
        bool glass = k > .1 && k < .42 && x > in + .7 && x < w - in - 1.2, light = k > .5 && k < .64 && (x < w * .17 || x >= w * .83);
        put(x0 + x, y0 - h + y, tyre ? ROOF : glass ? WINDOW : light ? RED : m, tyre ? .02 : glass ? .95 : light ? .9 : k < .1 ? 1 : k < .5 ? .75 : k < .75 ? .55 : .25);
    }
    for (double x = -1; x < w + 1.5; x += .5) put(x0 + x, y0, ROAD, .05);
}
static void cable_car(double x0, double y0) { // y0 is the road; the front faces us, the side goes back to the right
    double fw = 25;
    EACH(x0 + 2, x0 + fw + 10, y0 - .5, y0 + 1) put(x, y, ROAD, .03);
    for (double x = x0 + fw; x < x0 + fw + 12; x += .5) { // side
        double k = (x - x0 - fw) / 12;
        for (double y = half(y0 - 26 + k * 3.5); y < y0 - 2 - k * 5; y += .5) {
            double v = (y - (y0 - 26 + k * 3.5)) / (24 - k * 8.5);
            bool gap = fmod(x - x0 - fw, 4) > 1 && v > .12 && v < .55;
            put(x, y, gap ? WINDOW : v > .62 && v < .9 ? RED : IRON, gap ? .02 : v > .62 && v < .9 ? .28 : v >= .9 ? .05 : .38);
        }
    }
    EACH(x0, x0 + fw, y0 - 26, y0 - 2) { // front
        double u = x - x0, v = y - y0 + 26;
        int m = IRON; double t = u < .5 ? 1 : u >= fw - .5 ? .15 : .72;
        if (v > 1.5 && v < 12) { double q = fmod(u - 1.5, 7.7); if (u > 1.5 && u < fw - 1.5 && q < 6) { m = WINDOW; t = q < .5 || v < 2.5 ? .95 : .03; } }
        else if (v >= 13.5 && v < 21) {
            m = STONE; t = v < 14 ? 1 : .9 - (u > fw * .7 ? .15 : 0);
            if (v > 15 && v < 19.5 && ((u > 2 && u < 9) || (u > fw - 9.5 && u < fw - 2.5))) { m = RED; t = v < 15.5 ? .2 : .5; }
            if (hypot(u - fw / 2, v - 17) < 1.8) { m = WINDOW; t = .001; } // headlamp
        } else if (v >= 21) t = v < 22 ? .9 : .06;
        put(x, y, m, t);
    }
    for (double y = 0; y < 7; y += .5) { // stepped roof with a clerestory
        double in = y < 1.5 ? 6 - y : y < 4 ? 4 : -1 - (y - 4) * .3, end = fw + 11 - (y < 4 ? 3 : 0);
        for (double x = in; x < end; x += .5) put(x0 + x, y0 - 33 + y, y >= 1.5 && y < 4 && fmod(x, 3) > .5 ? WINDOW : y < 4 ? ROCK : IRON, y >= 1.5 && y < 4 && fmod(x, 3) > .5 ? .05 : y < .5 || (y >= 4 && y < 4.5) ? .95 : y >= 6 ? .1 : x > fw ? .35 : .6);
    }
    for (int i = 0; i < 2; i++) box(x0 + 3 + i * 15, x0 + 7 + i * 15, y0 - 3, y0, ROOF, .03);
    box(x0 + 2, x0 + fw - 2, y0 - 2, y0 - 1.5, IRON, .4);
}
static void build_frisco(void) {
    static const double hills[][2] = { { -1, 99 }, { 16, 97 }, { 34, 101 }, { 58, 105 }, { 78, 104 }, { 94, 98 }, { 109, 94 }, { 122, 98 }, { 136, 102 }, { 150, 101 }, { 160, 99 }, { 172, 103 }, { 186, 107 }, { 204, 104 }, { 231, 106 } };
    for (double x = 0; x < W; x += .5) {
        double back = 100 + (noise(x / 15, 3) - .5) * 9, top = along(hills, PW_ARRAY_LEN(hills), x) + (noise(x / 3, 5) - .5) * 1.6;
        for (double y = half(back); y < GATE; y += .5) put(x, y, FAR, .72);
        for (double y = half(top); y < GATE; y += .5) {
            double u = x - (y - top) * .9, fold = noise(u / 6, 9 + y / 30), t = .5 + (fold - noise((u + 2) / 6, 9 + y / 30)) * 3 + (noise(x / 1.5, y) - .5) * .4;
            put(x, y, y > GATE - 4 + noise(x / 4, 8) * 5 ? CLIFF : bayer(floor(x * 2), floor(y * 2)) < (x < 60 ? .45 : .22) ? FAR : MEADOW, t + .12);
        }
    }
    box(0, W, GATE, 158, LAKE, 0);
    for (double y = 88; y < 116; y += .5) { double w = .3 + (y - 88) * .11; for (double x = half(192.5 - w); x < 192.5 + w; x += .5) put(x, y, STONE, x < 192.5 ? .9 : .4 + (fmod(y, 2) < .5 ? .2 : 0)); } // the pyramid downtown
    build_bridge();

    // the city runs down to the water
    for (int row = 0; row < 3; row++) for (int i = 0; i < 24; i++) {
        double x0 = 56 + i * 5.2 + row * 2, d = fabs(x0 - 117), top = 140 + row * 4 - d * .12 + hash(i, row + 13) * 3.5, w = 4 + hash(i, row + 14) * 2;
        int m = (int[]){ STONE, AZURE, BUTTER, STONE }[(int)(hash(i, row + 15) * 4)];
        if (hash(i, row + 16) < .2) { tree(x0 + 2, top + 3, 3.5, 3.5, 500 + i + row * 30, LEAF); continue; }
        EACH(half(x0), x0 + w, half(top), 158) put(x, y, y < top + 1.5 ? ROOF : fmod(x - x0, 1.5) < .5 && fmod(y - top, 2.5) < 1 && x > x0 + .5 ? WINDOW : m, y < top + 1.5 ? .45 : fmod(x - x0, 1.5) < .5 && fmod(y - top, 2.5) < 1 && x > x0 + .5 ? hash(x * 2, y) * 1.1 : x < x0 + w * .6 ? .68 : .4);
    }

    // the street, falling away from us
    for (double y = 153; y < SCENE; y += .5) {
        double k = pow((y - 153) / 28, 1.05), l = 110 - 80 * k, r = 123 + 104 * k, c = 116 - 2 * k;
        for (double x = 0; x < W; x += .5) {
            double pave = 1 + 17 * k, t = .5 + (noise(x / 9, y / 1.5) - .5) * .22 + speck(x, y) * .06;
            if (x < l - pave - 2 || x > r + pave + 2) { put(x, y, LEAF, .3 + (noise(x / 1.4, y) - .5) * .6); continue; }
            if (x < l || x > r) { double e = x < l ? l - x : x - r; put(x, y, SAND, e < .5 + k ? 1 : e < 1 + k * 1.6 ? .3 : fmod(e, 6 * k + 1) < .5 ? .5 : .78); continue; }
            int m = ROAD;
            if (fabs(fabs(x - c) - .4 - k * .9) < .15 + k * .5) { m = BUTTER; t = 1; } // double line
            else if (fabs(x - mix(c, r, .52)) < .2 + k * .5 && fmod(k * 9, 1.6) < 1) { m = STONE; t = 1; }
            for (int i = 0; i < 3; i++) if (fabs(x - mix(l, c, .38 + i * .17)) < .15 + k * .3) t = i == 1 ? .1 : .16; // rails, and the slot for the cable
            put(x, y, m, t);
        }
    }

    // left side
    for (double y = 126; y < 152; y += .5) for (double x = 0; x < 30 - PW_MAX(0, 130 - y) * .8; x += .5) put(x, y, y < 131 ? ROOF : AZURE, y < 131 ? .55 - (x > 22) * .2 : .5 - (fmod(y, 1.5) < .5 ? .1 : 0));
    for (int i = 0; i < 2; i++) box(20 + i * 5, 22 + i * 5, 135, 140, WINDOW, .3 * i + .2);
    EACH(29, 59, 132, 158) {
        double e = 52 + (y - 132) * .9;
        if (y < 140) { if (x > 31 - (y - 132) * .25 && x < e) put(x, y, SAND, x < e - 7 ? .34 + (fmod(y, 1.5) < .5 ? -.12 : 0) + speck(x, y) * .1 : .1); }
        else put(x, y, BUTTER, (x < 45 ? .42 : .72) - (fmod(y, 1.5) < .5 ? .08 : 0));
    }
    gable(51.5, 7, 131.5, 140, 158); window(50.5, 142, 1.5, 5); window(54, 142, 1.5, 5); window(33, 143, 2, 4); window(38, 143, 2, 4);
    tree(27, 154, 10, 6.5, 600, LEAF); tree(43, 157, 9, 6, 601, LEAF); tree(54, 158, 5, 4, 602, LEAF); tree(6, 162, 12, 7, 603, LEAF);
    for (double x = 0; x < 57; x += .5) for (double y = half(168 - x * .16); y < 173 - x * .19; y += .5) put(x, y, SAND, y < 168.5 - x * .16 ? .95 : .3 + masonry(x, y));
    limb(11, 175, 10, 142, 3, 2, 0); limb(10, 150, 2, 140, 1.5, .8, 0); limb(10, 149, 19, 139, 1.5, .8, 0);
    tree(10, 135, 15, 11, 604, LEAF);

    // right side: the painted houses, small ones first
    lady(129, 3, 142, 146, 156, STONE, 3); lady(136, 3.5, 139, 144, 156.5, BUTTER, 3); lady(143.5, 4, 136, 141.5, 157, STONE, 4);
    lady(152.5, 5.5, 129, 137, 158.5, AZURE, 5); lady(166, 7, 122, 132, 160, STONE, 7); lady(184, 9, 111, 125, 163, BUTTER, 9);
    lady(208, 12, 98, 116, 165, AZURE, 14);
    box(221, 224, 93, 102, RED, .3); box(221, 222, 93, 102, RED, .55); box(220.5, 224.5, 92.5, 93.5, STONE, .8);
    tree(140, 156, 4, 3, 610, LEAF); tree(158, 159, 5, 3, 611, LEAF); tree(174, 162, 6, 3.5, 612, LEAF); tree(192, 165, 6, 4, 613, LEAF); tree(215, 169, 7, 5, 614, LEAF); tree(226, 163, 8, 8, 615, LEAF);
    limb(154, 164, 154, 152, 1.2, 1, 0); tree(154, 148, 7.5, 6, 616, LEAF);

    car(121, 159, 5.5, BUTTER); car(131, 162, 8, RED); car(143, 165, 11, AZURE); car(166, 173, 21, STONE);
    cable_car(60, 175);
    double x = street[0][0], y = street[0][1], foot = street[0][2];
    box(x, x + 1.5, y + 2, foot, ROOF, .04); box(x - 1, x + 2.5, foot - 3, foot, ROOF, .05); box(x - 1.5, x + 3, foot - 1, foot, ROOF, .15);
    box(x - 1, x + 2.5, y - 3, y + 2, WINDOW, .001); box(x - 1.5, x + 3, y - 3.5, y - 3, ROOF, .05); box(x - .5, x + 2, y - 4.5, y - 3.5, ROOF, .05); box(x, x + 1.5, y - 6, y - 4.5, ROOF, .05);
}

// ---------- drawing Da Nang: the Golden Bridge, held up by two stone hands ----------
#define SEA_LINE 87
static const uint32_t golds[SCENES][3] = { // gilded steel; floodlit at night
    [DAWN] = { 0x8a4438, 0xe09a48, 0xffe09a }, [MORNING] = { 0x7a5226, 0xdca03c, 0xffe48e }, [NOON] = { 0x855018, 0xe8a828, 0xffec90 },
    [GOLDEN] = { 0x74451c, 0xe2982c, 0xffe07c }, [DUSK] = { 0x74301e, 0xe08a28, 0xffd860 }, [NIGHT] = { 0x8a4a10, 0xf0a42c, 0xfff09c },
    [STORM] = { 0x4a3818, 0xa87c2c, 0xe4c060 }, [RAIN] = { 0x5e481e, 0xb88c38, 0xecca74 }, [GRAY] = { 0x6e5020, 0xcc9836, 0xf6d880 },
    [FOG] = { 0x9c8c62, 0xc4ac70, 0xdccc98 }, [SNOW] = { 0x6a5430, 0xc89c48, 0xf8e0a0 },
};
typedef struct { double x, y, r; } Joint;
// A stone finger or palm: a chain of round joints, lit from the upper left as one smooth body, cracked, weathered and mossy.
static double swell_at(const Joint *j, int n, double x, double y, double *along_it) { // how far it bulges toward us, under 0 outside
    double best = -99;
    for (int i = 0; i < n - 1; i++) {
        double dx = j[i + 1].x - j[i].x, dy = j[i + 1].y - j[i].y, u = PW_CLAMP(((x - j[i].x) * dx + (y - j[i].y) * dy) / (dx * dx + dy * dy), 0, 1);
        double r = mix(j[i].r, j[i + 1].r, u), d = hypot(x - j[i].x - dx * u, y - j[i].y - dy * u), h = d < r ? sqrt(r * r - d * d) : r - d;
        if (h > best) { best = h; if (along_it) *along_it = i + u; }
    }
    return best;
}
static void stone_limb(const Joint *j, int n, int seed, double shade) {
    double x0 = 999, x1 = 0, y0 = 999, y1 = 0;
    for (int i = 0; i < n; i++) { x0 = PW_MIN(x0, j[i].x - j[i].r); x1 = PW_MAX(x1, j[i].x + j[i].r); y0 = PW_MIN(y0, j[i].y - j[i].r); y1 = PW_MAX(y1, j[i].y + j[i].r); }
    EACH(half(x0), x1 + 1, half(y0), PW_MIN(y1 + 1, SCENE)) {
        double at = 0, h = swell_at(j, n, x, y, &at);
        if (h < 0) continue;
        double hx = (PW_MAX(swell_at(j, n, x + .7, y, NULL), 0) - PW_MAX(swell_at(j, n, x - .7, y, NULL), 0)) / 1.4, hy = (PW_MAX(swell_at(j, n, x, y + .7, NULL), 0) - PW_MAX(swell_at(j, n, x, y - .7, NULL), 0)) / 1.4;
        double light = (hx * .62 + hy * .5 + .62) / sqrt(1 + hx * hx + hy * hy), t = .22 + light * .78 - shade;
        t += (fbm(x / 2.6 + seed, y / 2.6) - .5) * .5 + speck(x, y) * .1; // weathered
        double fold = at - floor(at), r = j[(int)floor(at)].r;
        if (floor(at) >= 1 && fold * 8 < .55 && r < 9 && h > r * .12) t -= .32; // a crease at each knuckle
        if (fabs(noise(x / 5 + seed, y / 6.5) - .5) < .022) t -= .26; // cracks
        double moss = fbm(x / 5 + seed * 3, y / 5) + (y - y0) / (y1 - y0) * .1 - light * .08;
        bool green = (moss - (r > 9 ? .67 : .635)) / .05 > bayer(floor(x * 2), floor(y * 2)) && h > .8; // thins out at its edges
        if (h < 1.1 && (hx < .2 || hy < -.2)) { t = .03; green = false; } // dark edge away from the light
        put(x, y, green ? MOSS : WORN, green ? .1 + t * .75 : t);
    }
}

static const double far_rail[][2] = { { -1, 167 }, { 22, 153.5 }, { 47, 142 }, { 95, 127 }, { 132, 116.5 }, { 170, 110.6 }, { 200, 108.6 }, { 231, 107.8 } };
static const double near_rail[][2] = { { 15, 187 }, { 26.5, 179.5 }, { 57, 160 }, { 78, 148.5 }, { 100, 138.4 }, { 132, 126.4 }, { 163, 118 }, { 197, 112.8 }, { 231, 111.2 } };
static const double keel[][2] = { { 40, 187 }, { 50, 181 }, { 76, 167.5 }, { 106, 150 }, { 132, 137.4 }, { 163, 126.2 }, { 197, 118.6 }, { 231, 116.4 } };
#define LINE(p, x) along(p, PW_ARRAY_LEN(p), x)
static double nearness(double x) { return PW_CLAMP(1 - x / 200, 0, 1); }
static void visitor(double x, double y, double tall, int m, double t) { // y is where they stand
    double w = half(PW_MAX(tall * .26, 1)), l = half(x - w / 2), big = tall > 9;
    box(l - .5, l + w + 1.5 + big, y - .5, y + .5, PLANK, .08); // shadow
    box(l, l + half(w * .45), half(y - tall * .45), y, ROOF, .2); box(l + w - half(w * .45), l + w, half(y - tall * .45), y - .5 * big, ROOF, .08);
    box(l, l + w, half(y - tall * .82), half(y - tall * .42), m, t); box(l + w - .5, l + w, half(y - tall * .82), half(y - tall * .42), m, t - .3);
    if (big) { box(l - .5, l, half(y - tall * .78), half(y - tall * .5), m, t + .15); box(l + w, l + w + .5, half(y - tall * .78), half(y - tall * .5), m, t - .35); }
    double hw = big ? 1.5 : 1, hl = half(x - hw / 2);
    box(hl, hl + hw, half(y - tall), half(y - tall * .82), SAND, .5); box(hl, hl + hw, half(y - tall), half(y - tall) + .5 + .5 * big, ROCK, .04);
}
static void build_danang(void) {
    static const double isles[][2] = { { 80, 88 }, { 88, 84.5 }, { 96, 82.6 }, { 106, 84.5 }, { 116, 86 }, { 123, 88 }, { 172, 88 }, { 180, 85.5 }, { 190, 84.5 }, { 200, 84 }, { 211, 81 }, { 220, 83.5 }, { 231, 85 } };
    static const double ridge[][2] = { { -1, 84 }, { 12, 81 }, { 26, 86 }, { 40, 79.5 }, { 55, 76 }, { 68, 81 }, { 84, 88 }, { 100, 95 }, { 118, 101 }, { 138, 107.5 }, { 152, 112 }, { 170, 114 }, { 231, 112 } };
    static const double spur[][2] = { { -1, 110 }, { 14, 109 }, { 30, 114 }, { 48, 123 }, { 70, 130 }, { 100, 128 }, { 130, 124 }, { 160, 120 }, { 200, 118 }, { 231, 117 } };
    box(0, W, SEA_LINE, 122, LAKE, 0);
    for (double x = 80; x < W; x += .5) { double top = LINE(isles, x) + (noise(x / 3, 7) - .5); if (x > 122 && x < 173) continue; for (double y = half(top); y < (x > 172 ? 88 + 5.5 * smooth((x - 184) / 30) : 88.5); y += .5) put(x, y, y > top + 1 && bayer(floor(x * 2), floor(y * 2)) > .5 && x > 184 ? MEADOW : FAR, .6 + (noise(x / 3 + y / 3, 8) - .5) * .8); }
    for (double x = 0; x < W; x += .5) { // green mountains running down to the sea
        double top = LINE(ridge, x) + (noise(x / 5, 15) - .5) * 2 + (noise(x / 1.3, 16) - .5) * .9;
        for (double y = half(top); y < 135; y += .5) {
            double deep = y - top, u = x + deep * (.5 - 1.4 * smooth((x - 16) / 20) + 1.9 * smooth((x - 45) / 20)), fold = noise(u / 8, 19 + y / 40) - noise((u + 3) / 8, 19 + y / 40), fine = noise(x / 1.4, y / 1.2 + 3) - .5;
            double t = .52 + fold * 1.7 + fine * .5 - deep * .006 + (deep < 1.5 ? .15 : 0);
            put(x, y, bayer(floor(x * 2), floor(y * 2)) < .42 - deep * .006 ? MEADOW : LEAF, t);
        }
    }
    for (double x = 0; x < W; x += .5) { double top = LINE(spur, x) + (noise(x / 4, 25) - .5) * 4; for (double y = half(top); y < SCENE; y += .5) put(x, y, LEAF, .16 + (noise(x / 2, y / 1.6) - .5) * .4); } // the nearer woods, shadow first
    for (int row = 0; row < 7; row++) for (int i = 0; i < 26; i++) { // then round crowns, bigger toward us
        double x = i * 9.4 + hash(i, row + 900) * 8 - 6, y = LINE(spur, x) + 3 + row * 9.5 + hash(i, row + 910) * 5, r = 4 + row * .75 + hash(i, row + 920) * 2.5;
        if (y < SCENE + 6) tree(x, y, r * 1.25, r * .85, 900 + i + row * 26, LEAF);
    }

    // the far hand, then the near one: what is behind the bridge
    static const Joint far1[] = { { 161.5, 102, 3.3 }, { 162, 108, 3.6 }, { 163.5, 118, 3.8 } }, far2[] = { { 166, 97.5, 3.2 }, { 166.5, 105, 3.5 }, { 167.5, 118, 3.7 } }, far3[] = { { 171, 94, 3.2 }, { 171.3, 102.5, 3.5 }, { 172, 118, 3.7 } }, far4[] = { { 176.5, 98, 3.1 }, { 177.5, 105.5, 3.4 }, { 179, 118, 3.7 } };
    stone_limb(far4, 3, 24, .02); stone_limb(far1, 3, 21, .02); stone_limb(far2, 3, 22, .02); stone_limb(far3, 3, 23, 0);
    static const Joint far_palm[] = { { 167, 124, 5 }, { 180, 134, 8 }, { 192, 139, 10 }, { 204, 136, 8 } };
    stone_limb(far_palm, 4, 25, .12);
    static const Joint near1[] = { { 42, 111.5, 6.2 }, { 45.5, 125, 6.6 }, { 52, 138, 7.4 }, { 58, 150, 9 } }, near2[] = { { 57.8, 103, 5.3 }, { 59, 117, 5.6 }, { 61.5, 130, 6 }, { 64, 146, 7 } }, near3[] = { { 73.2, 107.5, 5.2 }, { 72.8, 119, 5.5 }, { 71.5, 130, 6 }, { 71, 142, 6.5 } }, near4[] = { { 86, 113.6, 4.6 }, { 85.5, 122.5, 4.9 }, { 84, 136, 5.4 } };
    stone_limb(near4, 3, 34, .03); stone_limb(near3, 4, 33, .02); stone_limb(near2, 4, 32, 0); stone_limb(near1, 4, 31, 0);
    static const Joint near_palm[] = { { 78, 186, 9 }, { 92, 176, 13 }, { 112, 168, 15 }, { 130, 184, 16 } };
    stone_limb(near_palm, 4, 35, .16);

    // steel trees that carry the bridge
    static const double props[][3] = { { 151, 158, 1.9 }, { 218.5, 141, 1.3 } };
    for (int i = 0; i < 2; i++) {
        double x = props[i][0], w = props[i][2], top = LINE(keel, x) - 1, fork = top + 9 * w / 1.9;
        for (double y = half(top); y < fork; y += .5) for (int side = -1; side <= 1; side++) { double c = x + side * (fork - y) * .85; for (double v = -w * .45; v < w * .45; v += .5) put(c + v, y, IRON, v < 0 ? .7 : .2); }
        EACH(half(props[i][0] - w), props[i][0] + w, half(fork), props[i][1]) put(x, y, IRON, x < props[i][0] - w * .3 ? .85 : x < props[i][0] + w * .3 ? .5 : .1);
    }
    static const double crags[][4] = { { 189, 151, 8, 6 }, { 202, 146, 9, 6.5 }, { 213, 149, 8, 6 }, { 197, 154, 9, 5 }, { 159, 173, 9, 6 }, { 170, 177, 9, 6 }, { 153, 180, 8, 5 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(crags); i++) boulder(crags[i][0], crags[i][1], crags[i][2], crags[i][3], 940 + i);

    // the bridge itself: far railing, planks, people, then the near railing over a golden beam
    for (double x = 0, bars = 0; x < W; x += .5) {
        double k = nearness(x), top = LINE(far_rail, x), base = top + 3.2 + 5.5 * k, near = LINE(near_rail, x), was = bars;
        bars += .5 / (1 + 1.9 * k); // so many bars so far; every fourth is a post
        bool slat = floor(bars) > floor(was), post = slat && (int)bars % 4 == 0;
        for (double y = half(top); y < base; y += .5) {
            bool bar = y < half(top) + .5 + (k > .4) * .5, mid = y == half(mix(top, base, .5));
            if (bar || post || mid || (slat && k > .15)) put(x, y, IRON, bar ? 1 : post ? .85 : mid ? .7 : .36);
        }
        for (double y = half(base); y < PW_MIN(near + 1, SCENE); y += .5) {
            double v = (y - base) / PW_MAX(near - base, .5), wide = 1.5 + (k > .45) * .5 + (k > .75) * .5, board = fmod(half(y - x * .125 + 400), wide);
            put(x, y, PLANK, (y < base + 1 ? .28 : .78 - v * .14) - (board < .5 ? .24 : 0) + (hash((int)(half(y - x * .125 + 400) / wide), 5) - .5) * .16);
        }
    }
    visitor(40, 163, 14, AZURE, .5); visitor(45.5, 162, 12.5, BUTTER, .55); visitor(67, 147.5, 12.5, RED, .6); visitor(73.5, 146, 12, BUTTER, .4); for (double v = 0; v < 2; v += .5) box(73.5 - .5 - v, 74 + v, 133 + v, 133.5 + v, BUTTER, v < 1 ? 1 : .7); /* a straw hat */ visitor(135.5, 122.5, 7, RED, .5); visitor(138.5, 122, 6.5, STONE, .7); visitor(143, 120.5, 6.5, STONE, .9); visitor(218, 111, 5, AZURE, .4);
    for (double x = 14, bars = 0; x < W; x += .5) {
        double k = nearness(x), near = LINE(near_rail, x), low = LINE(keel, x), beam = mix(near, low, .56), was = bars;
        bars += .5 / (1 + 1.6 * k);
        bool slat = floor(bars) > floor(was), post = slat && (int)bars % 5 == 0;
        for (double y = half(near); y < PW_MIN(low, SCENE); y += .5) {
            if (y < beam) { // openwork over the shaded boards
                double v = (y - near) / (beam - near);
                bool bar = y < half(near) + .5 + (k > .3) * .5, mid = y == half(mix(near, beam, .4)) && k > .15;
                if (bar || slat || mid || v > .86) put(x, y, IRON, bar ? 1 : v > .86 ? .3 : post ? .95 : mid ? .8 : .6); else put(x, y, PLANK, .3 - v * .12);
            } else { double v = (y - beam) / (low - beam); put(x, y, IRON, v < .16 ? .98 : v < .3 ? .74 : v < .36 ? .3 : v < .68 ? .55 - v * .2 : v < .74 ? .5 : .2 - v * .12); }
        }
    }

    // thumbs, in front of it
    static const Joint far_thumb[] = { { 198, 105, 4.4 }, { 200, 113, 4.8 }, { 203, 123, 6 }, { 205, 135, 7.5 } };
    stone_limb(far_thumb, 4, 26, 0);
    static const Joint near_thumb[] = { { 104.5, 126, 8.2 }, { 108, 140, 8.6 }, { 112, 153, 10 }, { 121, 169, 15 }, { 137, 190, 20 } };
    stone_limb(near_thumb, 5, 36, 0);

    static const double bush[][4] = { { 6, 143, 11, 7 }, { 20, 141, 8, 5 }, { 2, 152, 9, 6 }, { 222, 158, 13, 10 }, { 205, 165, 11, 7 }, { 226, 172, 13, 9 }, { 190, 172, 9, 6 }, { 207, 179, 13, 7 }, { 184, 181, 9, 5 }, { 162, 186, 9, 5 } };
    for (unsigned int i = 0; i < PW_ARRAY_LEN(bush); i++) if (i > 2) tree(bush[i][0], bush[i][1], bush[i][2], bush[i][3], 960 + i, LEAF);
}
// Colors for the coast: basalt, whitewash and red paint, everything a little greyer than at the castle.
static uint32_t times(uint32_t a, uint32_t b) { return (a >> 16 & 255) * (b >> 16 & 255) / 255 << 16 | (a >> 8 & 255) * (b >> 8 & 255) / 255 << 8 | (a & 255) * (b & 255) / 255; }
static uint32_t grey(uint32_t c, double k) { uint32_t v = ((c >> 16 & 255) * 3 + (c >> 8 & 255) * 6 + (c & 255)) / 10; return blend(c, v * 93 / 100 << 16 | v << 8 | PW_MIN(v * 105 / 100, 255), k); }
static void paint_scene(int s);
static void build_halo(int s);
static void set_scene(void) {
    Colors *colors0 = g_pw->colors0;
    Paints *paints0 = g_pw->paints0;
    uint32_t (*leaves0)[3] = g_pw->leaves0;
    int is = g_pw->scene_built;
    if (is == conf.scene) return;
    if (is < 0) { memcpy(colors0, k_pw_colors0, sizeof g_pw->colors0); memcpy(paints0, k_pw_paints0, sizeof g_pw->paints0); memcpy(leaves0, k_pw_leaves0, sizeof g_pw->leaves0); }
    g_pw->scene_built = conf.scene;
    memcpy(colors, colors0, sizeof g_pw->colors0); memcpy(paints, paints0, sizeof g_pw->paints0); memcpy(leaves, leaves0, sizeof g_pw->leaves0);
    memset(mat, AIR, sizeof mat); memset(tone, 0, sizeof tone);
    horizon = conf.scene == CASTLE ? 143 : conf.scene == RIVENDALE ? 133 : conf.scene == FUJI ? BAY : conf.scene == PARIS ? SEINE : conf.scene == FRISCO ? GATE : conf.scene == DANANG ? SEA_LINE : SEA;
    shore = conf.scene == CASTLE ? SHORE : conf.scene == RIVENDALE ? POOL : conf.scene == FUJI ? BAY : conf.scene == PARIS ? SEINE : conf.scene == FRISCO ? GATE : conf.scene == DANANG ? SEA_LINE : SEA;
    if (conf.scene == COAST) for (int i = 0; i < SCENES; i++) {
        Paints *p = &paints[i];
        for (int k = 0; k < 3; k++) {
            uint32_t stone = p->stone[k];
            p->stone[k] = blend(grey(stone, .5), 0xffffff, i == NIGHT || i == STORM ? .06 : .12 * k);
            p->roof[k] = times(blend(stone, 0xffffff, .15), k ? 0xd8604c : 0xb06058);
            p->rock[k] = blend(grey(p->rock[k], .55), p->lake[0], .22);
            p->wood[k] = grey(p->wood[k], .15); p->grass[k] = grey(p->grass[k], .15); p->far[k] = grey(p->far[k], .2);
        }
        for (int k = 0; k < 2; k++) { p->lake[k] = grey(p->lake[k], .22); colors[i].cloud[k] = grey(colors[i].cloud[k], .15); }
        for (int k = 0; k < 8; k++) colors[i].sky[k] = grey(colors[i].sky[k], .2);
        colors[i].ink[0] = grey(colors[i].ink[0], .2);
    }
    if (conf.scene == RIVENDALE) for (int i = 0; i < SCENES; i++) if (i != NIGHT && i != SNOW) for (int k = 0; k < 3; k++) paints[i].roof[k] = blend(paints[i].roof[k], leaves[i][k], .22); // slate gone a little green
    if (conf.scene == DANANG) for (int i = 0; i < SCENES; i++) if (i != NIGHT && i != SNOW && i != FOG) for (int k = 0; k < 3; k++) leaves[i][k] = blend(times(leaves[i][k], 0xd8e8dc), paints[i].grass[k], k == 2 ? .3 : .2); // deep mountain green
    if (conf.scene == DANANG) for (int k = 0; k < 3; k++) { paints[DAWN].grass[k] = (uint32_t[]){ 0x45405a, 0x7e7a62, 0xb8a87c }[k]; paints[DUSK].grass[k] = (uint32_t[]){ 0x2c2230, 0x625034, 0xa8843e }[k]; } // moss
    if (conf.scene == DANANG) { // violet evenings
        static const uint32_t sky[8] = { 0x75558c, 0x865a8c, 0x9d6188, 0xbd6c7c, 0xdc7f66, 0xf09755, 0xf8ae54, 0xfcc466 };
        memcpy(colors[DUSK].sky, sky, sizeof sky);
        colors[DUSK].cloud[0] = 0x93587f; colors[DUSK].cloud[1] = 0xd8765f; colors[DUSK].ink[0] = 0x3a1f38;
        leaves[DAWN][0] = 0x3c3c50; leaves[DAWN][1] = 0x7a7a5c; leaves[DAWN][2] = 0xd2b884; // palms stay green at sunrise
        paints[DUSK].lake[0] = 0x6a4468; paints[DUSK].lake[1] = 0xeba06c;
        for (int k = 0; k < 3; k++) { paints[DUSK].far[k] = (uint32_t[]){ 0x7e4a68, 0xa05e6c, 0xd08064 }[k]; paints[DUSK].stone[k] = (uint32_t[]){ 0x3e2440, 0x94586a, 0xf0a878 }[k]; paints[DUSK].wood[k] = (uint32_t[]){ 0x5e3a5e, 0x7c4c66, 0x9c6068 }[k]; leaves[DUSK][k] = (uint32_t[]){ 0x2c1c2c, 0x5a4430, 0xb08a3c }[k]; }
    }
    if (conf.scene == CASTLE) build_castle(); else if (conf.scene == RIVENDALE) build_rivendale(); else if (conf.scene == FUJI) build_fuji(); else if (conf.scene == PARIS) build_paris(); else if (conf.scene == FRISCO) build_frisco(); else if (conf.scene == DANANG) build_danang(); else build_coast();
    for (int i = 0; i < SCENES; i++) paint_scene(i);
    for (int i = 0; i <= SCENES; i++) build_halo(i);
    drawn++; forecast++;
}

// Halos: how much warm light reaches each pixel from lit windows and lamps, for every kind of light and, last, for bad weather at night.
static void blur(float *a, float *b, int r) { // three box blurs come close to a round falloff
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < FS; y++) {
            float sum = 0, *row = a + y * FW;
            for (int x = -r; x < FW; x++) { if (x + r < FW) sum += row[x + r]; if (x - r - 1 >= 0) sum -= row[x - r - 1]; if (x >= 0) b[y * FW + x] = sum / (2 * r + 1); }
        }
        float *sums = g_pw->blur_sums;
        memset(sums, 0, sizeof g_pw->blur_sums);
        for (int y = -r; y < FS; y++) for (int x = 0; x < FW; x++) {
            if (y + r < FS) sums[x] += b[(y + r) * FW + x];
            if (y - r - 1 >= 0) sums[x] -= b[(y - r - 1) * FW + x];
            if (y >= 0) a[y * FW + x] = sums[x] / (2 * r + 1);
        }
    }
}
static void build_halo(int s) {
    static const double strength[SCENES + 1] = { [DAWN] = .35, [GOLDEN] = .3, [DUSK] = .7, [NIGHT] = 1, [STORM] = .8, [RAIN] = .6, [GRAY] = .3, [FOG] = .9, [SNOW] = .7, [SCENES] = 1 };
    float *close = g_pw->halo_close, *wide = g_pw->halo_wide, *spare = g_pw->halo_spare;
    memset(halo[s], 0, sizeof halo[s]);
    if (strength[s] <= 0) return;
    double lit = s == SCENES ? .6 : paints[s].lit;
    for (int y = 0; y < FS; y++) for (int x = 0; x < FW; x++) {
        double t = tone[y][x], v = 0;
        if (mat[y][x] == WINDOW && t < lit) v = t <= .01 ? 4 : 1; // a bare lamp is brighter than a window
        else if (mat[y][x] == IRON && (s == NIGHT || s == SCENES)) v = conf.scene == PARIS ? .26 : conf.scene == DANANG ? .12 : .03;
        close[y * FW + x] = wide[y * FW + x] = v;
    }
    if (conf.scene == FRISCO) for (double x = 3; x < 160; x += 5) close[(int)(deck_y(x) * 2 - 2) * FW + (int)(x * 2)] = 9; // along the bridge
    if (conf.scene == DANANG) for (double x = 30; x < W; x += 12) close[PW_MIN((int)(LINE(far_rail, x) * 2), FS - 1) * FW + (int)(x * 2)] = 16;
    blur(close, spare, 3); blur(wide, spare, 13);
    int above[FW] = { 0 };
    for (int y = 0; y < FS; y++) for (int x = 0; x < FW; x++) {
        int i = y * FW + x;
        double v = (close[i] * .34 + wide[i] * .95) * (mat[y][x] == IRON || mat[y][x] == WINDOW ? .45 : 1);
        if (mat[y][x] != LAKE) above[x] = y;
        else { int from = above[x] - (y - above[x]) * 1.55; if (from > 0) v += (close[from * FW + x] * .35 + wide[from * FW + x] * .95) * (1 - (y - above[x]) / 110.0); } // and again in the water
        halo[s][y][x] = PW_CLAMP(v * strength[s], 0, .42) * 255;
    }
}

static void paint_scene(int s) {
    const Paints *p = &paints[s];
    uint32_t sand[3];
    for (int k = 0; k < 3; k++) sand[k] = blend(p->stone[k], p->rock[k], .45);
    uint32_t cliff[3], meadow[3], fall[3] = { blend(p->lake[0], p->lake[1], .55), blend(p->lake[1], foam_color(s), .3), blend(p->lake[1], foam_color(s), .85) };
    for (int k = 0; k < 3; k++) { cliff[k] = blend(p->rock[k], p->far[k], .5); meadow[k] = blend(leaves[s][k], p->far[k], .5); }
    uint32_t road[3], azure[3], butter[3]; // asphalt, and two colors of house paint
    for (int k = 0; k < 3; k++) {
        road[k] = blend(grey(p->stone[k], .7), p->lake[0], k == 2 ? .3 : .42);
        azure[k] = times(blend(p->stone[k], 0xffffff, s == NIGHT ? 0 : .16), 0x9cc8f4); butter[k] = times(blend(p->stone[k], 0xffffff, s == NIGHT ? 0 : .08), 0xffe08c);
    }
    uint32_t worn[3], plank[3], moss[3]; // old concrete, sunburnt boards, and faded moss
    for (int k = 0; k < 3; k++) { worn[k] = blend(grey(p->stone[k], .72), foam_color(s), s == NIGHT ? 0 : k * .12); plank[k] = blend(sand[k], reds[s][k], .3); moss[k] = blend(p->grass[k], worn[k], .5); }
    uint32_t cap[3] = { blend(p->far[1], foam_color(s), .3), blend(p->far[2], foam_color(s), .62), blend(p->far[2], foam_color(s), .95) };
    const uint32_t *pairs[] = { [STONE] = p->stone, [ROOF] = p->roof, [ROCK] = p->rock, [GRASS] = p->grass, [FAR] = p->far, [HILL] = p->wood, [WOOD] = p->wood, [SAND] = sand, [CLIFF] = cliff, [MEADOW] = meadow, [LEAF] = leaves[s], [FALL] = fall, [RED] = reds[s], [BLOOM] = blooms[s], [CAP] = cap, [IRON] = conf.scene == DANANG ? golds[s] : irons[s], [ROAD] = road, [AZURE] = azure, [BUTTER] = butter, [WORN] = worn, [PLANK] = plank, [MOSS] = moss };
    int above[FW] = { 0 }; // the last row over each column that is not water
    for (int j = 0; j < FS; j++) for (int i = 0; i < FW; i++) {
        int m = mat[j][i];
        double x = i / 2.0, y = j / 2.0, t = tone[j][i], grain = bayer(i, j);
        uint32_t c = 0;
        if (m == AIR) c = colors[s].sky[7];
        else if (m == FRONT) c = colors[s].ink[0];
        else if (m == WINDOW) c = t < p->lit ? blend(0xffb43c, 0xffe79a, hash(i, j) * .5 + (t * 7 - floor(t * 7)) * .5) : t >= 1 ? blend(p->wood[0], p->lake[0], .5) : blend(p->stone[0], 0x05080f, .35);
        else if (m == LAKE) { // the picture upside down, squeezed, under streaks of light
            if (conf.scene == COAST) { // open sea: darker toward us, with each rock upside down under itself
                double d = y - SEA, n = noise(x / (4 + d * .7), y / (.7 + d * .03)) * .6 + noise(x / 3, y / .6 + 9) * .4;
                c = blend(p->lake[0], p->lake[1], floor(PW_CLAMP(.78 - d / 58 + (n - .5) * .8, 0, .99) * 6 + grain * .8) / 6);
                int from = above[i] - (j - above[i]) * 1.3;
                if (from > 0 && mat[from][i] != AIR && mat[from][i] != LAKE && n < .62) c = blend(c, art[s][from][i], .42 * (1 - PW_MIN((j - above[i]) / 46.0, 1)));
                art[s][j][i] = c;
                continue;
            }
            if (conf.scene == FUJI || conf.scene == PARIS || conf.scene == FRISCO || conf.scene == DANANG) { // calm water: everything stands on its own reflection
                double d = y - horizon, n = noise(x / (7 + d * .2), y / (.8 + d * .012)) * .6 + noise(x / 3.5, y / .7 + 9) * .4;
                c = blend(p->lake[0], p->lake[1], floor(PW_CLAMP(.86 - d / 52 + (n - .5) * .9, 0, .99) * 6 + grain * .8) / 6);
                int from = above[i] - 1 - (j - above[i]) * 1.55;
                if (from > 0 && mat[from][i] != AIR && mat[from][i] != LAKE && n < .64) c = blend(c, art[s][from][i], mat[from][i] == CAP || mat[from][i] == IRON ? .7 : .5);
                art[s][j][i] = c;
                continue;
            }
            int from = PW_MAX(shore * 4 - 1 - j - (int)((y - shore) * 3.2), 120);
            double n = noise(x / 14, y / 1.1) * .62 + noise(x / 4.5, y / .8 + 9) * .38, base = (n > .6 ? .75 : n > .54 ? .55 : n > .46 ? .34 : .08) + .12 * (1 - (y - horizon) / 38);
            c = blend(p->lake[0], p->lake[1], floor(PW_CLAMP(base, 0, .99) * 6 + grain * .8) / 6);
            if (y >= shore && mat[from][i] != AIR && n < .6) c = blend(c, art[s][from][i], .32);
        } else {
            bool open_above = j && mat[j - 1][i] != m && mat[j - 1][i] != WINDOW;
            if (s == SNOW && m == STONE && open_above) t = 1.2;
            if (s == SNOW && m == ROOF) t = t * .8 + .45;
            if (s == SNOW && m == ROCK) t = t > .42 ? t + .35 : t * .8;
            t = PW_CLAMP(floor(t * 10 + grain * .7) / 10, 0, 1);
            if (s == SNOW && m == CLIFF) t = t > .5 ? PW_MIN(t + .2, 1) : t * .9;
            if (s == SNOW && (m == SAND || m == ROAD)) t = t * .5 + .5;
            c = t < .5 ? blend(pairs[m][0], pairs[m][1], t * 2) : blend(pairs[m][1], pairs[m][2], t * 2 - 1);
        }
        if (m != LAKE) above[i] = j;
        double low = exp(-pow((y - (conf.scene == COAST ? 126 : conf.scene == RIVENDALE ? 139 : conf.scene == FUJI ? 135 : conf.scene == PARIS ? 140 : conf.scene == FRISCO ? 118 : conf.scene == DANANG ? 122 : 151)) / 7, 2)) * (.55 + fbm(x / 24, y / 4) * .8);
        if (s == DAWN && m != FRONT && m != AIR && low > .08) c = blend(c, colors[s].sky[7], PW_MIN(.8, floor(low * 8 + grain * .8) / 10)); // mist
        art[s][j][i] = c;
    }
}

// ---------- temperature digits: thick strokes with round ends ----------
typedef struct { int8_t x, y; } P;
#define END { -1, 0 }  // lift the pen
#define STOP { -2, 0 }
static const P glyphs[11][26] = {
    { {4,0},{15,0},{19,4},{19,41},{15,45},{4,45},{0,41},{0,4},{4,0},END,{9,19},{9,26},STOP },
    { {3,8},{10,1},{10,45},END,{0,45},{20,45},STOP },
    { {0,8},{0,4},{4,0},{15,0},{19,4},{19,16},{0,41},{0,45},{19,45},STOP },
    { {0,4},{4,0},{15,0},{19,4},{19,18},{15,22},{7,22},END,{15,22},{19,26},{19,41},{15,45},{4,45},{0,41},STOP },
    { {12,0},{0,31},{20,31},END,{14,20},{14,45},STOP },
    { {18,0},{1,0},{0,20},{14,20},{19,25},{19,40},{14,45},{4,45},{0,41},STOP },
    { {16,0},{5,0},{0,5},{0,41},{4,45},{15,45},{19,41},{19,24},{15,20},{0,20},STOP },
    { {0,4},{0,0},{19,0},{19,7},{7,45},STOP },
    { {4,21},{0,17},{0,4},{4,0},{15,0},{19,4},{19,17},{15,21},{4,21},{0,25},{0,41},{4,45},{15,45},{19,41},{19,25},{15,21},STOP },
    { {19,21},{4,21},{0,17},{0,4},{4,0},{15,0},{19,4},{19,40},{14,45},{3,45},STOP },
    { {3,24},{17,24},STOP }, // minus
};
static double segment(double x, double y, P a, P b) {
    double dx = b.x - a.x, dy = b.y - a.y, t = ((x - a.x) * dx + (y - a.y) * dy) / (dx * dx + dy * dy);
    t = PW_CLAMP(t, 0, 1);
    return hypot(x - a.x - t * dx, y - a.y - t * dy);
}
static bool in_glyph(int g, double x, double y) {
    const P *p = glyphs[g];
    if (g == 0 && hypot(x - 9.5, PW_MAX(0, fabs(y - 22.5) - 3)) < 2.9) return true;
    for (int i = 0; p[i + 1].x != -2; i++) {
        if (p[i].x < 0 || p[i + 1].x < 0 || (g == 0 && i > 9)) continue;
        if (segment(x, y, p[i], p[i + 1]) < 3.9) return true;
    }
    return false;
}
#define GW 66 // glyph bitmaps start 5 units left of and above the strokes
#define GH 112
static void build_digits(void) {
    for (int g = 0; g < 11; g++) for (int y = 0; y < GH; y++) for (int x = 0; x < GW; x++) bitmap[g][y][x] = in_glyph(g, x / 2.0 - 5, y / 2.0 - 5);
}


static void glyph(char c, int left, double shift) {
    int g = c == '-' ? 10 : c - '0', x0 = (left - 5) * 2, y0 = (int)round((13 + shift) * 2);
    if (g < 0 || g > 10) return;
    for (int pass = 0; pass < 2; pass++) // shadow, then the digit
        for (int j = 0; j < GH; j++) for (int i = 0; i < GW; i++) {
            int x = x0 + i + (pass ? 0 : 4), y = y0 + j + (pass ? 0 : 4);
            if (!bitmap[g][j][i] || x < 0 || x >= FW || y < 16 || y >= 148) continue;
            double edge = PW_MIN((y - 16) / 16.0, (147 - y) / 16.0); // rolls in and out through a dithered slot
            if (shift == 0 || edge >= bayer(x, y)) level[y][x] = pass ? 3 : 0;
        }
}

static void draw_temperature(void) {
    if (!digits[0]) return;
    int n = strlen(digits), m = strlen(digits_old);
    double p = smooth(roll);
    for (int i = 0; i < 4; i++) { // from the right
        char a = i < m ? digits_old[m - 1 - i] : 0, b = i < n ? digits[n - 1 - i] : 0;
        int left = 170 - i * 33;
        if (a == b || p >= 1) { if (b) glyph(b, left, 0); continue; }
        if (a) glyph(a, left, -p * 62);
        if (b) glyph(b, left, (1 - p) * 62);
    }
    for (int pass = 0; pass < 2; pass++)
        for (int y = -20; y <= 20; y++) for (int x = -20; x <= 20; x++) {
            double d = hypot(x, y);
            int o = pass ? 0 : 4;
            if (d < 19.3 && d > 8.6) level[46 + y + o][414 + x + o] = pass ? 3 : 0;
        }
}

// ---------- one frame ----------
static void chart(double t) {
    double lo = 1e9, hi = -1e9;
    for (int i = 0; i < 24; i++) { lo = PW_MIN(lo, hours[i].temp); hi = PW_MAX(hi, hours[i].temp); }
    for (int i = 0; i < 24; i++) {
        double tall = have_data ? 4 + 16 * (hours[i].temp - lo) / PW_MAX(hi - lo, 4) : 4;
        int x0 = round((CHART_X + i * CHART_STEP) * 2), h = round(2 * tall * smooth((fabs(i - t) - .55) / 1.3));
        Mood m = mood(i);
        for (int y = CHART_Y * 2 - h; y < CHART_Y * 2; y++) for (int x = x0; x < x0 + 10; x++) {
            if (h > 4 && y == CHART_Y * 2 - h && (x == x0 || x == x0 + 9)) continue;
            if (!(m.rain || m.snow) || ((x / 2 + y / 2) & 1)) level[y][x] = i < t ? 2 : 1; // wet hours are dotted
        }
    }
    int cur_h = PW_CLAMP((int)round(t), 0, 23), cx = round((CHART_X + 2.5 + t * CHART_STEP) * 2), cy = (CHART_Y - 14) * 2 + 1;
    Mood m = mood(cur_h);
    for (int j = -24; j <= 20; j++) for (int i = -24; i <= 24; i++) {
        double x = i / 2.0, y = j / 2.0, d = hypot(x, y);
        bool on;
        if (m.snow) { // six arms with barbs
            double a = atan2(y, x), arm = PW_PI / 3, k = a - arm * round(a / arm), u = d * cos(k), v = fabs(d * sin(k));
            on = u < 9.5 && (v < .6 || (u > 4 && fabs(u - 5.2 - v) < .55 && v < 2.8) || (u > 7 && fabs(u - 7.4 - v) < .5 && v < 1.6));
        } else if (m.storm) on = (y > -11 && y < 1.6 && x > -5 - y * .45 && x < 2.6 - y * .45) || (y > -1.6 && y < 11 && x > .5 - (y + 1.5) * .55 && x < 7 - (y + 1.5) * .9); // bolt
        else if (m.rain) on = y > -1 ? hypot(x, y - 1) < 7.4 : fabs(x) < 7.4 * pow((y + 11.5) / 10.5, 1.15) && y > -11.5; // drop
        else if (m.fog > 0) { double k = y + 6 - .9 * sin(x * .55), row = round(k / 4); on = row >= 0 && row <= 3 && fabs(k - row * 4) < .95 && fabs(x + (fmod(row, 2) ? 1.5 : -1)) < 8.5 - (row == 0 || row == 3 ? 2.5 : 0); }
        else if (m.cover >= 1) on = y <= 5 && (hypot(x + 5, y - 1) < 4.6 || hypot(x - 5, y - 1) < 4.6 || hypot(x, y + 2) < 6.2 || (y > 1 && fabs(x) < 5));
        else if (m.night) on = d < 8.6 && hypot(x - 4, y + 3) > 7.4; // crescent
        else on = d < 8.6;
        if (on && cx + i >= 0 && cx + i < FW) level[cy + j][cx + i] = 3;
    }
}

static void puff_clouds(double cover, double drift) {
    double last_cover = g_pw->last_cover, last_drift = g_pw->last_drift;
    if (cover == last_cover && fabs(drift - last_drift) < .04) return; // they creep: about a pixel every other second
    g_pw->last_cover = cover; g_pw->last_drift = drift;
    memset(g_pw->cloud, 0, sizeof g_pw->cloud);
    for (int i = 0; i < 9; i++) {
        double here = smooth((cover * 9 - i) * .8); // clouds grow in one by one as it gets cloudier
        if (here <= 0 || cover < .15) continue;
        double wide = (17 + hash(i, 1) * 15) * here, span = W + 90;
        double cx = fmod(hash(i * 7, 2) * 40 + i * 137 + drift * (6 + 5 * hash(i, 3)), span) - 45, base = 62 + (i * 5 % 9) * 4.6;
        for (int j = 0; j < 26; j++) { // round lumps on a flat floor: nine big ones, then small ones along the top
            bool big = j < 9;
            double at = big ? j / 4.0 - 1 : hash(i, j + 40) * 2 - 1, hill = 1 - at * at;
            double r = big ? PW_MAX(1.5, wide * (.13 + .2 * hill) * (.75 + hash(i, j + 10) * .5)) : wide * (.05 + .07 * hash(i, j + 70));
            double px = cx + at * wide, py = big ? base - r * (.35 + .3 * (1 - fabs(at))) : base - wide * (.12 + .38 * hill) * (.6 + .5 * hash(i, j + 90));
            for (int y = PW_MAX(0, (py - r) * 2); y <= PW_MIN(base * 2, SKY * 2 - 1); y++) for (int x = PW_MAX(0, (px - r) * 2); x <= PW_MIN(FW - 1, (px + r) * 2); x++) {
                double dx = x / 2.0 - px, dy = y / 2.0 - py;
                if (dx * dx + dy * dy < r * r) {
                    double lit = .62 - (dy + dx * .35) / r * .5 - (y / 2.0 - base + wide * .4) / wide * .5 + (noise((x / 2.0 - cx) / 2.2, y / 3.0) - .5) * .3;
                    g_pw->cloud[y][x] = PW_MAX(g_pw->cloud[y][x] * .8, PW_CLAMP(lit, .02, 1));
                }
            }
        }
        for (int k = 0; k < 4; k++) for (int x = PW_MAX(0, (cx - wide * 1.4) * 2); x <= PW_MIN(FW - 1, (cx + wide * 1.4) * 2); x++) // thin streaks underneath
            if (base * 2 - k < SKY * 2 && fabs(x / 2.0 - cx + (k % 2 - .5) * 5) < wide * (1.4 - k * .13)) g_pw->cloud[(int)(base * 2) - k][x] = PW_MAX(g_pw->cloud[(int)(base * 2) - k][x], .35);
    }
}

// the lid of cloud for STORM and GRAY, computed on a coarse grid and interpolated
static void build_lid(double drift) {
    for (unsigned int y = 0; y < PW_ARRAY_LEN(lid); y++) for (unsigned int x = 0; x < PW_ARRAY_LEN(lid[0]); x++)
        lid[y][x] = fbm(x * LID / 92.0 + drift * .05, y * LID / 26.0) * 1.15 - .3 + .45 * y * LID / (SKY * 2.0);
}
static double lid_at(int x, int y) {
    int i = x / LID, j = y / LID;
    double fx = (x % LID) / (double)LID, fy = (y % LID) / (double)LID;
    return mix(mix(lid[j][i], lid[j][i + 1], fx), mix(lid[j + 1][i], lid[j + 1][i + 1], fx), fy);
}

// Fog banks on the same coarse grid, over the whole picture.
static void build_mist(double clock) {
    for (unsigned int y = 0; y < PW_ARRAY_LEN(mist); y++) for (unsigned int x = 0; x < PW_ARRAY_LEN(mist[0]); x++) {
        double uy = y * LID / 2.0, low = exp(-pow((uy - (conf.scene == CASTLE ? 146 : 134)) / 34, 2)), high = .3 + .2 * smooth((uy - 40) / 60);
        double bank = fbm(x * LID / 110.0 + clock * .045, uy / 15 + 3) * .65 + noise(x * LID / 46.0 - clock * .03, uy / 7 + 40) * .35;
        mist[y][x] = PW_CLAMP((bank - .3) * 2.1, 0, 1) * PW_MAX(low, high) + low * .22;
    }
}
static double mist_at(int x, int y) {
    int i = x / LID, j = y / LID;
    double fx = (x % LID) / (double)LID, fy = (y % LID) / (double)LID;
    return mix(mix(mist[j][i], mist[j][i + 1], fx), mix(mist[j + 1][i], mist[j + 1][i + 1], fx), fy);
}

// Everything about the hour on screen, shared by the still and the moving part of a frame.
/* cur state lives in struct pw_engine */

static void look_at(double t) {
    int h0 = PW_CLAMP((int)floor(t), 0, 23), h1 = PW_MIN(h0 + 1, 23);
    Mood a = mood(h0), b = mood(h1);
    g_pw->cur.f = t - h0;
    g_pw->cur.s[0] = scene(h0); g_pw->cur.s[1] = scene(h1);
    g_pw->cur.dim[0] = dimmed(h0); g_pw->cur.dim[1] = dimmed(h1);
    for (unsigned int i = 0; i < sizeof a / sizeof(double); i++) ((double *)&g_pw->cur.m)[i] = mix(((double *)&a)[i], ((double *)&b)[i], g_pw->cur.f);
    double k = PW_CLAMP((t - sunrise) / PW_MAX(sunset - sunrise, 1), -.15, 1.15);
    g_pw->cur.sx = 28 + 92 * sin(k * PW_PI / 2); g_pw->cur.sy = conf.scene == CASTLE ? 101 - 66 * sin(k * PW_PI) : 119 - 84 * sin(k * PW_PI);
    if (conf.scene == RIVENDALE) { g_pw->cur.sx = 126 + 20 * k - 46 * sin(k * PW_PI); g_pw->cur.sy = 97 - 61 * sin(k * PW_PI); } // rises and sets in the gap between the mountains
    if (conf.scene == FRISCO) { g_pw->cur.sx = 98 + 14 * k - 24 * sin(k * PW_PI); g_pw->cur.sy = 97 - 57 * sin(k * PW_PI); } // between the towers of the bridge
    if (conf.scene == PARIS) { g_pw->cur.sx = 76 + 78 * k - 36 * sin(k * PW_PI); g_pw->cur.sy = 104 - 64 * sin(k * PW_PI); } // up on one side of the tower, down on the other
    if (conf.scene == DANANG) { g_pw->cur.sx = 128 + 6 * k - 22 * sin(k * PW_PI); g_pw->cur.sy = 88 - 49 * sin(k * PW_PI); } // out of the sea and back into it
    if (conf.scene == FUJI) { g_pw->cur.sx = 66 + 94 * k - 22 * sin(k * PW_PI); g_pw->cur.sy = 101 - 63 * sin(k * PW_PI); }
    double dark = PW_MAX(24 - (sunset - sunrise), 1), mk = PW_CLAMP((t > sunset ? t - sunset : t + 24 - sunset) / dark, 0, 1);
    g_pw->cur.mx = 30 + mk * 90; g_pw->cur.my = 74 - 24 * sin(mk * PW_PI);
    if (conf.scene == RIVENDALE) { g_pw->cur.mx += 32; g_pw->cur.my -= 14; } // clear of the peaks
    if (conf.scene == FUJI) g_pw->cur.mx += 14;
    if (conf.scene == FRISCO) g_pw->cur.mx = 16 + mk * 66;
    if (conf.scene == DANANG) { g_pw->cur.mx = 60 + mk * 58; g_pw->cur.my = 58 - 8 * sin(mk * PW_PI); }
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) { grain4[y][x] = bayer(x, y); g_pw->cur.pick[y][x] = g_pw->cur.f > 0 && bayer(x + 1, y + 2) < g_pw->cur.f; }
}
static bool lamp(int x, int y) { return mat[y][x] == WINDOW && tone[y][x] < .6; }

static uint32_t fogged(uint32_t p, int x, int y, double grain) {
    if (g_pw->cur.m.fog <= 0) return p;
    double a = floor(PW_MIN(mist_at(x, y), 1) * g_pw->cur.m.fog * 10 + grain) / 10 * .9;
    return a > 0 ? blend(p, 0xd3d9d4, PW_MIN(a, .88)) : p;
}

// Light around the sun or moon: a soft rim and a wide bloom that also washes over the land.
static void build_shine(void) {
    double (*was)[5] = g_pw->shine_was;
    for (int i = 0; i < 2; i++) {
        int s = g_pw->cur.s[i];
        bool moon = s == NIGHT;
        double cx = moon ? g_pw->cur.mx : g_pw->cur.sx, cy = moon ? g_pw->cur.my : g_pw->cur.sy, power = s == FOG ? g_pw->cur.m.night < .5 ? .75 : 0 : s >= STORM || g_pw->cur.m.cover > .9 ? 0 : 1 - g_pw->cur.m.cover * .35;
        double is[5] = { s + 1, cx, cy, floor(power * 50), conf.scene + 1 };
        shine_color[i] = moon ? 0xa9c8ee : s == DUSK ? 0xffc868 : s == GOLDEN ? 0xffe29a : s == DAWN ? 0xffe6c4 : s == FOG ? 0xfff4dc : 0xfff6dc;
        if (!memcmp(is, was[i], sizeof is)) continue;
        memcpy(was[i], is, sizeof is);
        if (power <= 0) { memset(shine[i], 0, sizeof shine[i]); continue; }
        double disc = moon ? 11 : s == FOG ? 13 : 14, low = s == DUSK || s == DAWN ? 1 : s == GOLDEN || s == MORNING ? .75 : .5; // a low sun spreads further
        float fall[1200]; // by distance from the rim, in quarter units
        for (int k = 0; k < 1200; k++) {
            double d = k / 4.0;
            fall[k] = power * (moon ? .2 * exp(-d / 5) + .16 * exp(-d / 26) : s == FOG ? .2 * exp(-d / 20) : .2 * exp(-d / 7) + (.12 + .16 * low) * exp(-d / (22 + 20 * low)));
        }
        for (int y = 0; y < FS; y++) for (int x = 0; x < FW; x++) {
            float dx = x / 2.0f - cx, dy = y / 2.0f - cy, d = sqrtf(dx * dx + dy * dy) - disc;
            int what = mat[y][x];
            float v = d < 0 ? what == AIR && s != FOG ? 0 : fall[0] : fall[PW_MIN((int)(d * 4), 1199)];
            shine[i][y][x] = 255 * v * (what == AIR ? 1 : what == FRONT ? .25f : .62f);
        }
    }
}
static inline uint32_t glow(uint32_t p, int x, int y, int i, double grain) { // light on top of a finished pixel
    int sun = (shine[i][y][x] + (int)(grain * 8)) >> 3, lamp = (halo[g_pw->cur.dim[i] ? SCENES : g_pw->cur.s[i]][y][x] + (int)(grain * 8)) >> 3;
    if (sun) p = blend(p, shine_color[i], sun / 32.0);
    if (lamp) p = blend(p, 0xffc25e, lamp / 32.0);
    return p;
}

static uint32_t sky_pixel(int s, int x, int y, double grain, uint32_t row) {
    const Colors *c = &colors[s];
    double ux = x / 2.0, uy = y / 2.0;
    uint32_t p = row;
    if (s >= STORM) { // a lid of cloud, lighter toward the horizon
        double u = 14 * PW_CLAMP(lid_at(x, y), 0, .999);
        int n = PW_MIN(14, (int)(u + grain));
        p = n & 1 ? blend(c->sky[n / 2], c->sky[PW_MIN(7, n / 2 + 1)], .5) : c->sky[n / 2];
        if (s == FOG && hypot(ux - g_pw->cur.sx, uy - g_pw->cur.sy) < 13 && g_pw->cur.m.night < .5) p = blend(p, 0xfff6e0, .55); // a pale disc
        return p;
    }
    bool covered = g_pw->cur.m.cover > .9; // no sun or moon
    if (s == NIGHT && !covered) {
        double dx = ux - g_pw->cur.mx, dy = uy - g_pw->cur.my, d = fabs(dx) < 40 && fabs(dy) < 40 ? hypot(dx, dy) : 99;
        if (d < 11) { // seas, craters, a shaded rim
            double sea = fbm(dx / 6 + 20, dy / 6 + 7), v = 1 - smooth((sea - .5) * 9) * .3 - PW_MAX(0, (dx + dy) / 11 - .55) * .5;
            if (fabs(hypot(dx + 3, dy - 5) - 1.6) < .4 || fabs(hypot(dx - 5, dy - 2) - 1.3) < .4) v -= .12;
            p = blend(0x8d96a0, c->ink[3], floor(PW_CLAMP(v, 0, 1) * 6 + grain) / 7);
        } else if (d > 17 && y < 210 && g_pw->cloud[y][x] <= 0) bare[y][x] = 1;
    } else if (s != NIGHT && !covered) {
        double dx = ux - g_pw->cur.sx, dy = uy - g_pw->cur.sy, d = fabs(dx) < 60 && fabs(dy) < 60 ? hypot(dx, dy) : 99;
        if (d < 14) p = c->ink[3];
    }
    if (y < SKY * 2 && g_pw->cloud[y][x] > 0) p = blend(c->cloud[0], c->cloud[1], PW_CLAMP((int)(g_pw->cloud[y][x] * 4 + grain * .9), 0, 4) / 4.0);
    return p;
}

// Everything except the lake, stars, birds and whatever falls. Redrawn only when the hour, digits or clouds change.
static void render_still(double t, double clock) {
    const Mood *m = &g_pw->cur.m;
    puff_clouds(PW_MIN(m->cover, .75), clock * .06 + t * 2.2);
    if (g_pw->cur.s[0] >= STORM || g_pw->cur.s[1] >= STORM) build_lid(clock * (.5 + m->storm * .9) + t * 2.2);
    if (m->fog > 0) build_mist(clock + t * 9);
    build_shine();
    memset(level, NONE, sizeof level);
    memset(bare, 0, sizeof bare);
    draw_temperature();
    chart(t);
    for (int y = 0; y < FH; y++) {
        uint32_t rows[2][4]; // the plain sky gradient of this row for each dither step
        for (int i = 0; i < 2; i++) for (int g = 0; g < 4; g++) {
            const uint32_t *sky = colors[g_pw->cur.s[i]].sky;
            int n = PW_MIN(14, (int)(y / 16.0 + grain4[y & 3][g]));
            rows[i][g] = n & 1 ? blend(sky[n / 2], sky[PW_MIN(7, n / 2 + 1)], .5) : sky[n / 2];
        }
        for (int x = 0; x < FW; x++) {
            int i = g_pw->cur.pick[y & 3][x & 3], s = g_pw->cur.s[i], over = level[y][x];
            double grain = grain4[y & 3][x & 3];
            uint32_t p;
            if (over != NONE) p = colors[s].ink[over];
            else if (y >= FS || mat[y][x] == FRONT) p = g_pw->cur.dim[i] ? dim(colors[s].ink[0]) : colors[s].ink[0];
            else if (mat[y][x] == LAKE || mat[y][x] == FALL) p = 0; // comes with the moving part
            else {
                bool lit = g_pw->cur.dim[i] && lamp(x, y);
                p = lit ? 0xffcf6a : mat[y][x] == AIR ? sky_pixel(s, x, y, grain, rows[i][x & 3]) : art[s][y][x];
                p = fogged(p, x, y, grain);
                if (g_pw->cur.dim[i] && mat[y][x] == IRON) p = fogged(art[NIGHT][y][x], x, y, grain); // floodlit in any weather
                else if (g_pw->cur.dim[i] && !lit) p = dim(p);
                else if (lit && m->fog > .5) p = blend(p, 0x59646f, .25);
                if (!lit) p = glow(p, x, y, i, grain);
            }
            g_pw->base[y * FW + x] = 0xff000000 | p;
        }
    }
}

static void noise_row(float *out, int from, int to, double x0, double step, double y) { // noise(x0 + i * step, y) for part of a row
    int iy = floor(y);
    double fy = smooth(y - iy);
    for (int i = from; i < to;) {
        double u = x0 + i * step;
        int ix = floor(u), end = PW_MIN(to, i + (int)ceil((ix + 1 - u) / step));
        float a = mix(hash(ix, iy), hash(ix, iy + 1), fy), b = mix(hash(ix + 1, iy), hash(ix + 1, iy + 1), fy) - a, f = u - ix, by = step;
        if (end <= i) end = i + 1;
        for (int k = 0; k < end - i; k++) { float v = f + k * by; out[i + k] = a + b * (v * v * (3 - 2 * v)); }
        i = end;
    }
}

// The open sea: swell rolling in, surf around the rocks, breakers, and a thin sheet of water running up the sand.
static void render_sea(uint32_t *out, double clock) {
    const Mood *m = &g_pw->cur.m;
    float push[FW], swell[FW], glit[FW], fine[FW], wash[FW], line[4][FW], thick[4], first[4], last[4];
    bool shiny = m->cover < .9 && (g_pw->cur.s[0] < STORM || g_pw->cur.s[1] < STORM);
    double wild = m->storm + m->rain * .35, up = .5 + .5 * sin(clock * .55);
    float *sand = g_pw->sea_sand;
    if (g_pw->sea_made != drawn) { g_pw->sea_made = drawn; for (int x = 0; x < FW; x++) sand[x] = beach(x / 2.0); }
    noise_row(push, 0, FW, clock * .1, 1 / 30.0, clock * .12);
    for (int x = 0; x < FW; x++) wash[x] = sand[x] + (push[x] - .35f) * 5 + up * 3.2 + wild * 1.5;
    for (int i = 0; i < 4; i++) { // breakers form out there, grow, and run onto the beach
        double at = clock * .055 + i / 4.0, p = at - floor(at);
        noise_row(push, 0, FW, i * 31 + floor(at) * 17, 1 / 70.0, 5);
        thick[i] = (.4 + p * 1.7) * smooth(p * 5) * (1 + wild * .5);
        first[i] = 999; last[i] = 0;
        for (int x = 0; x < FW; x++) line[i][x] = 140 + (sand[x] - 140) * (p * .75 + p * p * .25) + (push[x] - .5f) * (2 + 3.5 * p);
        for (int x = 0; x < FW; x++) { first[i] = PW_MIN(first[i], line[i][x]); last[i] = PW_MAX(last[i], line[i][x]); }
        first[i] -= thick[i] * 3.2f; last[i] += 1.1f; // rows it can touch
    }
    uint32_t foams[2], films[2];
    for (int i = 0; i < 2; i++) {
        bool night = g_pw->cur.s[i] == NIGHT;
        foams[i] = blend(paints[g_pw->cur.s[i]].lake[1], night ? 0x9db4d0 : 0xffffff, night ? .55 : .72);
        films[i] = night ? 0x9db4d0 : 0xffffff;
    }
    float ebb[FW], reach_x = g_pw->cur.s[0] == NIGHT ? g_pw->cur.mx : g_pw->cur.sx, reach_y = g_pw->cur.s[1] == NIGHT ? g_pw->cur.mx : g_pw->cur.sx;
    for (int x = 0; x < FW; x++) ebb[x] = .1f * sinf(clock * .9 + x * .02);
    for (int y = SEA * 2; y < FS; y++) {
        double uy = y / 2.0, d = uy - SEA, far = 90 / (d + 7);
        float reach = 5 + d * .75f;
        int g0 = 0, g1 = FW, near[4], n = 0; // where the light glitters; which breakers are here
        if (shiny) { g0 = PW_CLAMP((PW_MIN(reach_x, reach_y) - reach * 2.4f) * 2 - 2, 0, FW); g1 = PW_CLAMP((PW_MAX(reach_x, reach_y) + reach * 2.4f) * 2 + 3, g0, FW); }
        for (int k = 0; k < 4; k++) if (uy >= first[k] && uy <= last[k]) near[n++] = k;
        touched[y] = true;
        noise_row(swell, 0, FW, clock * .12, 1 / (9 + d * 2.2), far * 3.2 + clock * (.55 + wild * .5));
        noise_row(push, 0, FW, -clock * .2, 1 / (7 + d * .5), uy / 1.2 - clock * .6);
        if (shiny) { noise_row(glit, g0, g1, -clock * .25, 1 / 14.0, uy / .8 + clock * .5); noise_row(fine, g0, g1, 0, .2, uy / .6 - clock * .6); }
        for (int x = 0; x < FW; x++) {
            int what = mat[y][x], i = g_pw->cur.pick[y & 3][x & 3], s = g_pw->cur.s[i];
            float grain = grain4[y & 3][x & 3];
            const Paints *paint = &paints[s];
            uint32_t p;
            if (what == LAKE) {
                int from = x + (int)((push[x] - .5f) * (2 + d * .16f) + 64.5f) - 64;
                from = PW_CLAMP(from, 0, FW - 1);
                p = art[s][y][mat[y][from] == LAKE ? from : x];
                float crest = (swell[x] - .56f) * 5 + (push[x] - .5f) * 1.2f; // faces catch the sky, backs are dark
                if (crest > grain) p = blend(p, paint->lake[1], .5); else if (crest < grain - 2.6f) p = blend(p, paint->lake[0], .55);
                if (shiny && s < STORM && x >= g0 && x < g1) { // sun or moon on the water
                    float away = (x / 2.0f - (i ? reach_y : reach_x)) / reach;
                    if (fabsf(away) < 2.4f) {
                        float shv = expf(-away * away) * 1.02f - (glit[x] * .65f + fine[x] * .35f) * .98f;
                        if (shv > .42f) p = paint->glint; else if (shv > .28f) p = blend(p, paint->glint, .6); else if (shv > .13f) p = blend(p, paint->glint, .28);
                    }
                }
                uint32_t foam = foams[i];
                if (surf[y][x] && (push[x] + swell[x]) * .5f + wild * .1f > .4f + surf[y][x] * .035f - ebb[x]) p = blend(p, foam, .85);
                if (wild > .2 && d > 3 && swell[x] > .8f - wild * .06f && push[x] > .55f) p = blend(p, foam, .6); // whitecaps
                for (int q = 0; q < n; q++) {
                    int k = near[q];
                    float over = line[k][x] - uy; // positive behind the breaking edge
                    if (over >= 0 && over < thick[k]) { if (push[x] * .6f + swell[x] * .4f > .34f) p = foam; }
                    else if (over >= 0 && over < thick[k] * 3.2f) { if (push[x] > .52f + over * .03f) p = blend(p, foam, .5); }
                    else if (over < 0 && over > -1.1f && thick[k] > 1) p = blend(p, paint->lake[0], .5); // shadow under the lip
                }
            } else if (what == SAND && uy < wash[x]) {
                float over = wash[x] - uy;
                p = over < .8f ? blend(art[s][y][x], films[i], .7) : blend(art[s][y][x], paint->lake[1], over < 1.5f || push[x] > .62f ? .7 : .45);
            } else continue;
            if (m->fog > 0) p = fogged(p, x, y, grain);
            out[y * FW + x] = 0xff000000 | glow(g_pw->cur.dim[i] ? dim(p) : p, x, y, i, grain4[y & 3][x & 3]);
        }
    }
}

// one pixel of something in the air, see-through by `a`; never over the digits
static void fleck(int x, int y, uint32_t c, double a) {
    if (x < 0 || x >= FW || y < 0 || y >= FS || level[y][x] != NONE || mat[y][x] == FRONT) return;
    touched[y] = true;
    canvas[y * FW + x] = 0xff000000 | blend(canvas[y * FW + x], c, a);
}

// Falling water: bright strands that slide down, each at its own pace, and spray where they land.
static void render_falls(uint32_t *out, double clock) {
    short (*span)[2] = g_pw->falls_span;
    if (g_pw->falls_made != drawn) for (int y = 0; y < FS; y++) {
        g_pw->falls_made = drawn; span[y][0] = FW; span[y][1] = 0;
        for (int x = 0; x < FW; x++) if (mat[y][x] == FALL) { span[y][0] = PW_MIN(span[y][0], x); span[y][1] = x + 1; }
    }
    double pour = clock * (5 + g_pw->cur.m.rain * 2);
    for (int y = 0; y < FS; y++) {
        if (span[y][0] >= span[y][1]) continue;
        touched[y] = true;
        float strand[FW], clump[FW];
        noise_row(strand, span[y][0], span[y][1], 0, 1 / 2.3, y / 26.0 - pour * .5);
        noise_row(clump, span[y][0], span[y][1], 40, 1 / 6.0, y / 11.0 - pour * .8);
        for (int x = span[y][0]; x < span[y][1]; x++) if (mat[y][x] == FALL) {
            int i = g_pw->cur.pick[y & 3][x & 3], s = g_pw->cur.s[i];
            float grain = grain4[y & 3][x & 3], v = tone[y][x] + (strand[x] - .5f) * .95f + (clump[x] - .5f) * .55f;
            v = PW_CLAMP((int)(v * 6 + grain * .8f) / 6.0f, 0, 1);
            const Paints *p = &paints[s];
            uint32_t low = blend(p->lake[0], p->lake[1], .55), mid = blend(p->lake[1], foam_color(s), .3), high = blend(p->lake[1], foam_color(s), .85);
            uint32_t c = fogged(v < .5f ? blend(low, mid, v * 2) : blend(mid, high, v * 2 - 1), x, y, grain);
            out[y * FW + x] = 0xff000000 | glow(g_pw->cur.dim[i] ? dim(c) : c, x, y, i, grain);
        }
    }
}
static void render_spray(double clock) { // drawn last, over water and rock
    for (unsigned int k = 0; k < PW_ARRAY_LEN(landings); k++) {
        const double *at = landings[k];
        for (int i = 0; i < at[2] * 5; i++) {
            double p = hash(i, k + 500) + clock * (.35 + hash(i, k + 510) * .3), q = fmod(p, 1);
            double x = at[0] + (hash(i, (int)p + k * 31) - .5) * at[2] * 2.3, y = at[1] + 1.5 - q * (2 + hash(i, k + 520) * 5) + (hash(i, 530) - .5) * 2, r = 1 + 2.4 * q;
            uint32_t c = foam_color(g_pw->cur.s[0]);
            if (g_pw->cur.dim[0]) c = dim(c);
            for (int v = -r; v <= r; v++) for (int u = -r; u <= r; u++) if (hypot(u, v) <= r && (1 - q) > bayer(x * 2 + u, y * 2 + v)) fleck(x * 2 + u, y * 2 + v, c, .5);
        }
    }
}

static void render_lake(uint32_t *out, double clock) {
    short (*lake)[2] = g_pw->lake_span; // where each row has water
    if (g_pw->lake_made != drawn) for (int y = 0; y < FS; y++) {
        g_pw->lake_made = drawn; lake[y][0] = FW; lake[y][1] = 0; for (int x = 0; x < FW; x++) if (mat[y][x] == LAKE) { lake[y][0] = PW_MIN(lake[y][0], x); lake[y][1] = x + 1; }
    }
    const Mood *m = &g_pw->cur.m;
    float push[FW], glit[FW], fine[FW];
    bool shiny = m->cover < .9 && (g_pw->cur.s[0] < STORM || g_pw->cur.s[1] < STORM), foamy = m->storm > .3;
    if (conf.scene == COAST) { render_sea(out, clock); return; }
    for (int y = horizon * 2; y < FS; y++) {
        int x0 = lake[y][0], x1 = lake[y][1];
        if (x0 >= x1) continue;
        touched[y] = true;
        float uy = y / 2.0, depth = uy - shore, amp = 2 * PW_MAX(3 + depth * .24 + m->storm * 4, 1), narrow = 1 / (7 + depth * .7);
        int g0 = FW, g1 = 0; // where sun or moon can glitter
        if (shiny && depth >= 0) for (int i = 0; i < 2; i++) if (g_pw->cur.s[i] < STORM) {
            double mid = 2 * (g_pw->cur.s[i] == NIGHT ? g_pw->cur.mx : g_pw->cur.sx), reach = 5.2 / narrow;
            g0 = PW_MIN(g0, mid - reach - 1); g1 = PW_MAX(g1, mid + reach + 2);
        }
        g0 = PW_MAX(g0, x0); g1 = PW_MIN(g1, x1);
        noise_row(push, x0, x1, clock * .25, 1 / 24.0, y / 2.0 / 1.3 - clock * (.5 + m->storm * .5));
        if (g0 < g1) { noise_row(glit, g0, g1, -clock * .25, 1 / 14.0, y / 2.0 / .8 + clock * .5); noise_row(fine, g0, g1, 0, .2, y / 2.0 / .6 - clock * .6); }
        for (int x = x0; x < x1; x++) if (mat[y][x] == LAKE) {
            int i = g_pw->cur.pick[y & 3][x & 3], s = g_pw->cur.s[i], from = x + (int)((push[x] - .5f) * amp + 64.5f) - 64;
            from = PW_CLAMP(from, 0, FW - 1);
            uint32_t p = art[s][y][mat[y][from] == LAKE ? from : x];
            if (x >= g0 && x < g1 && s < STORM) { // sun or moon on the water
                float away = (x / 2.0f - (float)(s == NIGHT ? g_pw->cur.mx : g_pw->cur.sx)) * narrow;
                if (fabsf(away) < 2.6f) {
                    float shv = expf(-away * away) * 1.08f - (glit[x] * .65f + fine[x] * .35f) * .98f;
                    if (shv > .42f) p = paints[s].glint; else if (shv > .28f) p = blend(p, paints[s].glint, .6); else if (shv > .13f) p = blend(p, paints[s].glint, .28);
                }
            }
            if (foamy && push[x] > .8f && depth > 0) p = blend(p, 0xc4d2d6, m->storm * .5); // whitecaps
            if (m->fog > 0) p = fogged(p, x, y, grain4[y & 3][x & 3]);
            out[y * FW + x] = 0xff000000 | glow(g_pw->cur.dim[i] ? dim(p) : p, x, y, i, grain4[y & 3][x & 3]);
        }
    }
}

static void render_petals(double clock) { // blown off the trees, only low over the lake
    double wet = PW_MAX(g_pw->cur.m.rain, g_pw->cur.m.snow);
    for (int i = 0; i < 16 * (1 - wet); i++) {
        double p = hash(i, 601) + clock * (.045 + hash(i, 602) * .04), q = fmod(p, 1);
        int x = (hash(i, (int)p + 603) * 150 - 20 + q * 80 + sin(clock * 1.3 + i) * 3) * 2, y = (118 + q * 62 + sin(clock * 1.9 + i * 2) * 1.5) * 2;
        uint32_t c = blooms[g_pw->cur.s[0]][2];
        if (g_pw->cur.dim[0]) c = dim(c);
        fleck(x, y, c, .9); fleck(x + 1, y, c, .7); if (sin(clock * 3 + i) > 0) fleck(x, y + 1, c, .6);
    }
}

// A tour boat crosses now and then; the near quay hides it at the end of its trip.
static void render_boat(double clock) {
    if (g_pw->cur.m.storm > .3 || g_pw->cur.m.fog > .5) return;
    int s = g_pw->cur.s[0], left = (232 - fmod(clock * 2.6 + 40, 330)) * 2, top = 313 + (int)round(sin(clock * 1.1) * .8);
    bool dark = s == NIGHT || g_pw->cur.dim[0];
    for (int v = 0; v < 30; v++) for (int u = 0; u < 84; u++) {
        uint32_t c;
        if (v < 2) { if (u < 14 || u > 70) continue; c = paints[s].stone[2]; } // roof
        else if (v < 12) {
            if (u < 11 || u > 73) continue;
            c = u % 7 < 2 || v < 3 ? paints[s].stone[2] : dark ? 0xffcf6a : paints[s].roof[0];
        } else if (v < 21) {
            if (u < (v - 12) * .9 || u > 83 - (v - 12) * .5) continue;
            c = v < 14 ? 0xffffff : v < 17 ? paints[s].stone[2] : v < 19 ? reds[s][1] : reds[s][0];
            if (v < 14) c = blend(paints[s].stone[2], foam_color(s), .7);
        } else { // reflection and wake
            if (u < 8 || u > 78 || hash(u / 4 + (int)(clock * 3), v) < .35) continue;
            c = v < 23 ? foam_color(s) : dark ? 0xffcf6a : paints[s].stone[1];
            if (water(left + u, top + v)) fleck(left + u, top + v, g_pw->cur.dim[0] && v < 23 ? dim(c) : c, v < 23 ? .6 : .3);
            continue;
        }
        if (g_pw->cur.dim[0] && c != 0xffcf6a) c = dim(c);
        if (water(left + u, top + v)) fleck(left + u, top + v, fogged(c, left + u, top + v, .5), 1);
    }
}
static void render_sails(double clock) { // two sailing boats that take their time
    if (g_pw->cur.m.storm > .3 || g_pw->cur.m.fog > .5) return;
    int s = g_pw->cur.s[0];
    for (int i = 0; i < 2; i++) {
        int tall = i ? 15 : 22, x0 = (fmod(clock * (i ? .35 : .5) + (i ? 60 : 24), 130) + 74) * 2, foot = (i ? 256 : 268) + (int)round(sin(clock * .9 + i * 2) * .7);
        uint32_t sail = blend(paints[s].stone[2], foam_color(s), .75), hull = paints[s].stone[0];
        if (g_pw->cur.dim[0]) { sail = dim(sail); hull = dim(hull); }
        for (int v = 0; v < tall; v++) for (int u = -tall / 2; u <= tall / 2; u++) {
            double k = v / (double)tall;
            if (u == 0 || (u < 0 ? -u < k * tall * .4 && k > .2 : u < k * tall * .45)) { if (water(x0 + u, foot - tall + v)) fleck(x0 + u, foot - tall + v, u == 0 ? hull : u > 0 ? blend(sail, hull, .22) : sail, 1); }
        }
        for (int v = 0; v < 3; v++) for (int u = -tall / 2 + v; u <= tall / 2 - v; u++) if (water(x0 + u, foot + v)) fleck(x0 + u, foot + v, v < 1 ? sail : hull, 1);
        for (int v = 3; v < 11; v++) for (int u = -3; u <= 3; u++) if (hash(u + (int)(clock * 2), v) > .55 && water(x0 + u, foot + v)) fleck(x0 + u, foot + v, sail, .35);
    }
}
static void render_lights(double clock) { // lamps on the bridge, sparkle on the tower
    double on = g_pw->cur.s[0] == NIGHT || g_pw->cur.dim[0] ? 1 : PW_MAX(g_pw->cur.m.storm, g_pw->cur.m.fog) * .6;
    if (on <= 0) return;
    if (conf.scene == FRISCO) { // lamps along the bridge
        for (double x = 3; x < 160; x += 5) { int px = x * 2, py = deck_y(x) * 2 - 2; if (mat[py][px] != STONE) { fleck(px, py, 0xffdc8c, on); fleck(px + 1, py, 0xffdc8c, on * .5); fleck(px, py - 1, 0xffdc8c, on * .4); } }
        return;
    }
    if (conf.scene == DANANG) { // lanterns on the far railing
        for (double x = 30; x < W; x += 12) { int px = x * 2, py = LINE(far_rail, x) * 2; if (mat[py][px] != IRON) continue; for (int j = 0; j < 2; j++) { fleck(px + j, py - 1, 0xfff0c0, on); fleck(px + j, py - 2, 0xffdc8c, on * .8); } fleck(px - 1, py - 1, 0xffc25e, on * .5); fleck(px + 2, py - 1, 0xffc25e, on * .5); }
        return;
    }
    if (on < 1) return;
    for (int i = 0; i < 34; i++) {
        int beat = clock * 2.5 + hash(i, 701) * 9, y = 62 + hash(i, beat + 702) * 200, x = 230 + (hash(i, beat + 703) - .5) * 2 * iron_width(y / 2.0) * 2;
        if (mat[y][x] == IRON) { fleck(x, y, 0xffffff, 1); fleck(x + 1, y, 0xfff4cc, .5); fleck(x - 1, y, 0xfff4cc, .5); }
    }
}

static void render(uint32_t *out, double t, double clock, uint8_t *fresh) { // `out` still holds the last picture; marks the rows that are new
    char *key = g_pw->render_key;
    short *skyline = g_pw->skyline;
    char want[128];
    look_at(t);
    const Mood *m = &g_pw->cur.m;
    double rate = m->fog > 0 || m->storm > 0 ? 3 : g_pw->cur.s[0] >= STORM || g_pw->cur.s[1] >= STORM ? 2.5 : m->cover >= .15 ? .8 : 0; // how often clouds visibly move
    snprintf(want, sizeof want, "%.4f %.3f %s %s %d %d", t, roll, digits, digits_old, forecast, (int)(clock * rate));
    memset(fresh, false, FH);
    if (strcmp(key, want)) { snprintf(key, sizeof g_pw->render_key, "%s", want); render_still(t, clock); memset(fresh, true, FH); }
    for (int y = 0; y < FS; y++) fresh[y] |= touched[y]; // rid of what moved there before
    memset(touched, false, sizeof touched);
    for (int y = 0; y < FH; y++) if (fresh[y]) memcpy(out + y * FW, g_pw->base + y * FW, FW * 4);
    canvas = out;
    render_lake(out, clock);
    if (conf.scene == RIVENDALE) { render_falls(out, clock); render_spray(clock); }
    if (conf.scene == FUJI) render_petals(clock);
    if (conf.scene == PARIS) { render_boat(clock); render_lights(clock); }
    if (conf.scene == DANANG) render_lights(clock);
    if (conf.scene == FRISCO) { render_sails(clock); render_lights(clock); }

    if (g_pw->cur.s[0] == NIGHT || g_pw->cur.s[1] == NIGHT) { // stars twinkle slowly, each in its own time
        if (!g_pw->star_count) for (int y = 0; y < 210; y++) for (int x = 0; x < FW; x++) {
            double v = hash(x, y);
            if (v > .9977 && g_pw->star_count < (int)PW_ARRAY_LEN(g_pw->stars)) { int k = g_pw->star_count++; g_pw->stars[k].x = x; g_pw->stars[k].y = y; g_pw->stars[k].size = hash(y, x); g_pw->stars[k].beat = v > .99985 ? 99 : v * 90000; }
        }
        for (int i = 0; i < g_pw->star_count; i++) {

            int x = g_pw->stars[i].x, y = g_pw->stars[i].y;
            if (!bare[y][x]) continue;
            bool big = g_pw->stars[i].beat == 99;
            fleck(x, y, 0xfbeec4, big ? 1 : g_pw->stars[i].size * (.6 + .4 * floor(3 * sin(clock * 1.2 + g_pw->stars[i].beat)) / 3));
            if (big) { fleck(x - 1, y, 0xfbeec4, .45); fleck(x + 1, y, 0xfbeec4, .45); fleck(x, y - 1, 0xfbeec4, .45); fleck(x, y + 1, 0xfbeec4, .45); }
        }
    }
    if (m->night < .5 && m->rain <= 0 && m->snow <= 0 && m->fog < .5) for (int i = 0; i < (m->cover >= 1 ? 3 : 5); i++) { // birds
        double beat = sin(clock * 5 + i * 2);
        int fly = (fmod(clock * 1.5 + 95 + i * 13 + hash(i, 3) * 6, W + 40) - 20) * 2, by = (50 + hash(i, 4) * 12) * 2, span = 5 + i % 3;
        for (int x = -span; x <= span; x++) {
            double u = abs(x) / (double)span;
            int y = by - (int)round(beat * 4 * u - 2.5 * u * u + (beat > 0 ? 1.5 * sin(u * PW_PI) : 0));
            for (int j = 0; j < (u < .5 ? 2 : 1); j++) if (open_sky(fly + x, y + j)) fleck(fly + x, y + j, colors[g_pw->cur.s[0]].ink[0], 1);
        }
    }

    double lamp_on = conf.scene != COAST ? 0 : g_pw->cur.s[0] == NIGHT || g_pw->cur.dim[0] ? 1 : PW_MAX(m->fog, m->storm) * .7;
    if (lamp_on > 0) { // the light turns: a beam to one side, a flash as it passes us, a beam to the other
        double turn = clock * .55, side = cos(turn), flash = pow(PW_MAX(0, sin(turn)), 24), len = 210 * fabs(side) * lamp_on;
        for (int j = 0; j < len; j++) {
            int x = 393 + (side > 0 ? 1 : -1) * (j + 5);
            double wide = 1.5 + j * .055, a = .34 * lamp_on * (1 - j / len);
            for (int k = -wide; k <= wide; k++) if (open_sky(x, 173 + k) && a * (1.35 - abs(k) / wide) > bayer(x, 173 + k) * .42) fleck(x, 173 + k, 0xffeeb8, .3);
        }
        double r = 6 + 13 * flash;
        for (int j = -r; j <= r; j++) for (int i = -r; i <= r; i++) { double q = 1 - hypot(i, j) / r; if (q > 0 && q * (.55 + flash) > bayer(393 + i, 173 + j)) fleck(393 + i, 173 + j, 0xfff3c4, .35 + .5 * flash * q); }
    }

    int beat = (int)(clock * 5);
    if (m->storm > .6 && hash(beat, 77) > .965) { // lightning
        memset(touched, true, sizeof touched);
        for (int y = 0; y < FS; y++) for (int x = 0; x < FW; x++) if (level[y][x] == NONE) out[y * FW + x] = 0xff000000 | blend(out[y * FW + x], 0xd5e2f0, mat[y][x] == AIR ? .42 : mat[y][x] == FRONT ? 0 : .22);
        double x = 190 + hash(beat, 5) * 90, lean = 0;
        for (int y = 60; y < 236; y++) {
            if (y % 7 == 0) lean = (hash((int)x, y) - .5) * 3.4;
            x = PW_CLAMP(x + lean, 6, FW - 8);
            for (int j = -3; j < 6; j++) if (open_sky(x + j, y)) fleck(x + j, y, 0xffffff, j >= 0 && j < 3 ? 1 : .3);
            if (hash(y, (int)x) > .95) { // a fork
                double fx = x, side = hash((int)x, y) > .5 ? 1 : -1;
                for (int j = 0; j < 38; j++) { fx += side * (.5 + (hash(y, j / 4) - .3) * 1.6); if (open_sky(fx, y + j)) fleck(fx, y + j, 0xffffff, .9 - j * .015); }
            }
        }
    }
    if (m->rain > 0) {
        if (g_pw->sky_measured != drawn) for (int x = 0; x < FW; x++) { g_pw->sky_measured = drawn; int y = 0; while (y < FS - 1 && mat[y][x] == AIR) y++; skyline[x] = y; }
        double wind = .22 + m->rain * .12 + m->storm * .3, dimmer = g_pw->cur.dim[0] ? .6 : 1;
        for (int i = 0, n = 40 + m->rain * 420; i < n; i++) { // three depths: far rain is short, faint and slow
            int near = i % 8 == 0 ? 2 : i % 8 < 4 ? 1 : 0;
            double p = hash(i, 1) + clock * (.8 + near * .35 + hash(i, 2) * .3) * (.75 + m->rain * .4), q = fmod(p, 1);
            int len = (6 + near * 5 + i % 5) * (.55 + m->rain * .6), y = q * (FS + 30) - 30, x = hash(i, (int)p + 9) * (FW + FS * wind) - q * FS * wind;
            double a = (near == 2 ? .62 : near ? .4 : .24) * dimmer;
            for (int j = 0; j < len; j++) fleck(x - j * wind, y + j, 0xdfe9ec, a * (.45 + .55 * j / len));
        }
        for (int i = 0, n = m->rain * 90; i < n; i++) { // splashes along roofs and walls
            double p = hash(i, 12) + clock * 2.6;
            int x = 40 + hash(i, (int)p + 21) * (FW - 80), y = skyline[x], r = fmod(p, 1) * 3;
            if (mat[y][x] == FAR || mat[y][x] == HILL || mat[y][x] == LAKE || mat[y][x] == CLIFF || mat[y][x] == MEADOW || mat[y][x] == FALL || mat[y][x] == CAP || fmod(p, 1) > .7) continue;
            fleck(x - r, y - 1 - (r == 1), 0xe6eef0, .6 * dimmer); fleck(x + r, y - 1 - (r == 1), 0xe6eef0, .6 * dimmer);
        }
        for (int i = 0, n = conf.scene == DANANG ? 0 : 6 + m->rain * 44; i < n; i++) { // rings on the lake
            double p = hash(i, 6) + clock * .9, q = fmod(p, 1), r = 2 + q * 11;
            int cx = hash(i, (int)p + 50) * FW, cy = (conf.scene == COAST ? 262 : conf.scene == RIVENDALE ? 334 : conf.scene == FRISCO ? 236 : conf.scene == FUJI || conf.scene == PARIS ? 292 : 322) + hash(i, (int)p + 80) * (conf.scene == COAST ? 62 : conf.scene == RIVENDALE ? 26 : conf.scene == FUJI || conf.scene == PARIS ? 64 : 34);
            for (int j = 0; j < 44; j++) {
                int x = cx + r * cos(j * .1428), y = cy + r * .32 * sin(j * .1428);
                if (water(x, y)) fleck(x, y, 0xcfdde0, (1 - q) * .75 * dimmer);
            }
        }
    }
    for (int i = 0, n = m->snow * 520; i < n; i++) {
        int r = i % 11 == 0 ? 3 : i % 3 == 0 ? 2 : 1;
        double p = fmod(hash(i, 1) + clock * (.035 + r * .022 + hash(i, 2) * .02), 1);
        int x = hash(i, 9) * FW + sin(clock * .7 + i) * 5 * r - p * 40 * m->snow, y = p * FS;
        if (x < 0) x += FW;
        for (int v = 0; v < r; v++) for (int u = 0; u < r; u++) if (r < 3 || u == 1 || v == 1) fleck(x + u, y + v, 0xffffff, r == 1 ? .6 : r == 2 ? .85 : 1);
    }
    for (int y = 0; y < FS; y++) fresh[y] |= touched[y];
}

/* Undefine engine convenience macros for the Infiniland widget shell code */
#undef conf
#undef hours
#undef sunrise
#undef sunset
#undef utc_offset
#undef day
#undef have_data
#undef digits
#undef digits_old
#undef roll
#undef forecast
#undef horizon
#define PW_CONF_NAME "weather.conf"
#undef shore
#undef drawn
#undef colors
#undef paints
#undef leaves
#undef mat
#undef tone
#undef art
#undef surf
#undef halo
#undef bitmap
#undef level
#undef lid
#undef mist
#undef grain4
#undef bare
#undef shine
#undef shine_color
#undef touched
#undef canvas
#undef scene

/* ============================================================================
 * Minimal pure-C JSON helpers for Open-Meteo forecast & geocoding responses
 * ============================================================================ */

static const char *json_skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
	return p;
}

static const char *json_skip_string(const char *p, const char *end)
{
	if (p >= end || *p != '"') return p;
	p++;
	while (p < end) {
		if (*p == '\\') {
			p += (p + 1 < end) ? 2 : 1;
			continue;
		}
		if (*p == '"') return p + 1;
		p++;
	}
	return end;
}

static const char *json_skip_value(const char *p, const char *end)
{
	p = json_skip_ws(p, end);
	if (p >= end) return end;
	if (*p == '"') return json_skip_string(p, end);
	if (*p == '{' || *p == '[') {
		char open = *p, close = (open == '{') ? '}' : ']';
		int depth = 1;
		p++;
		while (p < end && depth > 0) {
			if (*p == '"') {
				p = json_skip_string(p, end);
				continue;
			}
			if (*p == open) depth++;
			else if (*p == close) depth--;
			p++;
		}
		return p;
	}
	while (p < end && *p != ',' && *p != '}' && *p != ']' &&
	       *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
		p++;
	}
	return p;
}

static void json_append_utf8(char *out, size_t sz, size_t *oi, uint32_t cp)
{
	if (cp < 0x80) {
		if (*oi + 1 < sz) out[(*oi)++] = (char)cp;
	} else if (cp < 0x800) {
		if (*oi + 2 < sz) {
			out[(*oi)++] = (char)(0xC0 | (cp >> 6));
			out[(*oi)++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp < 0x10000) {
		if (*oi + 3 < sz) {
			out[(*oi)++] = (char)(0xE0 | (cp >> 12));
			out[(*oi)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[(*oi)++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp <= 0x10FFFF) {
		if (*oi + 4 < sz) {
			out[(*oi)++] = (char)(0xF0 | (cp >> 18));
			out[(*oi)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
			out[(*oi)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[(*oi)++] = (char)(0x80 | (cp & 0x3F));
		}
	}
}

static bool json_parse_string(const char *p, const char *end, char *out, size_t sz)
{
	p = json_skip_ws(p, end);
	if (p >= end || *p != '"' || sz == 0) return false;
	p++;
	size_t oi = 0;
	while (p < end && *p != '"') {
		if (*p == '\\' && p + 1 < end) {
			p++;
			if (*p == '"' || *p == '\\' || *p == '/') {
				if (oi + 1 < sz) out[oi++] = *p;
			} else if (*p == 'n') {
				if (oi + 1 < sz) out[oi++] = ' ';
			} else if (*p == 'u' && p + 4 < end) {
				char hx[5] = { p[1], p[2], p[3], p[4], '\0' };
				char *he = NULL;
				unsigned long cp = strtoul(hx, &he, 16);
				if (he == hx + 4) {
					json_append_utf8(out, sz, &oi, (uint32_t)cp);
					p += 4;
				}
			}
			p++;
			continue;
		}
		if (oi + 1 < sz) out[oi++] = *p;
		p++;
	}
	out[oi] = '\0';
	return true;
}

static const char *json_find_key(const char *obj, const char *end, const char *key)
{
	const char *p = json_skip_ws(obj, end);
	if (p >= end || *p != '{') return NULL;
	p++;
	while (p < end) {
		p = json_skip_ws(p, end);
		if (p >= end || *p == '}') break;
		if (*p == ',') { p++; continue; }
		if (*p != '"') break;
		char kbuf[96];
		const char *after_key = json_skip_string(p, end);
		bool ok = json_parse_string(p, after_key, kbuf, sizeof(kbuf));
		p = json_skip_ws(after_key, end);
		if (p >= end || *p != ':') break;
		p = json_skip_ws(p + 1, end);
		if (ok && strcmp(kbuf, key) == 0) {
			return p;
		}
		p = json_skip_value(p, end);
	}
	return NULL;
}

static bool json_parse_double(const char *p, const char *end, double *out)
{
	p = json_skip_ws(p, end);
	if (p >= end) return false;
	char *e = NULL;
	double v = g_ascii_strtod(p, &e);
	if (e == p || !isfinite(v)) return false;
	*out = v;
	return true;
}

static int json_parse_double_array(const char *p, const char *end, double *arr, int max_n)
{
	p = json_skip_ws(p, end);
	if (p >= end || *p != '[') return 0;
	p++;
	int n = 0;
	while (p < end && n < max_n) {
		p = json_skip_ws(p, end);
		if (p >= end || *p == ']') break;
		if (*p == ',') { p++; continue; }
		double v = 0.0;
		if (!json_parse_double(p, end, &v)) break;
		arr[n++] = v;
		p = json_skip_value(p, end);
	}
	return n;
}

static int json_parse_int_array(const char *p, const char *end, int *arr, int max_n)
{
	double tmp[24];
	int cap = PW_MIN(max_n, 24);
	int n = json_parse_double_array(p, end, tmp, cap);
	for (int i = 0; i < n; i++) arr[i] = (int)llround(tmp[i]);
	return n;
}

static bool json_parse_first_array_string(const char *p, const char *end, char *out, size_t sz)
{
	p = json_skip_ws(p, end);
	if (p >= end || *p != '[') return false;
	p = json_skip_ws(p + 1, end);
	return json_parse_string(p, end, out, sz);
}

static double pw_clock_of(const char *iso)
{
	int h = 0, m = 0;
	const char *t = iso ? strchr(iso, 'T') : NULL;
	if (t && sscanf(t, "T%d:%d", &h, &m) == 2) {
		return (double)h + (double)m / 60.0;
	}
	return 6.5;
}

/* ============================================================================
 * Async worker state (curl HTTP fetch via fork/execvp + wake pipe)
 * ============================================================================ */

enum {
	PW_JOB_NONE = 0,
	PW_JOB_GEOCODE = 1,
	PW_JOB_FORECAST = 2,
};

struct pw_snapshot {
	bool has_forecast;
	bool forecast_ok;
	Hour hours[24];
	double sunrise, sunset;
	int utc_offset, day;
	double lat, lon;

	bool has_geocode;
	int geo_status; /* 0 = saved, 1 = unreachable, 2 = unknown */
	char geo_query[128];
	char geo_name[128];
	double geo_lat, geo_lon;
};

struct il_weather_state {
	struct il_server *server;
	struct pw_engine *eng;
	struct wlr_texture *tex;
	bool tex_dirty;

	char conf_path[580];
	char cache_path[580];

	double anim_clock;
	double last_anim_mono;
	double last_scrub_comp_mono;
	double scrub_idle;
	bool scrubbing;
	double toast_timer;
	char toast_text[48];

	time_t last_fetch;
	time_t last_try;
	time_t last_search;
	bool fetching;
	bool searching;
	bool pending_reload;

	struct wl_event_source *anim_timer;
	struct wl_event_source *poll_timer;

	/* Background worker thread */
	int wake_r, wake_w;
	struct wl_event_source *wake_ev;
	pthread_t worker;
	pthread_mutex_t mu;
	pthread_cond_t cond;
	bool mu_inited;
	bool worker_started;
	bool stop;
	volatile pid_t active_pid;

	bool req_forecast;
	double req_lat, req_lon;
	bool req_geocode;
	char req_city[128];

	bool snap_ready;
	struct pw_snapshot snap;
};

static double pw_mono_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void pw_free_tex(struct il_weather_state *st)
{
	if (st->tex) {
		wlr_texture_destroy(st->tex);
		st->tex = NULL;
	}
}

static void pw_set_digits(struct pw_engine *eng)
{
	char next[8] = "";
	int idx = (int)PW_CLAMP((int)round(eng->shown), 0, 23);
	double c = eng->hours[idx].temp;
	if (eng->have_data) {
		snprintf(next, sizeof(next), "%d",
		         (int)round(eng->conf.fahrenheit ? c * 1.8 + 32.0 : c));
	}
	if (strcmp(next, eng->digits) == 0) return;
	snprintf(eng->digits_old, sizeof(eng->digits_old), "%s", eng->digits);
	snprintf(eng->digits, sizeof(eng->digits), "%s", next);
	eng->roll = eng->digits_old[0] ? 0.0 : 1.0;
}

static void pw_go(struct il_weather_state *st, double hr)
{
	struct pw_engine *eng = st->eng;
	if (!eng) return;
	hr = PW_CLAMP(hr, 0.0, 23.0);
	if (fabs(hr - eng->target) < 1e-4) return;
	eng->target = hr;
}

static void pw_build_paths(struct il_weather_state *st, struct il_server *server)
{
	if (server->config.config_dir[0]) {
		snprintf(st->conf_path, sizeof(st->conf_path),
		         "%s/" PW_CONF_NAME, server->config.config_dir);
	} else {
		snprintf(st->conf_path, sizeof(st->conf_path),
		         "%s/infiniland/" PW_CONF_NAME, g_get_user_config_dir());
	}
	snprintf(st->cache_path, sizeof(st->cache_path),
	         "%s/infiniland/weather.json", g_get_user_cache_dir());
}

static bool pw_load_conf(struct il_weather_state *st)
{
	struct pw_engine *eng = st->eng;
	GKeyFile *k = g_key_file_new();
	bool loaded = g_key_file_load_from_file(k, st->conf_path, G_KEY_FILE_NONE, NULL);
	if (!loaded) {
		/* Graceful fallback to standalone pixel-weather.conf if present */
		char *alt = g_build_filename(g_get_user_config_dir(), "pixel-weather.conf", NULL);
		loaded = g_key_file_load_from_file(k, alt, G_KEY_FILE_NONE, NULL);
		g_free(alt);
	}

	int prev_scene = eng->conf.scene;
	char *city = g_key_file_get_string(k, "place", "city", NULL);
	char *searched = g_key_file_get_string(k, "place", "searched", NULL);
	char *name = g_key_file_get_string(k, "place", "name", NULL);
	char *scene_s = g_key_file_get_string(k, "widget", "scene", NULL);
	char *units_s = g_key_file_get_string(k, "widget", "units", NULL);
	char *clk_s = g_key_file_get_string(k, "widget", "clock", NULL);

	if (city) {
		g_strstrip(city);
		size_t n = strlen(city);
		if (n > 1 && city[0] == '"' && city[n - 1] == '"') {
			city[n - 1] = '\0';
			memmove(city, city + 1, n - 1);
		}
	}

	snprintf(eng->conf.city, sizeof(eng->conf.city), "%s", city ? city : "");
	snprintf(eng->conf.searched, sizeof(eng->conf.searched), "%s", searched ? searched : "");
	snprintf(eng->conf.name, sizeof(eng->conf.name), "%s", name ? name : "");

	bool has_lat = g_key_file_has_key(k, "place", "latitude", NULL);
	bool has_lon = g_key_file_has_key(k, "place", "longitude", NULL);
	eng->conf.lat = has_lat ? g_key_file_get_double(k, "place", "latitude", NULL) : 0.0;
	eng->conf.lon = has_lon ? g_key_file_get_double(k, "place", "longitude", NULL) : 0.0;
	eng->conf.set = (eng->conf.name[0] != '\0' && has_lat && has_lon &&
	                 isfinite(eng->conf.lat) && isfinite(eng->conf.lon));

	if (eng->conf.city[0] && strcmp(eng->conf.city, eng->conf.searched) != 0) {
		/* New city typed by user; look it up */
		eng->conf.set = false;
		eng->lost = false;
	}

	eng->conf.scene = scene_s ? pw_scene_named(scene_s) : COAST;
	if (g_key_file_has_key(k, "widget", "size_px", NULL)) {
		eng->conf.size_px = (int)PW_CLAMP(
			g_key_file_get_integer(k, "widget", "size_px", NULL),
			IL_WEATHER_MIN_SIZE, IL_WEATHER_MAX_SIZE);
	} else if (g_key_file_has_key(k, "widget", "size", NULL)) {
		int pct = (int)PW_CLAMP(g_key_file_get_integer(k, "widget", "size", NULL), 55, 250);
		eng->conf.size_px = (int)PW_CLAMP(
			(int)llround((double)IL_WEATHER_DEFAULT_SIZE * pct / 100.0),
			IL_WEATHER_MIN_SIZE, IL_WEATHER_MAX_SIZE);
	} else {
		eng->conf.size_px = IL_WEATHER_DEFAULT_SIZE;
	}
	eng->conf.fahrenheit = (units_s && g_ascii_toupper(units_s[0]) == 'F');
	eng->conf.clock24 = (clk_s == NULL) ? true : (strcmp(clk_s, "24") == 0);

	g_free(city);
	g_free(searched);
	g_free(name);
	g_free(scene_s);
	g_free(units_s);
	g_free(clk_s);
	g_key_file_free(k);

	if (prev_scene != eng->conf.scene || eng->scene_built < 0) {
		g_pw = eng;
		set_scene();
	}
	eng->forecast++;
	eng->text_key[0] = '\0';
	pw_set_digits(eng);
	st->tex_dirty = true;
	return loaded;
}

static bool pw_save_conf(const struct il_weather_state *st)
{
	const struct pw_engine *eng = st->eng;
	if (!eng || !st->conf_path[0]) return false;
	char *dir = g_path_get_dirname(st->conf_path);
	g_mkdir_with_parents(dir, 0700);
	g_free(dir);

	GKeyFile *k = g_key_file_new();
	g_key_file_load_from_file(k, st->conf_path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	if (eng->conf.city[0]) g_key_file_set_string(k, "place", "city", eng->conf.city);
	if (eng->conf.searched[0]) g_key_file_set_string(k, "place", "searched", eng->conf.searched);
	if (eng->conf.name[0]) g_key_file_set_string(k, "place", "name", eng->conf.name);
	if (eng->conf.set) {
		char sbuf[G_ASCII_DTOSTR_BUF_SIZE];
		g_key_file_set_string(k, "place", "latitude",
		                      g_ascii_formatd(sbuf, sizeof(sbuf), "%.2f", eng->conf.lat));
		g_key_file_set_string(k, "place", "longitude",
		                      g_ascii_formatd(sbuf, sizeof(sbuf), "%.2f", eng->conf.lon));
	}
	g_key_file_set_string(k, "widget", "scene", k_pw_scenes[eng->conf.scene]);
	g_key_file_set_integer(k, "widget", "size_px", eng->conf.size_px);
	g_key_file_set_string(k, "widget", "units", eng->conf.fahrenheit ? "F" : "C");
	g_key_file_set_string(k, "widget", "clock", eng->conf.clock24 ? "24" : "12");

	gsize len = 0;
	char *data = g_key_file_to_data(k, &len, NULL);
	g_key_file_free(k);
	if (!data) return false;

	char tmp[620];
	snprintf(tmp, sizeof(tmp), "%s.tmp", st->conf_path);
	bool ok = false;
	FILE *fp = fopen(tmp, "w");
	if (fp) {
		if (fwrite(data, 1, len, fp) == len && fclose(fp) == 0 &&
		    rename(tmp, st->conf_path) == 0) {
			ok = true;
		} else {
			unlink(tmp);
		}
	}
	g_free(data);
	return ok;
}

static bool pw_parse_forecast_json(const char *json, double expect_lat, double expect_lon,
		Hour out_hours[24], double *out_rise, double *out_set,
		int *out_offset, int *out_day)
{
	if (!json) return false;
	const char *end = json + strlen(json);
	const char *p;

	/* Optional cache-tag check */
	double tag_lat = 0.0, tag_lon = 0.0;
	bool has_tlat = false, has_tlon = false;
	if ((p = json_find_key(json, end, "pw_lat")) != NULL) has_tlat = json_parse_double(p, end, &tag_lat);
	if ((p = json_find_key(json, end, "pw_lon")) != NULL) has_tlon = json_parse_double(p, end, &tag_lon);
	if ((has_tlat || has_tlon) &&
	    (!has_tlat || !has_tlon || fabs(tag_lat - expect_lat) > 0.02 || fabs(tag_lon - expect_lon) > 0.02)) {
		return false;
	}

	double off_d = 0.0;
	int off = 0;
	if ((p = json_find_key(json, end, "utc_offset_seconds")) != NULL &&
	    json_parse_double(p, end, &off_d)) {
		off = (int)llround(off_d);
	}

	const char *hr = json_find_key(json, end, "hourly");
	const char *dl = json_find_key(json, end, "daily");
	if (!hr || !dl) return false;
	const char *hr_end = json_skip_value(hr, end);
	const char *dl_end = json_skip_value(dl, end);

	const char *temp_p = json_find_key(hr, hr_end, "temperature_2m");
	const char *code_p = json_find_key(hr, hr_end, "weather_code");
	const char *rise_p = json_find_key(dl, dl_end, "sunrise");
	const char *set_p  = json_find_key(dl, dl_end, "sunset");
	const char *when_p = json_find_key(dl, dl_end, "time");
	if (!temp_p || !code_p || !rise_p || !set_p || !when_p) return false;

	double temps[24];
	int codes[24];
	if (json_parse_double_array(temp_p, hr_end, temps, 24) < 24 ||
	    json_parse_int_array(code_p, hr_end, codes, 24) < 24) {
		return false;
	}

	char when_s[32] = "", rise_s[32] = "", set_s[32] = "";
	if (!json_parse_first_array_string(when_p, dl_end, when_s, sizeof(when_s)) ||
	    !json_parse_first_array_string(rise_p, dl_end, rise_s, sizeof(rise_s)) ||
	    !json_parse_first_array_string(set_p, dl_end, set_s, sizeof(set_s))) {
		return false;
	}

	time_t t = time(NULL) + off;
	struct tm tmb;
	gmtime_r(&t, &tmb);
	char today[16];
	strftime(today, sizeof(today), "%F", &tmb);
	if (strcmp(today, when_s) != 0) return false;

	for (int i = 0; i < 24; i++) {
		out_hours[i].temp = temps[i];
		out_hours[i].code = codes[i];
	}
	double rs = pw_clock_of(rise_s);
	double ss = pw_clock_of(set_s);
	if (ss <= rs) { rs = 6.0; ss = 18.0; }
	*out_rise = rs;
	*out_set = ss;
	*out_offset = off;
	*out_day = tmb.tm_yday;
	return true;
}

static int pw_parse_geocode_json(const char *json, char *out_name, size_t name_sz,
		double *out_lat, double *out_lon)
{
	if (!json || json[0] != '{') return 1; /* unreachable */
	const char *end = json + strlen(json);
	const char *res = json_find_key(json, end, "results");
	if (!res) return 2; /* unknown */
	res = json_skip_ws(res, end);
	if (res >= end || *res != '[') return 2;
	const char *obj = json_skip_ws(res + 1, end);
	if (obj >= end || *obj != '{') return 2;
	const char *obj_end = json_skip_value(obj, end);

	const char *np = json_find_key(obj, obj_end, "name");
	const char *lap = json_find_key(obj, obj_end, "latitude");
	const char *lop = json_find_key(obj, obj_end, "longitude");
	if (!np || !lap || !lop) return 2;
	if (!json_parse_string(np, obj_end, out_name, name_sz) ||
	    !json_parse_double(lap, obj_end, out_lat) ||
	    !json_parse_double(lop, obj_end, out_lon)) {
		return 2;
	}
	return 0;
}

static char *pw_http_get(struct il_weather_state *st, const char *url)
{
	int fds[2];
	if (pipe(fds) != 0) return NULL;
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);

	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return NULL;
	}
	if (pid == 0) {
		dup2(fds[1], STDOUT_FILENO);
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
		close(fds[0]);
		close(fds[1]);
		char *argv[] = { "curl", "-sf", "--max-time", "20", (char *)url, NULL };
		execvp("curl", argv);
		_exit(127);
	}
	close(fds[1]);
	st->active_pid = pid;

	size_t cap = 8192, len = 0;
	char *buf = malloc(cap);
	if (!buf) {
		close(fds[0]);
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
		st->active_pid = -1;
		return NULL;
	}
	for (;;) {
		if (len + 4096 >= cap) {
			if (cap >= PW_MAX_HTTP_BYTES) break;
			size_t ncap = cap * 2;
			if (ncap > PW_MAX_HTTP_BYTES) ncap = PW_MAX_HTTP_BYTES;
			char *nb = realloc(buf, ncap);
			if (!nb) break;
			buf = nb;
			cap = ncap;
		}
		ssize_t r = read(fds[0], buf + len, cap - len - 1);
		if (r > 0) {
			len += (size_t)r;
		} else if (r < 0 && errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	buf[len] = '\0';
	close(fds[0]);

	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	st->active_pid = -1;

	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || len == 0) {
		free(buf);
		return NULL;
	}
	return buf;
}

static void pw_worker_wake(struct il_weather_state *st)
{
	if (st->wake_w >= 0) {
		char b = 1;
		ssize_t ignored = write(st->wake_w, &b, 1);
		(void)ignored;
	}
}

static void *pw_worker_main(void *arg)
{
	struct il_weather_state *st = arg;
	for (;;) {
		bool do_geo = false, do_fc = false;
		char city[128] = "";
		double lat = 0.0, lon = 0.0;

		pthread_mutex_lock(&st->mu);
		while (!st->stop && !st->req_geocode && !st->req_forecast) {
			pthread_cond_wait(&st->cond, &st->mu);
		}
		if (st->stop) {
			pthread_mutex_unlock(&st->mu);
			break;
		}
		if (st->req_geocode) {
			do_geo = true;
			snprintf(city, sizeof(city), "%s", st->req_city);
			st->req_geocode = false;
		}
		if (st->req_forecast) {
			do_fc = true;
			lat = st->req_lat;
			lon = st->req_lon;
			st->req_forecast = false;
		}
		pthread_mutex_unlock(&st->mu);

		if (do_geo && city[0]) {
			char *esc = g_uri_escape_string(city, NULL, FALSE);
			char *url = g_strdup_printf(
				"https://geocoding-api.open-meteo.com/v1/search?count=1&name=%s", esc);
			char *resp = pw_http_get(st, url);
			g_free(url);
			g_free(esc);

			char gname[128] = "";
			double glat = 0.0, glon = 0.0;
			int gst = pw_parse_geocode_json(resp, gname, sizeof(gname), &glat, &glon);
			free(resp);

			pthread_mutex_lock(&st->mu);
			st->snap.has_geocode = true;
			st->snap.geo_status = gst;
			snprintf(st->snap.geo_query, sizeof(st->snap.geo_query), "%s", city);
			snprintf(st->snap.geo_name, sizeof(st->snap.geo_name), "%s", gname);
			st->snap.geo_lat = glat;
			st->snap.geo_lon = glon;
			st->snap_ready = true;
			pthread_mutex_unlock(&st->mu);
			pw_worker_wake(st);

			if (gst == 0) {
				do_fc = true;
				lat = glat;
				lon = glon;
			}
		}

		if (do_fc && isfinite(lat) && isfinite(lon)) {
			char slat[G_ASCII_DTOSTR_BUF_SIZE], slon[G_ASCII_DTOSTR_BUF_SIZE];
			g_ascii_formatd(slat, sizeof(slat), "%.2f", lat);
			g_ascii_formatd(slon, sizeof(slon), "%.2f", lon);
			char *url = g_strdup_printf(
				"https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s"
				"&hourly=temperature_2m,weather_code&daily=sunrise,sunset"
				"&timezone=auto&forecast_days=1",
				slat, slon);
			char *resp = pw_http_get(st, url);
			g_free(url);

			Hour hrs[24];
			double rs = 6.5, ss = 18.0;
			int off = 0, yd = -1;
			bool ok = false;
			if (resp && resp[0] == '{') {
				char *tagged = g_strdup_printf("{\"pw_lat\":%s,\"pw_lon\":%s,%s",
				                               slat, slon, resp + 1);
				ok = pw_parse_forecast_json(tagged, lat, lon, hrs, &rs, &ss, &off, &yd);
				if (ok && st->cache_path[0]) {
					char *cdir = g_path_get_dirname(st->cache_path);
					g_mkdir_with_parents(cdir, 0700);
					g_free(cdir);
					g_file_set_contents(st->cache_path, tagged, -1, NULL);
				}
				g_free(tagged);
			}
			free(resp);

			pthread_mutex_lock(&st->mu);
			st->snap.has_forecast = true;
			st->snap.forecast_ok = ok;
			if (ok) {
				memcpy(st->snap.hours, hrs, sizeof(hrs));
				st->snap.sunrise = rs;
				st->snap.sunset = ss;
				st->snap.utc_offset = off;
				st->snap.day = yd;
				st->snap.lat = lat;
				st->snap.lon = lon;
			}
			st->snap_ready = true;
			pthread_mutex_unlock(&st->mu);
			pw_worker_wake(st);
		}
	}
	return NULL;
}

static void pw_request_forecast(struct il_weather_state *st)
{
	struct pw_engine *eng = st->eng;
	if (!eng || !eng->conf.set || st->fetching || !st->worker_started) return;
	st->fetching = true;
	st->last_try = time(NULL);
	pthread_mutex_lock(&st->mu);
	st->req_forecast = true;
	st->req_lat = eng->conf.lat;
	st->req_lon = eng->conf.lon;
	pthread_cond_signal(&st->cond);
	pthread_mutex_unlock(&st->mu);
}

static void pw_request_geocode(struct il_weather_state *st)
{
	struct pw_engine *eng = st->eng;
	if (!eng || !eng->conf.city[0] || st->searching || !st->worker_started) return;
	if (strcmp(eng->conf.city, eng->conf.searched) == 0) return;
	st->searching = true;
	eng->searching = true;
	st->last_search = time(NULL);
	pthread_mutex_lock(&st->mu);
	st->req_geocode = true;
	snprintf(st->req_city, sizeof(st->req_city), "%s", eng->conf.city);
	pthread_cond_signal(&st->cond);
	pthread_mutex_unlock(&st->mu);
}

static void pw_load_cache(struct il_weather_state *st)
{
	struct pw_engine *eng = st->eng;
	if (!eng || !eng->conf.set || !st->cache_path[0]) return;
	char *data = NULL;
	gsize len = 0;
	if (!g_file_get_contents(st->cache_path, &data, &len, NULL)) return;
	Hour hrs[24];
	double rs = 6.5, ss = 18.0;
	int off = 0, yd = -1;
	if (pw_parse_forecast_json(data, eng->conf.lat, eng->conf.lon,
	                           hrs, &rs, &ss, &off, &yd)) {
		memcpy(eng->hours, hrs, sizeof(hrs));
		eng->sunrise = rs;
		eng->sunset = ss;
		eng->utc_offset = off;
		eng->day = yd;
		eng->have_data = true;
		eng->forecast++;
		eng->text_key[0] = '\0';
		g_pw = eng;
		eng->shown = eng->target = (double)hour_now();
		pw_set_digits(eng);
		st->last_fetch = time(NULL);
		st->tex_dirty = true;
	}
	g_free(data);
}

static void pw_damage_widget(struct il_weather_state *st)
{
	struct il_server *server = st->server;
	if (!server || !il_server_hud_visible(server)) return;
	struct il_widgets *ws = &server->widgets;
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && strcmp(ws->slots[i].desc->id, "weather") == 0) {
			if (ws->slots[i].visible_last && ws->slots[i].rw > 0.0) {
				il_outputs_damage_box(server,
					ws->slots[i].rx - 14.0, ws->slots[i].ry - 14.0,
					ws->slots[i].rw + 28.0, ws->slots[i].rh + 28.0);
			} else {
				il_outputs_damage_all(server);
			}
			return;
		}
	}
}

static int pw_on_wake(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_weather_state *st = data;
	char drain[64];
	while (read(fd, drain, sizeof(drain)) > 0) {}

	struct pw_snapshot snap;
	bool have = false;
	pthread_mutex_lock(&st->mu);
	if (st->snap_ready) {
		snap = st->snap;
		memset(&st->snap, 0, sizeof(st->snap));
		st->snap_ready = false;
		have = true;
	}
	pthread_mutex_unlock(&st->mu);

	if (!have || !st->eng) return 0;
	struct pw_engine *eng = st->eng;
	g_pw = eng;

	if (snap.has_geocode) {
		st->searching = false;
		eng->searching = false;
		if (strcmp(snap.geo_query, eng->conf.city) == 0) {
			if (snap.geo_status == 0) {
				snprintf(eng->conf.searched, sizeof(eng->conf.searched), "%s", snap.geo_query);
				snprintf(eng->conf.name, sizeof(eng->conf.name), "%s", snap.geo_name);
				eng->conf.lat = snap.geo_lat;
				eng->conf.lon = snap.geo_lon;
				eng->conf.set = true;
				eng->lost = false;
				pw_save_conf(st);
			} else if (snap.geo_status == 2) {
				snprintf(eng->conf.searched, sizeof(eng->conf.searched), "%s", snap.geo_query);
				eng->lost = true;
				eng->conf.set = false;
			}
			eng->forecast++;
			eng->text_key[0] = '\0';
			st->tex_dirty = true;
		}
	}

	if (snap.has_forecast) {
		st->fetching = false;
		if (snap.forecast_ok && fabs(snap.lat - eng->conf.lat) <= 0.02 &&
		    fabs(snap.lon - eng->conf.lon) <= 0.02) {
			memcpy(eng->hours, snap.hours, sizeof(snap.hours));
			eng->sunrise = snap.sunrise;
			eng->sunset = snap.sunset;
			eng->utc_offset = snap.utc_offset;
			eng->day = snap.day;
			eng->have_data = true;
			eng->forecast++;
			eng->text_key[0] = '\0';
			st->last_fetch = time(NULL);
			if (!st->scrubbing && st->scrub_idle <= 0.0) {
				pw_go(st, (double)hour_now());
			}
			pw_set_digits(eng);
			st->tex_dirty = true;
		}
	}

	pw_damage_widget(st);
	return 0;
}

/* ============================================================================
 * Cairo/Pango text overlay + SDF rounded card compositor
 * ============================================================================ */

static void pw_cairo_color(cairo_t *cr, uint32_t c)
{
	cairo_set_source_rgb(cr, ((c >> 16) & 255) / 255.0,
	                     ((c >> 8) & 255) / 255.0,
	                     (c & 255) / 255.0);
}

static void pw_cairo_text(cairo_t *cr, const char *s, double x, double y,
		double size, bool centered, bool has_max_w, double max_w, uint32_t shade)
{
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *d = pango_font_description_from_string(PW_FONT);
	pango_font_description_set_absolute_size(d, size * PANGO_SCALE);
	pango_layout_set_font_description(l, d);
	pango_layout_set_text(l, s, -1);
	if (!centered && has_max_w) {
		pango_layout_set_width(l, (int)(max_w * PANGO_SCALE));
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	} else if (centered) {
		int tw = 0;
		pango_layout_get_size(l, &tw, NULL);
		x = PW_CLAMP(x - tw / 2.0 / PANGO_SCALE, 8.0, W - 8.0 - tw / (double)PANGO_SCALE);
	}
	y -= pango_layout_get_baseline(l) / (double)PANGO_SCALE;
	if (shade) {
		cairo_save(cr);
		for (int i = 0; i < 2; i++) {
			cairo_set_source_rgba(cr,
				((shade >> 16) & 255) / 255.0,
				((shade >> 8) & 255) / 255.0,
				(shade & 255) / 255.0,
				i ? 0.55 : 0.30);
			cairo_move_to(cr, x + (i ? 0.5 : 0.0), y + (i ? 0.5 : 1.0));
			pango_cairo_show_layout(cr, l);
		}
		cairo_restore(cr);
	}
	cairo_move_to(cr, x, y);
	pango_cairo_show_layout(cr, l);
	pango_font_description_free(d);
	g_object_unref(l);
}

static bool pw_render_text_layer(struct il_weather_state *st)
{
	struct pw_engine *eng = st->eng;
	g_pw = eng;
	double t = eng->shown;
	int hour = (int)PW_CLAMP((int)round(t), 0, 23);

	char want_key[256];
	snprintf(want_key, sizeof(want_key), "%.2f|%d|%d|%d|%d|%d|%s|%s",
	         t, eng->forecast, eng->conf.scene,
	         eng->conf.fahrenheit ? 1 : 0, eng->conf.clock24 ? 1 : 0,
	         eng->have_data ? 1 : 0,
	         eng->conf.name,
	         (st->toast_timer > 0.0) ? st->toast_text : "");
	if (strcmp(eng->text_key, want_key) == 0) {
		return false;
	}
	snprintf(eng->text_key, sizeof(eng->text_key), "%s", want_key);
	memset(eng->text_layer, 0, sizeof(eng->text_layer));

	cairo_surface_t *surf = cairo_image_surface_create_for_data(
		(unsigned char *)eng->text_layer, CAIRO_FORMAT_ARGB32, FW, FH, FW * 4);
	cairo_t *cr = cairo_create(surf);
	cairo_scale(cr, 2.0, 2.0);

	const uint32_t *p = eng->colors[scene_of(hour)].ink;
	pw_cairo_color(cr, p[3]);

	const char *title = eng->conf.set ? eng->conf.name
		: eng->searching ? eng->conf.city
		: eng->lost ? "City not found"
		: "No place set";
	double max_title_w = eng->conf.set ? 104.0 : (W - 32.0);
	pw_cairo_text(cr, title, 16.0, 22.0, 10.8, false, true, max_title_w, p[0]);

	char sub[80];
	Mood m = mood(hour);
	if (!eng->conf.set) {
		if (eng->searching || (eng->conf.city[0] && strcmp(eng->conf.city, eng->conf.searched) != 0))
			snprintf(sub, sizeof(sub), "Looking it up...");
		else if (eng->lost)
			snprintf(sub, sizeof(sub), "Check city in Settings");
		else
			snprintf(sub, sizeof(sub), "Set city in Settings");
	} else if (!eng->have_data) {
		snprintf(sub, sizeof(sub), "Waiting for forecast");
	} else if (m.cover < 1 && fabs(hour - eng->sunset) < 0.6) {
		char cb[24];
		clock_text(cb, sizeof(cb), eng->sunset, true);
		snprintf(sub, sizeof(sub), "Sunset %s", cb);
	} else if (m.cover < 1 && fabs(hour - eng->sunrise) <= 0.5) {
		char cb[24];
		clock_text(cb, sizeof(cb), eng->sunrise, true);
		snprintf(sub, sizeof(sub), "Sunrise %s", cb);
	} else {
		snprintf(sub, sizeof(sub), "%s", describe(hour));
	}
	pw_cairo_text(cr, sub, 16.0, 34.5, 8.2, false, true, max_title_w, p[0]);

	/* Scrubbed / current hour label floating above the active bar */
	char htxt[24];
	clock_text(htxt, sizeof(htxt), hour, false);
	pw_cairo_text(cr, htxt, CHART_X + 2.5 + t * CHART_STEP, 190.5, 8.4, true, false, 0.0, 0);

	/* 6-hour axis labels */
	pw_cairo_color(cr, p[2]);
	for (int i = 0; i < 24; i += 6) {
		clock_text(htxt, sizeof(htxt), i, false);
		pw_cairo_text(cr, htxt, CHART_X + i * CHART_STEP + (i ? 2.5 : 8.0),
		              225.5, 6.6, true, false, 0.0, 0);
	}

	/* Brief scene-change pill badge inside the picture */
	if (st->toast_timer > 0.0 && st->toast_text[0]) {
		double alpha = PW_CLAMP(st->toast_timer / 0.35, 0.0, 1.0);
		double bw = 86.0, bh = 18.0;
		double bx = (W - bw) * 0.5, by = 148.0;
		double r = 9.0;
		cairo_new_sub_path(cr);
		cairo_arc(cr, bx + bw - r, by + r, r, -PW_PI / 2, 0);
		cairo_arc(cr, bx + bw - r, by + bh - r, r, 0, PW_PI / 2);
		cairo_arc(cr, bx + r, by + bh - r, r, PW_PI / 2, PW_PI);
		cairo_arc(cr, bx + r, by + r, r, PW_PI, 3 * PW_PI / 2);
		cairo_close_path(cr);
		cairo_set_source_rgba(cr, 0.04, 0.06, 0.10, 0.76 * alpha);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, 0.98, 0.97, 0.94, alpha);
		pw_cairo_text(cr, st->toast_text, W * 0.5, by + 12.2, 8.0, true, false, 0.0, 0);
	}

	cairo_destroy(cr);
	cairo_surface_flush(surf);
	cairo_surface_destroy(surf);
	return true;
}

static void pw_composite_frame(struct il_weather_state *st, double card_w)
{
	struct pw_engine *eng = st->eng;
	g_pw = eng;
	render(eng->px, eng->shown, st->anim_clock, eng->fresh);
	bool text_changed = pw_render_text_layer(st);

	double corner_rad = 13.0;
	if (st->server) {
		if (!st->server->config.polish_rounded_corners) {
			corner_rad = 0.0;
		} else {
			double scale = (card_w > 1.0) ? ((double)FW / card_w) : 2.0;
			corner_rad = fmin(st->server->config.corner_radius, 18.0) * scale;
		}
	}

	bool all_rows = eng->full_recomp || text_changed ||
	                (fabs(corner_rad - eng->last_corner_rad) > 0.01);
	int cr_limit = (corner_rad > 0.5) ? ((int)ceil(corner_rad) + 1) : 0;

	for (int y = 0; y < FH; y++) {
		if (!all_rows && !eng->fresh[y]) {
			continue;
		}
		int cy = PW_MIN(y, FH - 1 - y);
		bool row_near_corner = (cr_limit > 0 && cy < cr_limit);
		for (int x = 0; x < FW; x++) {
			uint32_t dst = eng->px[y * FW + x];
			uint32_t src = eng->text_layer[y * FW + x];
			uint32_t sa = src >> 24;
			if (sa == 255) {
				dst = src;
			} else if (sa > 0) {
				uint32_t inv = 255 - sa;
				uint32_t r = ((src >> 16) & 255) + ((((dst >> 16) & 255) * inv + 127) / 255);
				uint32_t g = ((src >> 8) & 255)  + ((((dst >> 8) & 255) * inv + 127) / 255);
				uint32_t b = (src & 255)         + (((dst & 255) * inv + 127) / 255);
				if (r > 255) r = 255;
				if (g > 255) g = 255;
				if (b > 255) b = 255;
				dst = 0xff000000u | (r << 16) | (g << 8) | b;
			}

			if (row_near_corner) {
				int cx = PW_MIN(x, FW - 1 - x);
				if (cx < cr_limit) {
					double dx = corner_rad - ((double)cx + 0.5);
					double dy = corner_rad - ((double)cy + 0.5);
					if (dx > 0.0 && dy > 0.0) {
						double d = hypot(dx, dy) - corner_rad;
						double mask = (d > 0.5) ? 0.0 : (d > -0.5 ? (0.5 - d) : 1.0);
						if (mask <= 0.0) {
							dst = 0;
						} else if (mask < 1.0) {
							uint32_t a = (uint32_t)llround(mask * 255.0);
							uint32_t r = (uint32_t)llround(((dst >> 16) & 255) * mask);
							uint32_t g = (uint32_t)llround(((dst >> 8) & 255) * mask);
							uint32_t b = (uint32_t)llround((dst & 255) * mask);
							dst = (a << 24) | (r << 16) | (g << 8) | b;
						}
					}
				}
			}
			eng->out_argb[y * FW + x] = dst;
		}
	}
	eng->full_recomp = false;
	eng->last_corner_rad = corner_rad;
	st->last_scrub_comp_mono = pw_mono_sec();
	st->tex_dirty = false;
}

static bool pw_ensure_engine(struct il_weather_state *st)
{
	if (st->eng) return true;
	struct pw_engine *eng = calloc(1, sizeof(*eng));
	if (!eng) return false;
	eng->scene_built = -1;
	eng->sunrise = 6.5;
	eng->sunset = 18.0;
	eng->day = -1;
	eng->roll = 1.0;
	eng->full_recomp = true;
	eng->last_corner_rad = -1.0;
	eng->conf.scene = COAST;
	eng->conf.size_px = IL_WEATHER_DEFAULT_SIZE;
	eng->conf.clock24 = true;
	st->eng = eng;
	g_pw = eng;
	eng->shown = eng->target = (double)hour_now();
	build_digits();
	pw_load_conf(st);
	if (eng->conf.set) {
		pw_load_cache(st);
	}
	if (eng->conf.city[0] && strcmp(eng->conf.city, eng->conf.searched) != 0) {
		pw_request_geocode(st);
	} else if (eng->conf.set && !eng->have_data) {
		pw_request_forecast(st);
	}
	return true;
}

/* ============================================================================
 * Timers (adaptive ambient frame rate + 10s wall-clock forecast check)
 * ============================================================================ */

static int pw_next_anim_ms(const struct il_weather_state *st)
{
	if (!st->eng) return 500;
	g_pw = st->eng;
	int h = (int)PW_CLAMP((int)round(st->eng->shown), 0, 23);
	Mood m = mood(h);
	return (m.rain > 0 || m.snow > 0 || m.storm > 0) ? PW_WET_MS : PW_CALM_MS;
}

static int pw_on_anim_timer(void *data)
{
	struct il_weather_state *st = data;
	struct il_server *server = st->server;
	if (!server) return 0;

	bool active = il_widgets_is_enabled(&server->widgets, "weather") &&
	              il_server_hud_visible(server) &&
	              !server->lockscreen.locked;
	if (active && st->eng) {
		double now_m = pw_mono_sec();
		double dt = (st->last_anim_mono > 0.0) ? (now_m - st->last_anim_mono) : 0.125;
		st->last_anim_mono = now_m;
		if (dt > 0.0 && dt < 0.5) {
			st->anim_clock += dt;
		}
		st->tex_dirty = true;
		pw_damage_widget(st);
		wl_event_source_timer_update(st->anim_timer, pw_next_anim_ms(st));
	} else {
		st->last_anim_mono = 0.0;
		wl_event_source_timer_update(st->anim_timer, 500);
	}
	return 0;
}

static int pw_on_poll_timer(void *data)
{
	struct il_weather_state *st = data;
	struct il_server *server = st->server;
	if (!server) return 0;

	if (il_widgets_is_enabled(&server->widgets, "weather") && st->eng) {
		time_t now_t = time(NULL);
		g_pw = st->eng;
		bool stale = (now_t - st->last_fetch > PW_REFRESH_SEC) ||
		             (st->eng->have_data && yday_now() != st->eng->day);
		if (st->eng->conf.set && stale && now_t - st->last_try >= PW_RETRY_SEC) {
			pw_request_forecast(st);
		}
		if (st->eng->conf.city[0] &&
		    strcmp(st->eng->conf.city, st->eng->conf.searched) != 0 &&
		    now_t - st->last_search >= PW_RETRY_SEC) {
			pw_request_geocode(st);
		}
		if (!st->scrubbing && st->scrub_idle <= 0.0) {
			pw_go(st, (double)hour_now());
		}
	}
	wl_event_source_timer_update(st->poll_timer, 10000);
	return 0;
}

/* ============================================================================
 * Infiniland widget descriptor callbacks
 * ============================================================================ */

static struct il_weather_state *g_weather_state = NULL;

static void *weather_init(struct il_server *server)
{
	struct il_weather_state *st = calloc(1, sizeof(*st));
	if (!st) return NULL;
	st->server = server;
	st->wake_r = -1;
	st->wake_w = -1;
	st->active_pid = -1;
	st->tex_dirty = true;
	pw_build_paths(st, server);

	int fds[2];
	if (pipe(fds) == 0) {
		fcntl(fds[0], F_SETFL, O_NONBLOCK);
		fcntl(fds[0], F_SETFD, FD_CLOEXEC);
		fcntl(fds[1], F_SETFL, O_NONBLOCK);
		fcntl(fds[1], F_SETFD, FD_CLOEXEC);
		st->wake_r = fds[0];
		st->wake_w = fds[1];
		st->wake_ev = wl_event_loop_add_fd(server->wl_event_loop,
				st->wake_r, WL_EVENT_READABLE, pw_on_wake, st);
	}
	if (pthread_mutex_init(&st->mu, NULL) == 0 &&
	    pthread_cond_init(&st->cond, NULL) == 0) {
		st->mu_inited = true;
		if (pthread_create(&st->worker, NULL, pw_worker_main, st) == 0) {
			st->worker_started = true;
		}
	}

	st->anim_timer = wl_event_loop_add_timer(server->wl_event_loop, pw_on_anim_timer, st);
	wl_event_source_timer_update(st->anim_timer, 250);
	st->poll_timer = wl_event_loop_add_timer(server->wl_event_loop, pw_on_poll_timer, st);
	wl_event_source_timer_update(st->poll_timer, 10000);

	g_weather_state = st;
	return st;
}

static void weather_fini(void *user_data)
{
	struct il_weather_state *st = user_data;
	if (!st) return;
	if (g_weather_state == st) g_weather_state = NULL;

	if (st->anim_timer) {
		wl_event_source_remove(st->anim_timer);
		st->anim_timer = NULL;
	}
	if (st->poll_timer) {
		wl_event_source_remove(st->poll_timer);
		st->poll_timer = NULL;
	}
	if (st->worker_started) {
		pthread_mutex_lock(&st->mu);
		st->stop = true;
		pthread_cond_signal(&st->cond);
		pthread_mutex_unlock(&st->mu);
		pid_t cpid = st->active_pid;
		if (cpid > 0) kill(cpid, SIGTERM);
		pthread_join(st->worker, NULL);
		st->worker_started = false;
	}
	if (st->wake_ev) {
		wl_event_source_remove(st->wake_ev);
		st->wake_ev = NULL;
	}
	if (st->wake_r >= 0) { close(st->wake_r); st->wake_r = -1; }
	if (st->wake_w >= 0) { close(st->wake_w); st->wake_w = -1; }
	if (st->mu_inited) {
		pthread_cond_destroy(&st->cond);
		pthread_mutex_destroy(&st->mu);
		st->mu_inited = false;
	}
	pw_free_tex(st);
	if (g_pw == st->eng) g_pw = NULL;
	free(st->eng);
	st->eng = NULL;
	free(st);
}

static void weather_measure(struct il_server *server, void *user_data,
		int vp_w, int vp_h, double *out_w, double *out_h)
{
	(void)server;
	struct il_weather_state *st = user_data;
	double side = (st && st->eng)
		? (double)st->eng->conf.size_px
		: (double)IL_WEATHER_DEFAULT_SIZE;
	double max_vp = (vp_w > 0 && vp_h > 0) ? (double)PW_MIN(vp_w, vp_h) : (double)IL_WEATHER_MAX_SIZE;
	double hi = PW_MIN((double)IL_WEATHER_MAX_SIZE, PW_MAX((double)IL_WEATHER_MIN_SIZE, max_vp));
	side = PW_CLAMP(side, (double)IL_WEATHER_MIN_SIZE, hi);
	*out_w = round(side);
	*out_h = round(side);
}

static void weather_render(struct il_widget_ctx *ctx, struct wlr_render_pass *pass,
		struct il_output *output, double x, double y, double w, double h)
{
	struct il_weather_state *st = ctx->user_data;
	if (!st || !pw_ensure_engine(st)) return;

	if (st->pending_reload) {
		st->pending_reload = false;
		pw_load_conf(st);
		if (st->eng->conf.city[0] &&
		    strcmp(st->eng->conf.city, st->eng->conf.searched) != 0) {
			pw_request_geocode(st);
		} else if (st->eng->conf.set) {
			pw_load_cache(st);
			pw_request_forecast(st);
		}
	}

	if (st->tex_dirty || !st->tex) {
		pw_composite_frame(st, w);
		if (ctx->server->renderer) {
			pw_free_tex(st);
			st->tex = wlr_texture_from_pixels(
				ctx->server->renderer, DRM_FORMAT_ARGB8888,
				FW * 4, FW, FH, st->eng->out_argb);
		}
	}

	const struct il_theme *th = ctx->theme;
	const struct il_widget_api *a = ctx->api;
	double cr = ctx->server->config.polish_rounded_corners
		? fmin(ctx->server->config.corner_radius, 18.0) : 0.0;

	a->draw_shadow(pass, output, x, y, w, h, cr, 0.78f);
	if (st->tex) {
		float scale = output->wlr_output->scale > 0.0f ? output->wlr_output->scale : 1.0f;
		enum wlr_scale_filter_mode fmode =
			((double)w * (double)scale >= (double)FW * 0.99)
			? WLR_SCALE_FILTER_NEAREST
			: WLR_SCALE_FILTER_BILINEAR;
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = st->tex,
			.src_box = { 0, 0, st->tex->width, st->tex->height },
			.dst_box = il_render_to_buffer_box(output->wlr_output, x, y, w, h),
			.clip = il_render_current_clip(),
			.transform = output->wlr_output->transform,
			.filter_mode = fmode,
		});
	} else {
		a->draw_rounded_rect(pass, output, x, y, w, h, cr, th->surface);
	}
	a->draw_rounded_outline(pass, output, x, y, w, h, cr, 1.0, th->border);
}

static bool weather_on_drag(struct il_server *server, void *user_data,
		double lx, double ly, double w, double h, bool final_commit)
{
	(void)server;
	struct il_weather_state *st = user_data;
	if (!st || !st->eng) return false;

	double chart_top = h * ((double)(SCENE - 6) / (double)H);
	if (!st->scrubbing && ly < chart_top) {
		return false; /* Let on_tap handle clicks on the sky / digits */
	}

	double ux = (w > 1.0) ? (lx * ((double)W / w)) : 0.0;
	double hr = round((ux - CHART_X - 2.0) / CHART_STEP);
	hr = PW_CLAMP(hr, 0.0, 23.0);

	g_pw = st->eng;
	st->scrubbing = !final_commit;
	st->scrub_idle = PW_SCRUB_IDLE_SEC;
	pw_go(st, hr);
	double now_m = pw_mono_sec();
	if (final_commit || (now_m - st->last_scrub_comp_mono >= PW_SCRUB_MIN_SEC)) {
		st->tex_dirty = true;
		pw_damage_widget(st);
	}
	return true;
}

static bool weather_on_tap(struct il_server *server, void *user_data,
		double lx, double ly, double w, double h)
{
	(void)server;
	struct il_weather_state *st = user_data;
	if (!st || !st->eng) return true;
	struct pw_engine *eng = st->eng;
	g_pw = eng;

	double ux = (w > 1.0) ? (lx * ((double)W / w)) : 0.0;
	double uy = (h > 1.0) ? (ly * ((double)H / h)) : 0.0;

	if (uy >= SCENE - 6) {
		/* Tap hour bar to jump there */
		double hr = PW_CLAMP(round((ux - CHART_X - 2.0) / CHART_STEP), 0.0, 23.0);
		st->scrub_idle = PW_SCRUB_IDLE_SEC;
		pw_go(st, hr);
		st->tex_dirty = true;
		pw_damage_widget(st);
		return true;
	}
	if (ux >= 132.0 && uy < 78.0 && eng->have_data) {
		/* Tap temperature digits to toggle C/F */
		eng->conf.fahrenheit = !eng->conf.fahrenheit;
		pw_save_conf(st);
		pw_set_digits(eng);
		eng->text_key[0] = '\0';
		st->tex_dirty = true;
		pw_damage_widget(st);
		return true;
	}
	if (ux < 132.0 && uy < 46.0) {
		/* Tap city/status header to snap back to live hour and refresh forecast */
		st->scrubbing = false;
		st->scrub_idle = 0.0;
		pw_go(st, (double)hour_now());
		if (eng->conf.set) pw_request_forecast(st);
		st->tex_dirty = true;
		pw_damage_widget(st);
		return true;
	}

	/* Tap the landscape scene to cycle through the 7 pixel-art scenes */
	eng->conf.scene = (eng->conf.scene + 1) % PW_SCENE_COUNT;
	set_scene();
	pw_save_conf(st);
	snprintf(st->toast_text, sizeof(st->toast_text), "%s", k_pw_scene_labels[eng->conf.scene]);
	st->toast_timer = PW_TOAST_SEC;
	eng->text_key[0] = '\0';
	st->tex_dirty = true;
	pw_damage_widget(st);
	return true;
}

static const struct il_widget_desc g_weather_desc = {
	.api_version = IL_WIDGET_API_VERSION,
	.id = "weather",
	.name = "Pixel Weather",
	.default_enabled = true,
	.default_w = (double)IL_WEATHER_DEFAULT_SIZE,
	.default_h = (double)IL_WEATHER_DEFAULT_SIZE,
	.default_x = 16.0,
	.default_y = 84.0,
	.init = weather_init,
	.fini = weather_fini,
	.measure = weather_measure,
	.render = weather_render,
	.on_tap = weather_on_tap,
	.on_drag = weather_on_drag,
};

const struct il_widget_desc *il_weather_widget_desc(void)
{
	return &g_weather_desc;
}

bool il_weather_widget_tick(struct il_server *server, double dt)
{
	(void)server;
	struct il_weather_state *st = g_weather_state;
	if (!st || !st->eng || !il_widgets_is_enabled(&server->widgets, "weather") ||
	    !il_server_hud_visible(server)) {
		return false;
	}
	struct pw_engine *eng = st->eng;
	g_pw = eng;
	bool busy = false;
	bool need_recomp = false;
	bool settled = false;

	/* Smoothly glide scrubbed hour */
	double diff = eng->target - eng->shown;
	if (fabs(diff) > 0.005) {
		double step = PW_MIN(1.0, dt * 11.0);
		eng->shown += diff * step;
		if (fabs(eng->target - eng->shown) <= 0.005) {
			eng->shown = eng->target;
			settled = true;
		}
		pw_set_digits(eng);
		need_recomp = true;
		busy = true;
	}

	/* Rolling temperature digits animation */
	if (eng->roll < 1.0) {
		eng->roll = PW_MIN(1.0, eng->roll + dt * 3.6);
		if (eng->roll >= 1.0) {
			settled = true;
		}
		need_recomp = true;
		busy = true;
	}

	/* Brief scene-name badge fade */
	if (st->toast_timer > 0.0) {
		st->toast_timer -= dt;
		if (st->toast_timer <= 0.0) {
			st->toast_timer = 0.0;
			eng->text_key[0] = '\0';
			settled = true;
			need_recomp = true;
		} else if (st->toast_timer < 0.35) {
			eng->text_key[0] = '\0';
			need_recomp = true;
			busy = true;
		}
	}

	/* Cap interactive transition recomputes & GPU texture uploads to ~30 FPS */
	if (need_recomp) {
		double now_m = pw_mono_sec();
		if (settled || (now_m - st->last_scrub_comp_mono >= PW_SCRUB_MIN_SEC)) {
			st->tex_dirty = true;
		}
	}

	/* Return to live hour after idle scrubbing */
	if (!st->scrubbing && st->scrub_idle > 0.0) {
		st->scrub_idle -= dt;
		if (st->scrub_idle <= 0.0) {
			st->scrub_idle = 0.0;
			pw_go(st, (double)hour_now());
			busy = true;
		}
	}

	return busy;
}

void il_weather_widget_reload_config(struct il_server *server)
{
	(void)server;
	struct il_weather_state *st = g_weather_state;
	if (!st) return;
	st->pending_reload = true;
	st->tex_dirty = true;
	pw_damage_widget(st);
}

void il_weather_widget_set_size(struct il_server *server, double side_px, bool final_commit)
{
	(void)server;
	struct il_weather_state *st = g_weather_state;
	if (!st || !pw_ensure_engine(st)) return;
	int clamped = (int)PW_CLAMP(round(side_px), IL_WEATHER_MIN_SIZE, IL_WEATHER_MAX_SIZE);
	bool changed = (st->eng->conf.size_px != clamped);
	st->eng->conf.size_px = clamped;
	if (changed) {
		st->tex_dirty = true;
	}
	if (final_commit) {
		pw_save_conf(st);
	}
}
