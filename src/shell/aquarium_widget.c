/*
 * Built-in Pixel Aquarium widget for Infiniland.
 *
 * Renders an animated 106x74 procedural pixel-art aquarium scaled 2x cleanly
 * into a 212x148 ARGB8888 texture with smooth SDF rounded corners matching
 * the active theme corner radius (same visual style as Pixel Weather).
 *
 * Live reactions:
 *  - Time of day: shifts water palette, sunbeams / sunset / moonlight & lamp
 *  - Music playing (MPRIS2): floating pixel musical notes & lively fish bob
 *  - Battery charging: brisk glowing aerator stream + tiny spark/bolt badge
 *  - CPU load: modulates current strength (kelp sway & bubble rise speed)
 *  - Idle time (>2 min or dimmed): cozy nap mode with slow drifting & 'zZ'
 *
 * Interactions:
 *  - Tap tank water to drop sinking fish food flakes (fish swim to eat them!)
 *  - Tap top-right scene button to cycle Reef -> Koi Pond -> Deep Abyss
 */

#include "infiniland/aquarium_widget.h"
#include "infiniland/output.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/widgets.h"

#include <ctype.h>
#include <drm_fourcc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>

#define AQ_W  IL_AQUARIUM_GRID_W
#define AQ_H  IL_AQUARIUM_GRID_H

#define AQ_MAX_FISH    9
#define AQ_MAX_BUBBLES 28
#define AQ_MAX_FOOD    18
#define AQ_MAX_GLYPHS  12
#define AQ_MAX_KELP    7

#define AQ_TICK_MS      120 /* ~8.3 FPS when HUD visible */
#define AQ_IDLE_TICK_MS 550
#define AQ_SLEEP_MS     120000LL /* 2 min idle triggers cozy nap mode */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum aq_scene {
	AQ_SCENE_REEF = 0,
	AQ_SCENE_POND = 1,
	AQ_SCENE_ABYSS = 2,
	AQ_SCENE_COUNT = 3,
};

struct aq_fish {
	float x, y;
	float vx, vy;
	float speed;
	float phase;
	float home_y;
	int dir;      /* +1 right, -1 left */
	int species;  /* 0=clown, 1=tang, 2=gold/koi, 3=minnow, 4=jelly, 5=angler */
	int size;     /* 0=tiny, 1=small, 2=med */
	uint32_t c1, c2, c3;
	float turn_cd;
};

struct aq_bubble {
	float x, y;
	float speed;
	float phase;
	uint8_t size; /* 1 or 2 px */
	uint8_t spark;
	bool active;
};

struct aq_food {
	float x, y;
	float vy;
	float phase;
	uint32_t col;
	bool active;
};

struct aq_glyph {
	float x, y;
	float vy;
	float life;
	float max_life;
	uint8_t kind; /* 0=note, 1=z, 2=Z, 3=heart/spark */
	bool active;
};

struct aq_kelp {
	int x;
	int h;
	float phase;
	uint32_t col1, col2;
};

struct il_aquarium_state {
	struct il_server *server;
	enum aq_scene scene;
	int width_px;
	char conf_path[580];

	struct wl_event_source *timer;
	struct wlr_texture *tex;
	bool tex_dirty;
	double last_corner_rad;
	int out_w;
	int out_h;
	size_t out_cap;
	uint32_t *out_argb;

	double anim_t;
	double last_mono;
	double spawn_b_acc;
	double spawn_g_acc;
	float toast_timer;
	uint32_t rng;

	struct aq_fish fish[AQ_MAX_FISH];
	int fish_count;
	struct aq_bubble bubbles[AQ_MAX_BUBBLES];
	struct aq_food food[AQ_MAX_FOOD];
	struct aq_glyph glyphs[AQ_MAX_GLYPHS];
	struct aq_kelp kelp[AQ_MAX_KELP];
	int kelp_count;

	/* Logical 106x74 RGBA canvas (composited nearest-neighbor into dynamic out_argb) */
	uint32_t px[AQ_W * AQ_H];
};

static struct il_aquarium_state *g_aquarium_state = NULL;

static int aq_height_for_width(int w)
{
	int h = (int)round((double)w * ((double)AQ_H / (double)AQ_W));
	return (h < 96) ? 96 : h;
}

static const char *const k_scene_names[AQ_SCENE_COUNT] = {
	"REEF", "POND", "ABYSS",
};

static inline uint32_t rgb(int r, int g, int b)
{
	if (r < 0) r = 0; else if (r > 255) r = 255;
	if (g < 0) g = 0; else if (g > 255) g = 255;
	if (b < 0) b = 0; else if (b > 255) b = 255;
	return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t mix_rgb(uint32_t a, uint32_t b, float t)
{
	if (t <= 0.0f) return a;
	if (t >= 1.0f) return b;
	int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
	int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
	return rgb((int)(ar + (br - ar) * t),
	           (int)(ag + (bg - ag) * t),
	           (int)(ab + (bb - ab) * t));
}

static inline void put_px(struct il_aquarium_state *st, int x, int y, uint32_t col)
{
	if (x >= 0 && x < AQ_W && y >= 0 && y < AQ_H) {
		st->px[y * AQ_W + x] = col;
	}
}

static inline void blend_px(struct il_aquarium_state *st, int x, int y, uint32_t col, float alpha)
{
	if (x < 0 || x >= AQ_W || y < 0 || y >= AQ_H || alpha <= 0.0f) return;
	if (alpha >= 1.0f) {
		st->px[y * AQ_W + x] = col;
		return;
	}
	st->px[y * AQ_W + x] = mix_rgb(st->px[y * AQ_W + x], col, alpha);
}

static uint32_t aq_rand(struct il_aquarium_state *st)
{
	uint32_t x = st->rng;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	st->rng = x ? x : 0x9E3779B9u;
	return st->rng;
}

static float aq_frand(struct il_aquarium_state *st)
{
	return (float)(aq_rand(st) & 0xFFFFu) / 65535.0f;
}

static int64_t aq_mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void aq_load_conf(struct il_aquarium_state *st)
{
	if (!st->conf_path[0]) return;
	FILE *fp = fopen(st->conf_path, "r");
	if (!fp) return;
	char line[128];
	while (fgets(line, sizeof(line), fp)) {
		char *s = line;
		while (*s && isspace((unsigned char)*s)) s++;
		if (strncmp(s, "scene=", 6) == 0) {
			char *v = s + 6;
			size_t n = strlen(v);
			while (n > 0 && isspace((unsigned char)v[n - 1])) v[--n] = '\0';
			if (strcmp(v, "reef") == 0) st->scene = AQ_SCENE_REEF;
			else if (strcmp(v, "pond") == 0) st->scene = AQ_SCENE_POND;
			else if (strcmp(v, "abyss") == 0) st->scene = AQ_SCENE_ABYSS;
		} else if (strncmp(s, "width=", 6) == 0) {
			int w = atoi(s + 6);
			if (w < IL_AQUARIUM_MIN_W) w = IL_AQUARIUM_MIN_W;
			if (w > IL_AQUARIUM_MAX_W) w = IL_AQUARIUM_MAX_W;
			st->width_px = w;
		}
	}
	fclose(fp);
}

static void aq_save_conf(const struct il_aquarium_state *st)
{
	if (!st->conf_path[0]) return;
	static const char *k_ids[AQ_SCENE_COUNT] = { "reef", "pond", "abyss" };
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", st->conf_path);
	FILE *fp = fopen(tmp, "w");
	if (!fp) return;
	fprintf(fp, "# Infiniland Pixel Aquarium widget\nscene=%s\nwidth=%d\n",
			k_ids[st->scene], st->width_px > 0 ? st->width_px : IL_AQUARIUM_DEFAULT_W);
	if (fclose(fp) == 0) {
		if (rename(tmp, st->conf_path) != 0) unlink(tmp);
	} else {
		unlink(tmp);
	}
}

static void aq_damage(struct il_aquarium_state *st)
{
	struct il_server *server = st->server;
	if (!server || !il_server_hud_visible(server)) return;
	struct il_widgets *ws = &server->widgets;
	for (size_t i = 0; i < ws->count; i++) {
		if (ws->slots[i].desc && strcmp(ws->slots[i].desc->id, "aquarium") == 0) {
			if (ws->slots[i].visible_last && ws->slots[i].rw > 0.0) {
				il_outputs_damage_box(server,
						ws->slots[i].rx - 8.0, ws->slots[i].ry - 8.0,
						ws->slots[i].rw + 16.0, ws->slots[i].rh + 16.0);
			} else {
				il_outputs_damage_all(server);
			}
			return;
		}
	}
}

static void aq_spawn_bubble(struct il_aquarium_state *st, float x, float y,
		float speed, uint8_t size, uint8_t spark)
{
	for (int i = 0; i < AQ_MAX_BUBBLES; i++) {
		if (!st->bubbles[i].active) {
			st->bubbles[i].active = true;
			st->bubbles[i].x = x;
			st->bubbles[i].y = y;
			st->bubbles[i].speed = speed;
			st->bubbles[i].phase = aq_frand(st) * 6.28f;
			st->bubbles[i].size = size;
			st->bubbles[i].spark = spark;
			return;
		}
	}
}

static void aq_spawn_glyph(struct il_aquarium_state *st, float x, float y, uint8_t kind)
{
	for (int i = 0; i < AQ_MAX_GLYPHS; i++) {
		if (!st->glyphs[i].active) {
			st->glyphs[i].active = true;
			st->glyphs[i].x = x;
			st->glyphs[i].y = y;
			st->glyphs[i].vy = 7.5f + aq_frand(st) * 3.0f;
			st->glyphs[i].life = 0.0f;
			st->glyphs[i].max_life = 2.4f + aq_frand(st) * 0.8f;
			st->glyphs[i].kind = kind;
			return;
		}
	}
}

static void aq_populate_scene(struct il_aquarium_state *st)
{
	memset(st->fish, 0, sizeof(st->fish));
	memset(st->kelp, 0, sizeof(st->kelp));
	memset(st->bubbles, 0, sizeof(st->bubbles));
	memset(st->food, 0, sizeof(st->food));
	memset(st->glyphs, 0, sizeof(st->glyphs));

	if (st->scene == AQ_SCENE_REEF) {
		st->kelp_count = 6;
		const int kx[6] = { 10, 15, 21, 83, 89, 96 };
		const int kh[6] = { 24, 18, 13, 15, 22, 27 };
		for (int i = 0; i < 6; i++) {
			st->kelp[i].x = kx[i];
			st->kelp[i].h = kh[i];
			st->kelp[i].phase = aq_frand(st) * 6.28f;
			st->kelp[i].col1 = (i % 2 == 0) ? rgb(34, 136, 92) : rgb(42, 158, 102);
			st->kelp[i].col2 = rgb(78, 198, 128);
		}
		st->fish_count = 6;
		/* Clownfish */
		st->fish[0] = (struct aq_fish){ 34, 34, 12, 0, 12, 0.2f, 34, 1, 0, 2, rgb(252, 118, 42), rgb(250, 248, 244), rgb(38, 24, 18), 0 };
		/* Blue tang */
		st->fish[1] = (struct aq_fish){ 72, 24, -14, 0, 14, 1.4f, 24, -1, 1, 2, rgb(42, 128, 232), rgb(250, 218, 62), rgb(16, 36, 92), 0 };
		/* Golden angelfish */
		st->fish[2] = (struct aq_fish){ 54, 48, 9, 0, 9, 2.7f, 48, 1, 2, 2, rgb(248, 198, 68), rgb(255, 240, 178), rgb(172, 108, 28), 0 };
		/* School of 3 tiny neon minnows */
		for (int i = 0; i < 3; i++) {
			st->fish[3 + i] = (struct aq_fish){
				18.0f + i * 7.0f, 18.0f + (i % 2) * 4.0f, 19.0f, 0, 19.0f + i,
				0.9f * i, 19.0f, 1, 3, 0, rgb(64, 236, 255), rgb(246, 86, 120), rgb(220, 250, 255), 0
			};
		}
	} else if (st->scene == AQ_SCENE_POND) {
		st->kelp_count = 5;
		const int kx[5] = { 8, 14, 86, 92, 99 };
		const int kh[5] = { 22, 16, 14, 21, 17 };
		for (int i = 0; i < 5; i++) {
			st->kelp[i].x = kx[i];
			st->kelp[i].h = kh[i];
			st->kelp[i].phase = aq_frand(st) * 6.28f;
			st->kelp[i].col1 = rgb(36, 118, 76);
			st->kelp[i].col2 = rgb(92, 176, 108);
		}
		st->fish_count = 5;
		/* Calico Koi */
		st->fish[0] = (struct aq_fish){ 28, 30, 10, 0, 10, 0.4f, 30, 1, 2, 2, rgb(244, 240, 232), rgb(238, 104, 42), rgb(38, 34, 32), 0 };
		/* Crimson Koi */
		st->fish[1] = (struct aq_fish){ 78, 44, -9, 0, 9, 1.9f, 44, -1, 2, 2, rgb(226, 56, 52), rgb(252, 242, 224), rgb(128, 22, 24), 0 };
		/* Golden Koi */
		st->fish[2] = (struct aq_fish){ 48, 24, 11, 0, 11, 3.1f, 24, 1, 2, 1, rgb(252, 188, 46), rgb(255, 244, 186), rgb(196, 112, 24), 0 };
		/* Tiny tadpoles/minnows */
		st->fish[3] = (struct aq_fish){ 62, 54, -14, 0, 14, 0.8f, 54, -1, 3, 0, rgb(186, 228, 178), rgb(248, 224, 146), rgb(64, 96, 62), 0 };
		st->fish[4] = (struct aq_fish){ 22, 50, 13, 0, 13, 2.2f, 50, 1, 3, 0, rgb(186, 228, 178), rgb(248, 224, 146), rgb(64, 96, 62), 0 };
	} else {
		/* AQ_SCENE_ABYSS */
		st->kelp_count = 6;
		const int kx[6] = { 12, 18, 26, 78, 86, 94 };
		const int kh[6] = { 14, 11, 8, 9, 12, 16 };
		for (int i = 0; i < 6; i++) {
			st->kelp[i].x = kx[i];
			st->kelp[i].h = kh[i];
			st->kelp[i].phase = aq_frand(st) * 6.28f;
			st->kelp[i].col1 = (i % 2 == 0) ? rgb(72, 46, 128) : rgb(34, 88, 138);
			st->kelp[i].col2 = (i % 2 == 0) ? rgb(232, 92, 198) : rgb(68, 232, 248);
		}
		st->fish_count = 5;
		/* Two drifting bioluminescent jellyfish */
		st->fish[0] = (struct aq_fish){ 26, 26, 4, 0, 4, 0.3f, 26, 1, 4, 2, rgb(192, 108, 255), rgb(252, 178, 255), rgb(82, 228, 255), 0 };
		st->fish[1] = (struct aq_fish){ 78, 34, -3.5f, 0, 3.5f, 2.1f, 34, -1, 4, 1, rgb(64, 212, 255), rgb(178, 248, 255), rgb(138, 92, 246), 0 };
		/* Lantern angler */
		st->fish[2] = (struct aq_fish){ 54, 48, 8, 0, 8, 1.5f, 48, 1, 5, 2, rgb(36, 52, 86), rgb(255, 232, 112), rgb(18, 26, 48), 0 };
		/* Glowing neon drifters */
		st->fish[3] = (struct aq_fish){ 40, 20, 15, 0, 15, 0.7f, 20, 1, 3, 0, rgb(92, 252, 212), rgb(255, 255, 255), rgb(34, 146, 128), 0 };
		st->fish[4] = (struct aq_fish){ 68, 56, -13, 0, 13, 2.8f, 56, -1, 3, 0, rgb(255, 118, 198), rgb(255, 232, 248), rgb(146, 42, 112), 0 };
	}

	/* Seed a few initial bubbles */
	for (int i = 0; i < 8; i++) {
		aq_spawn_bubble(st, 16.0f + aq_frand(st) * 74.0f,
				14.0f + aq_frand(st) * 48.0f,
				7.0f + aq_frand(st) * 6.0f,
				(i % 3 == 0) ? 2 : 1, 0);
	}
}

static bool aq_is_sleeping(const struct il_aquarium_state *st)
{
	if (!st->server) return false;
	if (st->server->system.screen_dimmed) return true;
	int64_t last = st->server->system.last_activity_ms;
	if (last <= 0) return false;
	return (aq_mono_ms() - last) > AQ_SLEEP_MS;
}

static void aq_step_sim(struct il_aquarium_state *st, double dt)
{
	if (dt <= 0.0) return;
	if (dt > 0.35) dt = 0.35;
	st->anim_t += dt;

	struct il_server *srv = st->server;
	bool playing = srv && srv->widgets.media.playing;
	bool charging = srv && srv->system.battery.charging;
	bool sleeping = aq_is_sleeping(st);
	int cpu = srv ? srv->system.stats.cpu_percent : 10;
	if (cpu < 0) cpu = 0; else if (cpu > 100) cpu = 100;
	float energy = 0.8f + (float)cpu * 0.008f; /* 0.8 .. 1.6 */
	if (playing) energy += 0.2f;
	if (sleeping) energy = 0.38f;

	if (st->toast_timer > 0.0f) {
		st->toast_timer -= (float)dt;
		if (st->toast_timer < 0.0f) st->toast_timer = 0.0f;
	}

	/* Aerator bubble spawner (right-side airstone in Reef/Abyss, center-left in Pond) */
	double b_rate = (charging ? 3.8 : 1.1) * (double)energy;
	st->spawn_b_acc += dt * b_rate;
	while (st->spawn_b_acc >= 1.0) {
		st->spawn_b_acc -= 1.0;
		float ax = (st->scene == AQ_SCENE_POND) ? 20.0f : 82.0f;
		aq_spawn_bubble(st,
				ax + (aq_frand(st) - 0.5f) * 5.0f,
				(float)(AQ_H - 12),
				(9.0f + aq_frand(st) * 7.0f) * energy,
				(aq_frand(st) > 0.72f) ? 2 : 1,
				(charging && aq_frand(st) > 0.65f) ? 1 : 0);
	}

	/* Ambient glyphs: musical notes when MPRIS playing, zZ when sleeping */
	double g_rate = playing ? 0.68 : (sleeping ? 0.42 : 0.0);
	if (g_rate > 0.0) {
		st->spawn_g_acc += dt * g_rate;
		while (st->spawn_g_acc >= 1.0) {
			st->spawn_g_acc -= 1.0;
			if (playing) {
				aq_spawn_glyph(st, 28.0f + aq_frand(st) * 50.0f, 34.0f + aq_frand(st) * 16.0f, 0);
			} else if (sleeping && st->fish_count > 0) {
				const struct aq_fish *f = &st->fish[aq_rand(st) % (uint32_t)st->fish_count];
				aq_spawn_glyph(st, f->x, f->y - 4.0f, (aq_frand(st) > 0.5f) ? 1 : 2);
			}
		}
	}

	/* Update food flakes */
	bool any_food = false;
	for (int i = 0; i < AQ_MAX_FOOD; i++) {
		struct aq_food *fd = &st->food[i];
		if (!fd->active) continue;
		any_food = true;
		fd->y += fd->vy * (float)dt;
		fd->x += sinf((float)st->anim_t * 2.4f + fd->phase) * 2.2f * (float)dt;
		if (fd->x < 6.0f) fd->x = 6.0f;
		if (fd->x > (float)(AQ_W - 7)) fd->x = (float)(AQ_W - 7);
		if (fd->y >= (float)(AQ_H - 9)) {
			fd->active = false;
		}
	}

	/* Update fish */
	for (int i = 0; i < st->fish_count; i++) {
		struct aq_fish *f = &st->fish[i];
		if (f->turn_cd > 0.0f) f->turn_cd -= (float)dt;

		/* Seek nearest food flake if awake and not a jellyfish */
		int target = -1;
		float best_d2 = 52.0f * 52.0f;
		if (any_food && f->species != 4) {
			for (int k = 0; k < AQ_MAX_FOOD; k++) {
				if (!st->food[k].active) continue;
				float dx = st->food[k].x - f->x;
				float dy = st->food[k].y - f->y;
				float d2 = dx * dx + dy * dy;
				if (d2 < best_d2) {
					best_d2 = d2;
					target = k;
				}
			}
		}

		float max_spd = f->speed * (target >= 0 ? 1.65f : energy);
		if (target >= 0) {
			struct aq_food *fd = &st->food[target];
			float dx = fd->x - f->x;
			float dy = fd->y - f->y;
			float dist = sqrtf(dx * dx + dy * dy);
			if (dist < 4.5f) {
				fd->active = false;
				aq_spawn_bubble(st, f->x, f->y - 2.0f, 12.0f, 1, 1);
				aq_spawn_glyph(st, f->x, f->y - 3.0f, 3);
			} else {
				f->vx = (dx / dist) * max_spd;
				f->vy = (dy / dist) * max_spd;
				f->dir = (f->vx >= 0.0f) ? 1 : -1;
			}
		} else {
			/* Gentle autonomous cruising */
			float desired_y = sleeping ? fminf((float)(AQ_H - 18), f->home_y + 16.0f) : f->home_y;
			float bob_amp = (f->species == 4) ? 5.5f : (playing ? 3.8f : 2.1f);
			float bob_spd = (f->species == 4) ? 1.2f : (playing ? 3.0f : 1.5f);
			desired_y += sinf((float)st->anim_t * bob_spd + f->phase) * bob_amp;
			f->vx += ((float)f->dir * max_spd - f->vx) * fminf(1.0f, (float)dt * 3.0f);
			f->vy += ((desired_y - f->y) * 1.4f - f->vy) * fminf(1.0f, (float)dt * 3.0f);

			/* Occasional playful direction flip */
			if (f->turn_cd <= 0.0f && aq_frand(st) < 0.006f) {
				f->dir = -f->dir;
				f->turn_cd = 2.8f;
			}
		}

		f->x += f->vx * (float)dt;
		f->y += f->vy * (float)dt;

		float margin_x = (f->size >= 2) ? 10.0f : 7.0f;
		if (f->x < margin_x) {
			f->x = margin_x;
			f->dir = 1;
			f->vx = fabsf(f->vx);
			f->turn_cd = 1.6f;
		} else if (f->x > (float)AQ_W - margin_x - 1.0f) {
			f->x = (float)AQ_W - margin_x - 1.0f;
			f->dir = -1;
			f->vx = -fabsf(f->vx);
			f->turn_cd = 1.6f;
		}
		if (f->y < 14.0f) f->y = 14.0f;
		if (f->y > (float)(AQ_H - 14)) f->y = (float)(AQ_H - 14);
	}

	/* Update bubbles */
	for (int i = 0; i < AQ_MAX_BUBBLES; i++) {
		struct aq_bubble *b = &st->bubbles[i];
		if (!b->active) continue;
		b->y -= b->speed * (float)dt;
		b->x += sinf((float)st->anim_t * 3.6f + b->phase) * 3.2f * (float)dt;
		if (b->y <= 8.0f) b->active = false;
	}

	/* Update floating glyphs */
	for (int i = 0; i < AQ_MAX_GLYPHS; i++) {
		struct aq_glyph *g = &st->glyphs[i];
		if (!g->active) continue;
		g->life += (float)dt;
		g->y -= g->vy * (float)dt;
		g->x += sinf(g->life * 3.4f + (float)i) * 4.0f * (float)dt;
		if (g->life >= g->max_life || g->y < 4.0f) g->active = false;
	}

	st->tex_dirty = true;
}

static void draw_sprite_fish(struct il_aquarium_state *st, const struct aq_fish *f, double t)
{
	int cx = (int)roundf(f->x);
	int cy = (int)roundf(f->y);
	int d = f->dir;
	int wag = (sinf((float)t * (f->size == 0 ? 11.0f : 7.0f) + f->phase) > 0.0f) ? 1 : 0;

	if (f->species == 4) {
		/* Bioluminescent Jellyfish */
		int pulse = (sinf((float)t * 3.0f + f->phase) > 0.1f) ? 1 : 0;
		for (int dx = -2; dx <= 2; dx++) {
			put_px(st, cx + dx, cy - 2, f->c1);
			if (abs(dx) <= 1) put_px(st, cx + dx, cy - 3, f->c2);
		}
		for (int dx = -3 - pulse; dx <= 3 + pulse; dx++) {
			if (abs(dx) <= 3) put_px(st, cx + dx, cy - 1, f->c1);
		}
		blend_px(st, cx - 1, cy - 2, f->c2, 0.7f);
		blend_px(st, cx + 1, cy - 2, f->c2, 0.7f);
		/* Tentacles */
		for (int k = -2; k <= 2; k += 2) {
			for (int ty = 0; ty < 4 + (k == 0 ? 1 : 0); ty++) {
				int sway = ((ty + (int)(t * 3.0 + k)) % 2 == 0) ? 0 : (k >= 0 ? 1 : -1);
				blend_px(st, cx + k + sway, cy + ty, (ty % 2 == 0) ? f->c3 : f->c1, 0.85f);
			}
		}
		return;
	}

	if (f->species == 5) {
		/* Deep-sea Angler with glowing lure */
		for (int dy = -2; dy <= 2; dy++) {
			int hw = (abs(dy) == 2) ? 2 : 3;
			for (int dx = -hw; dx <= hw; dx++) {
				put_px(st, cx + dx * d, cy + dy, f->c1);
			}
		}
		/* Tail */
		put_px(st, cx - 4 * d, cy - 1 + wag, f->c1);
		put_px(st, cx - 4 * d, cy + 1 - wag, f->c1);
		put_px(st, cx - 5 * d, cy - 2 + wag, f->c3);
		put_px(st, cx - 5 * d, cy + 2 - wag, f->c3);
		/* Eye & glowing mouth tooth */
		put_px(st, cx + 2 * d, cy - 1, rgb(248, 248, 255));
		put_px(st, cx + 3 * d, cy + 1, rgb(232, 238, 248));
		/* Antenna lure */
		put_px(st, cx + 1 * d, cy - 3, f->c3);
		put_px(st, cx + 3 * d, cy - 4, f->c3);
		put_px(st, cx + 5 * d, cy - 3 + wag, f->c2);
		blend_px(st, cx + 4 * d, cy - 3 + wag, f->c2, 0.4f);
		blend_px(st, cx + 6 * d, cy - 3 + wag, f->c2, 0.4f);
		blend_px(st, cx + 5 * d, cy - 4 + wag, f->c2, 0.4f);
		blend_px(st, cx + 5 * d, cy - 2 + wag, f->c2, 0.4f);
		return;
	}

	if (f->size == 0) {
		/* Tiny neon minnow */
		put_px(st, cx + 1 * d, cy, f->c2);
		put_px(st, cx, cy, f->c1);
		put_px(st, cx - 1 * d, cy, f->c1);
		put_px(st, cx - 2 * d, cy - wag, f->c3);
		put_px(st, cx + 1 * d, cy - 1, rgb(20, 24, 34));
		return;
	}

	/* Standard plump pixel fish (clownfish / tang / koi / angel) */
	put_px(st, cx + 3 * d, cy, f->c1);
	for (int dx = -2; dx <= 2; dx++) put_px(st, cx + dx * d, cy, f->c1);
	for (int dx = -2; dx <= 2; dx++) put_px(st, cx + dx * d, cy - 1, f->c1);
	for (int dx = -1; dx <= 2; dx++) put_px(st, cx + dx * d, cy + 1, f->c1);
	for (int dx = -1; dx <= 1; dx++) {
		put_px(st, cx + dx * d, cy - 2, f->c1);
		put_px(st, cx + dx * d, cy + 2, f->c1);
	}
	/* Dorsal fin */
	put_px(st, cx, cy - 3, f->c3);
	put_px(st, cx - 1 * d, cy - 3, f->c2);

	/* Species markings */
	if (f->species == 0) {
		/* Clownfish white stripes */
		for (int dy = -1; dy <= 1; dy++) put_px(st, cx + 0 * d, cy + dy, f->c2);
		put_px(st, cx - 2 * d, cy, f->c2);
	} else if (f->species == 1) {
		/* Blue tang dark swoosh + yellow tail */
		put_px(st, cx, cy - 1, f->c3);
		put_px(st, cx - 1 * d, cy - 1, f->c3);
		put_px(st, cx - 2 * d, cy - 1, f->c3);
	} else {
		/* Koi / angel mottled accent */
		put_px(st, cx + 1 * d, cy - 1, f->c2);
		put_px(st, cx, cy - 1, f->c2);
		put_px(st, cx - 1 * d, cy + 1, f->c2);
	}

	/* Animated tail */
	uint32_t tail_col = (f->species == 1) ? f->c2 : f->c1;
	put_px(st, cx - 3 * d, cy, tail_col);
	put_px(st, cx - 4 * d, cy - 1 + wag, tail_col);
	put_px(st, cx - 4 * d, cy + 1 - wag, tail_col);

	/* Eye */
	put_px(st, cx + 2 * d, cy - 1, rgb(18, 20, 28));
	put_px(st, cx + 2 * d, cy - 2, rgb(248, 250, 255));
}

static void draw_glyph(struct il_aquarium_state *st, const struct aq_glyph *g)
{
	int x = (int)roundf(g->x);
	int y = (int)roundf(g->y);
	float alpha = 1.0f - (g->life / g->max_life);
	if (alpha < 0.0f) alpha = 0.0f;
	if (g->kind == 0) {
		/* Pixel musical note ♪ */
		uint32_t c = rgb(255, 224, 118);
		blend_px(st, x, y, c, alpha);
		blend_px(st, x + 1, y, c, alpha);
		blend_px(st, x + 1, y - 1, c, alpha);
		blend_px(st, x + 1, y - 2, c, alpha);
		blend_px(st, x + 1, y - 3, c, alpha);
		blend_px(st, x + 2, y - 3, c, alpha);
		blend_px(st, x + 3, y - 2, c, alpha);
	} else if (g->kind == 1 || g->kind == 2) {
		/* Pixel z / Z */
		uint32_t c = rgb(210, 226, 255);
		int s = (g->kind == 2) ? 3 : 2;
		for (int i = 0; i <= s; i++) {
			blend_px(st, x + i, y - s, c, alpha);
			blend_px(st, x + i, y, c, alpha);
			blend_px(st, x + (s - i), y - i, c, alpha);
		}
	} else {
		/* Happy eat sparkle */
		uint32_t c = rgb(255, 244, 168);
		blend_px(st, x, y, c, alpha);
		blend_px(st, x - 1, y, c, alpha * 0.65f);
		blend_px(st, x + 1, y, c, alpha * 0.65f);
		blend_px(st, x, y - 1, c, alpha * 0.65f);
		blend_px(st, x, y + 1, c, alpha * 0.65f);
	}
}

static void draw_tiny_bolt(struct il_aquarium_state *st, int x, int y)
{
	uint32_t c = rgb(255, 224, 88);
	uint32_t glow = rgb(122, 242, 168);
	blend_px(st, x + 1, y, glow, 0.5f);
	put_px(st, x + 2, y, c);
	put_px(st, x + 1, y + 1, c);
	put_px(st, x + 1, y + 2, c);
	put_px(st, x + 2, y + 2, c);
	put_px(st, x + 2, y + 3, c);
	put_px(st, x + 1, y + 4, c);
}

static void aq_render_pixels(struct il_aquarium_state *st)
{
	time_t now = time(NULL);
	struct tm lt;
	double hr = 12.0;
	if (localtime_r(&now, &lt)) {
		hr = (double)lt.tm_hour + (double)lt.tm_min / 60.0;
	}
	/* Daylight factor: 1.0 midday, 0.0 night */
	float day = 0.0f;
	if (hr >= 7.0 && hr <= 17.5) day = 1.0f;
	else if (hr > 5.0 && hr < 7.0) day = (float)((hr - 5.0) / 2.0);
	else if (hr > 17.5 && hr < 20.5) day = (float)(1.0 - (hr - 17.5) / 3.0);

	bool sleeping = aq_is_sleeping(st);
	bool charging = st->server && st->server->system.battery.charging;
	bool playing = st->server && st->server->widgets.media.playing;
	int cpu = st->server ? st->server->system.stats.cpu_percent : 10;
	if (cpu < 0) cpu = 0; else if (cpu > 100) cpu = 100;
	if (sleeping) day *= 0.42f;

	/* Water gradient colors */
	uint32_t top_c, bot_c, sand1, sand2, surf_c;
	if (st->scene == AQ_SCENE_REEF) {
		top_c = mix_rgb(rgb(20, 56, 94), rgb(34, 148, 186), day);
		bot_c = mix_rgb(rgb(10, 28, 54), rgb(16, 78, 118), day);
		sand1 = mix_rgb(rgb(96, 82, 64), rgb(214, 188, 134), day * 0.7f + 0.3f);
		sand2 = mix_rgb(rgb(64, 54, 42), rgb(168, 142, 98), day * 0.7f + 0.3f);
		surf_c = mix_rgb(rgb(88, 148, 198), rgb(148, 232, 248), day);
	} else if (st->scene == AQ_SCENE_POND) {
		top_c = mix_rgb(rgb(14, 46, 44), rgb(38, 118, 98), day);
		bot_c = mix_rgb(rgb(8, 24, 24), rgb(18, 62, 54), day);
		sand1 = mix_rgb(rgb(62, 58, 48), rgb(124, 116, 92), day * 0.6f + 0.4f);
		sand2 = mix_rgb(rgb(42, 38, 32), rgb(86, 80, 62), day * 0.6f + 0.4f);
		surf_c = mix_rgb(rgb(72, 138, 118), rgb(138, 214, 182), day);
	} else {
		/* AQ_SCENE_ABYSS */
		top_c = rgb(12, 18, 42);
		bot_c = rgb(6, 10, 24);
		sand1 = rgb(36, 34, 52);
		sand2 = rgb(22, 20, 34);
		surf_c = rgb(44, 68, 118);
	}

	/* 1. Background water gradient + subtle diagonal caustic rays */
	double t = st->anim_t;
	for (int y = 0; y < AQ_H; y++) {
		float fy = (float)y / (float)(AQ_H - 1);
		uint32_t row_c = mix_rgb(top_c, bot_c, fy);
		for (int x = 0; x < AQ_W; x++) {
			st->px[y * AQ_W + x] = row_c;
		}
	}

	/* Diagonal light shafts */
	if (st->scene != AQ_SCENE_ABYSS) {
		uint32_t ray_c = (st->scene == AQ_SCENE_REEF) ? rgb(196, 248, 255) : rgb(188, 244, 214);
		float ray_str = 0.05f + day * 0.11f;
		for (int r = 0; r < 3; r++) {
			float rx0 = 18.0f + r * 30.0f + sinf((float)t * 0.6f + r * 1.9f) * 5.0f;
			for (int y = 6; y < AQ_H - 10; y++) {
				float fy = (float)(y - 6) / (float)(AQ_H - 16);
				float a = ray_str * (1.0f - fy * 0.85f);
				int sx = (int)(rx0 + (float)y * 0.24f);
				for (int dx = 0; dx < 5 - (int)(fy * 2.0f); dx++) {
					blend_px(st, sx + dx, y, ray_c, a);
				}
			}
		}
	} else {
		/* Soft hydrothermal glow near abyss seabed + drifting marine snow */
		for (int y = AQ_H - 28; y < AQ_H - 8; y++) {
			for (int x = 36; x < 70; x++) {
				float dx = (float)(x - 53);
				float dy = (float)(y - (AQ_H - 10));
				float d = sqrtf(dx * dx + dy * dy * 2.2f);
				if (d < 16.0f) {
					blend_px(st, x, y, rgb(42, 188, 224), (1.0f - d / 16.0f) * 0.22f);
				}
			}
		}
		for (int s = 0; s < 14; s++) {
			int sx = (int)(s * 19 + t * (1.5 + (s % 3))) % AQ_W;
			int sy = (int)(s * 13 + t * 2.2) % (AQ_H - 12) + 6;
			blend_px(st, sx, sy, rgb(168, 224, 255), 0.35f);
		}
	}

	/* 2. Gently rippling water surface line */
	for (int x = 0; x < AQ_W; x++) {
		int wy = 6 + (int)roundf(sinf((float)x * 0.14f + (float)t * 1.8f) * 0.9f);
		for (int y = 0; y < wy; y++) {
			st->px[y * AQ_W + x] = mix_rgb(top_c, rgb(10, 18, 28), 0.55f);
		}
		put_px(st, x, wy, surf_c);
		blend_px(st, x, wy + 1, surf_c, 0.4f);
	}

	/* Pond lily pads along surface */
	if (st->scene == AQ_SCENE_POND) {
		const int lpx[2] = { 26, 74 };
		for (int p = 0; p < 2; p++) {
			int bob = (sinf((float)t * 1.4f + p * 2.2f) > 0.35f) ? 1 : 0;
			int lx = lpx[p];
			for (int dx = -8; dx <= 8; dx++) {
				if (dx == 2) continue;
				put_px(st, lx + dx, 6 + bob, (abs(dx) > 6) ? rgb(34, 118, 66) : rgb(56, 158, 86));
				if (abs(dx) <= 6) put_px(st, lx + dx, 7 + bob, rgb(30, 96, 56));
			}
			if (p == 0) {
				/* Pink lotus blossom */
				put_px(st, lx - 2, 4 + bob, rgb(248, 138, 182));
				put_px(st, lx, 3 + bob, rgb(255, 192, 220));
				put_px(st, lx + 2, 4 + bob, rgb(248, 138, 182));
				put_px(st, lx - 1, 5 + bob, rgb(232, 98, 154));
				put_px(st, lx, 5 + bob, rgb(255, 226, 112));
				put_px(st, lx + 1, 5 + bob, rgb(232, 98, 154));
			}
		}
	}

	/* 3. Swaying kelp / anemones */
	float sway_amp = 1.4f + (float)cpu * 0.025f;
	float sway_spd = 1.3f + (float)cpu * 0.02f;
	if (sleeping) { sway_amp *= 0.4f; sway_spd *= 0.5f; }
	for (int i = 0; i < st->kelp_count; i++) {
		const struct aq_kelp *k = &st->kelp[i];
		for (int dy = 0; dy < k->h; dy++) {
			float frac = (float)dy / (float)k->h;
			int sx = k->x + (int)roundf(sinf((float)t * sway_spd + k->phase + frac * 2.8f) * sway_amp * frac);
			int sy = AQ_H - 9 - dy;
			uint32_t col = (dy % 3 == 0) ? k->col2 : k->col1;
			put_px(st, sx, sy, col);
			if (st->scene != AQ_SCENE_ABYSS && dy % 4 == 2 && dy > 2) {
				put_px(st, sx + ((dy % 8 == 2) ? 1 : -1), sy, k->col2);
			} else if (st->scene == AQ_SCENE_ABYSS && dy == k->h - 1) {
				blend_px(st, sx - 1, sy, k->col2, 0.55f);
				blend_px(st, sx + 1, sy, k->col2, 0.55f);
				put_px(st, sx, sy - 1, k->col2);
			}
		}
	}

	/* 4. Coral / Rocks + Seabed Sand */
	if (st->scene == AQ_SCENE_REEF) {
		/* Branching pink coral center-left */
		uint32_t c1 = rgb(232, 98, 118), c2 = rgb(252, 152, 162);
		for (int dy = 0; dy < 10; dy++) put_px(st, 36, AQ_H - 9 - dy, (dy > 6) ? c2 : c1);
		for (int dy = 0; dy < 6; dy++) put_px(st, 33, AQ_H - 12 - dy, (dy > 3) ? c2 : c1);
		put_px(st, 34, AQ_H - 12, c1); put_px(st, 35, AQ_H - 12, c1);
		for (int dy = 0; dy < 5; dy++) put_px(st, 39, AQ_H - 13 - dy, (dy > 2) ? c2 : c1);
		put_px(st, 37, AQ_H - 13, c1); put_px(st, 38, AQ_H - 13, c1);
	}
	/* Sandy/rocky floor contour */
	for (int x = 0; x < AQ_W; x++) {
		int floor_y = AQ_H - 9 + (int)roundf(sinf((float)x * 0.09f) * 1.4f + cosf((float)x * 0.21f) * 0.6f);
		for (int y = floor_y; y < AQ_H; y++) {
			uint32_t sc = ((x + y) % 5 == 0 || y > floor_y + 3) ? sand2 : sand1;
			st->px[y * AQ_W + x] = sc;
		}
	}
	/* Aerator stone */
	int ax = (st->scene == AQ_SCENE_POND) ? 20 : 82;
	for (int dx = -3; dx <= 3; dx++) {
		put_px(st, ax + dx, AQ_H - 10, charging ? rgb(118, 232, 192) : rgb(104, 118, 128));
		if (abs(dx) <= 2) put_px(st, ax + dx, AQ_H - 11, charging ? rgb(188, 255, 224) : rgb(148, 162, 174));
	}

	/* 5. Fish */
	for (int i = 0; i < st->fish_count; i++) {
		draw_sprite_fish(st, &st->fish[i], t);
	}

	/* 6. Food flakes */
	for (int i = 0; i < AQ_MAX_FOOD; i++) {
		const struct aq_food *fd = &st->food[i];
		if (!fd->active) continue;
		put_px(st, (int)roundf(fd->x), (int)roundf(fd->y), fd->col);
		blend_px(st, (int)roundf(fd->x) + 1, (int)roundf(fd->y), fd->col, 0.55f);
	}

	/* 7. Bubbles */
	uint32_t bcol = (st->scene == AQ_SCENE_ABYSS) ? rgb(148, 238, 255) : rgb(212, 248, 255);
	for (int i = 0; i < AQ_MAX_BUBBLES; i++) {
		const struct aq_bubble *b = &st->bubbles[i];
		if (!b->active) continue;
		int bx = (int)roundf(b->x);
		int by = (int)roundf(b->y);
		uint32_t c = b->spark ? rgb(162, 255, 206) : bcol;
		if (b->size >= 2) {
			blend_px(st, bx, by, c, 0.72f);
			blend_px(st, bx + 1, by, c, 0.45f);
			blend_px(st, bx, by + 1, c, 0.45f);
			put_px(st, bx + 1, by + 1, rgb(255, 255, 255));
		} else {
			blend_px(st, bx, by, c, 0.78f);
		}
	}

	/* 8. Floating glyphs (notes / zZ / eat sparkles) */
	for (int i = 0; i < AQ_MAX_GLYPHS; i++) {
		if (st->glyphs[i].active) draw_glyph(st, &st->glyphs[i]);
	}

	/* 9. Subtle status corner pixel badges */
	if (charging) {
		draw_tiny_bolt(st, 5, 10);
	} else if (playing) {
		/* Tiny glowing dot indicating music sync */
		put_px(st, 6, 11, rgb(255, 224, 118));
		put_px(st, 6, 10, rgb(255, 224, 118));
		put_px(st, 7, 10, rgb(255, 224, 118));
	}
	/* Top-right subtle scene cycle dot button (3 tiny glass dots) */
	for (int d = 0; d < AQ_SCENE_COUNT; d++) {
		bool cur = (d == (int)st->scene);
		uint32_t dc = cur ? rgb(255, 255, 255) : rgb(160, 198, 214);
		float da = cur ? 0.92f : 0.45f;
		int dx = AQ_W - 14 + d * 4;
		blend_px(st, dx, 11, dc, da);
		blend_px(st, dx + 1, 11, dc, da);
		blend_px(st, dx, 12, dc, da);
		blend_px(st, dx + 1, 12, dc, da);
	}
	/* Subtle inner glass highlight on left/top edge */
	for (int y = 8; y < AQ_H - 10; y++) {
		blend_px(st, 2, y, rgb(225, 248, 255), 0.14f);
	}
}

static bool aq_composite_rounded(struct il_aquarium_state *st, int fw, int fh, double corner_rad)
{
	if (fw < 8 || fh < 8) return false;
	size_t need = (size_t)fw * (size_t)fh;
	if (need > st->out_cap) {
		uint32_t *nbuf = realloc(st->out_argb, need * sizeof(uint32_t));
		if (!nbuf) return false;
		st->out_argb = nbuf;
		st->out_cap = need;
	}

	aq_render_pixels(st);
	double cr = corner_rad;
	if (cr < 0.0) cr = 0.0;
	if (cr > 24.0) cr = 24.0;
	st->out_w = fw;
	st->out_h = fh;
	st->last_corner_rad = cr;

	for (int y = 0; y < fh; y++) {
		int sy = (y * AQ_H) / fh;
		if (sy >= AQ_H) sy = AQ_H - 1;
		for (int x = 0; x < fw; x++) {
			int sx = (x * AQ_W) / fw;
			if (sx >= AQ_W) sx = AQ_W - 1;
			uint32_t p = st->px[sy * AQ_W + sx];

			/* SDF rounded-corner anti-aliased alpha mask at output resolution */
			float alpha = 1.0f;
			if (cr > 0.5) {
				double cx = (double)x + 0.5;
				double cy = (double)y + 0.5;
				double dx = 0.0, dy = 0.0;
				if (cx < cr) dx = cr - cx;
				else if (cx > (double)fw - cr) dx = cx - ((double)fw - cr);
				if (cy < cr) dy = cr - cy;
				else if (cy > (double)fh - cr) dy = cy - ((double)fh - cr);
				if (dx > 0.0 && dy > 0.0) {
					double dist = sqrt(dx * dx + dy * dy) - cr;
					if (dist >= 0.5) alpha = 0.0f;
					else if (dist > -0.5) alpha = (float)(0.5 - dist);
				}
			}

			if (alpha >= 0.999f) {
				st->out_argb[y * fw + x] = p;
			} else if (alpha <= 0.001f) {
				st->out_argb[y * fw + x] = 0x00000000u;
			} else {
				uint32_t a = (uint32_t)(alpha * 255.0f + 0.5f);
				uint32_t r = (uint32_t)(((p >> 16) & 0xFF) * alpha + 0.5f);
				uint32_t g = (uint32_t)(((p >> 8) & 0xFF) * alpha + 0.5f);
				uint32_t b = (uint32_t)((p & 0xFF) * alpha + 0.5f);
				st->out_argb[y * fw + x] = (a << 24) | (r << 16) | (g << 8) | b;
			}
		}
	}
	st->tex_dirty = false;
	return true;
}

static void aq_free_tex(struct il_aquarium_state *st)
{
	if (st->tex) {
		wlr_texture_destroy(st->tex);
		st->tex = NULL;
	}
}

static int aq_on_timer(void *data)
{
	struct il_aquarium_state *st = data;
	struct il_server *server = st->server;
	if (!server) return 0;

	bool active = il_widgets_is_enabled(&server->widgets, "aquarium") &&
	              il_server_hud_visible(server) &&
	              !server->lockscreen.locked;
	if (active) {
		double now_m = (double)aq_mono_ms() / 1000.0;
		double dt = (st->last_mono > 0.0) ? (now_m - st->last_mono) : 0.12;
		st->last_mono = now_m;
		aq_step_sim(st, dt);
		aq_damage(st);
		wl_event_source_timer_update(st->timer, AQ_TICK_MS);
	} else {
		st->last_mono = 0.0;
		wl_event_source_timer_update(st->timer, AQ_IDLE_TICK_MS);
	}
	return 0;
}

static void *aquarium_init(struct il_server *server)
{
	struct il_aquarium_state *st = calloc(1, sizeof(*st));
	if (!st) return NULL;
	st->server = server;
	st->scene = AQ_SCENE_REEF;
	st->width_px = IL_AQUARIUM_DEFAULT_W;
	st->rng = (uint32_t)aq_mono_ms() ^ 0xA341316Cu;
	st->tex_dirty = true;
	st->last_corner_rad = -1.0;

	if (server->config.config_dir[0]) {
		snprintf(st->conf_path, sizeof(st->conf_path),
				"%s/aquarium.conf", server->config.config_dir);
		aq_load_conf(st);
	}
	aq_populate_scene(st);

	st->timer = wl_event_loop_add_timer(server->wl_event_loop, aq_on_timer, st);
	wl_event_source_timer_update(st->timer, 150);
	g_aquarium_state = st;
	return st;
}

static void aquarium_fini(void *user_data)
{
	struct il_aquarium_state *st = user_data;
	if (!st) return;
	if (g_aquarium_state == st) g_aquarium_state = NULL;
	if (st->timer) {
		wl_event_source_remove(st->timer);
		st->timer = NULL;
	}
	aq_free_tex(st);
	free(st->out_argb);
	st->out_argb = NULL;
	st->out_cap = 0;
	free(st);
}

static void aquarium_measure(struct il_server *server, void *user_data,
		int vp_w, int vp_h, double *out_w, double *out_h)
{
	(void)server;
	struct il_aquarium_state *st = user_data;
	int w = (st && st->width_px > 0) ? st->width_px : IL_AQUARIUM_DEFAULT_W;
	if (w < IL_AQUARIUM_MIN_W) w = IL_AQUARIUM_MIN_W;
	if (w > IL_AQUARIUM_MAX_W) w = IL_AQUARIUM_MAX_W;
	if (vp_w > 0 && w > vp_w) w = vp_w;
	int h = aq_height_for_width(w);
	if (vp_h > 0 && h > vp_h) {
		h = vp_h;
		w = (int)round((double)h * ((double)AQ_W / (double)AQ_H));
	}
	if (w < IL_AQUARIUM_MIN_W) w = IL_AQUARIUM_MIN_W;
	h = aq_height_for_width(w);
	*out_w = (double)w;
	*out_h = (double)h;
}

static void aquarium_render(struct il_widget_ctx *ctx, struct wlr_render_pass *pass,
		struct il_output *output, double x, double y, double w, double h)
{
	struct il_aquarium_state *st = ctx->user_data;
	if (!st) return;
	const struct il_theme *th = ctx->theme;
	const struct il_widget_api *a = ctx->api;
	double cr = ctx->server->config.polish_rounded_corners
		? fmin(ctx->server->config.corner_radius, 18.0) : 0.0;

	int fw = (int)round(w);
	int fh = (int)round(h);
	if (fw < IL_AQUARIUM_MIN_W) fw = IL_AQUARIUM_MIN_W;
	if (fw > IL_AQUARIUM_MAX_W) fw = IL_AQUARIUM_MAX_W;
	if (fh < 96) fh = 96;
	if (fh > 460) fh = 460;

	if (st->tex_dirty || !st->tex || fw != st->out_w || fh != st->out_h ||
	    fabs(cr - st->last_corner_rad) > 0.25) {
		if (aq_composite_rounded(st, fw, fh, cr) && ctx->server->renderer) {
			aq_free_tex(st);
			st->tex = wlr_texture_from_pixels(
					ctx->server->renderer, DRM_FORMAT_ARGB8888,
					fw * 4, fw, fh, st->out_argb);
		}
	}

	a->draw_shadow(pass, output, x, y, w, h, cr, 0.78f);
	if (st->tex) {
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = st->tex,
			.src_box = { 0, 0, st->tex->width, st->tex->height },
			.dst_box = il_render_to_buffer_box(output->wlr_output, x, y, w, h),
			.clip = il_render_current_clip(),
			.transform = output->wlr_output->transform,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		});
	} else {
		a->draw_rounded_rect(pass, output, x, y, w, h, cr, th->surface);
	}
	a->draw_rounded_outline(pass, output, x, y, w, h, cr, 1.0, th->border);

	/* Brief scene name toast when cycling tank theme */
	if (st->toast_timer > 0.0f) {
		float ta = (st->toast_timer < 0.35f) ? (st->toast_timer / 0.35f) : 1.0f;
		const char *label = k_scene_names[st->scene];
		double tw = a->measure_text_bold(label, 1.1) + 16.0;
		double tx = x + (w - tw) * 0.5;
		double ty = y + 10.0;
		struct il_color bg = { th->surface.r, th->surface.g, th->surface.b, 0.85f * ta };
		struct il_color fg = { th->fg.r, th->fg.g, th->fg.b, ta };
		a->draw_rounded_rect(pass, output, tx, ty, tw, 20.0, 6.0, bg);
		a->draw_text_bold(pass, output, label, tx + 8.0, ty + 3.0, 1.1, tw - 12.0, fg);
	}
}

static bool aquarium_on_tap(struct il_server *server, void *user_data,
		double lx, double ly, double w, double h)
{
	(void)server;
	struct il_aquarium_state *st = user_data;
	if (!st) return true;

	/* Tap top-right dots area to cycle tank scene: Reef -> Pond -> Abyss */
	double btn_w = fmax(38.0, w * (20.0 / (double)AQ_W));
	double btn_h = fmax(30.0, h * (18.0 / (double)AQ_H));
	if (lx >= w - btn_w && ly <= btn_h) {
		st->scene = (enum aq_scene)(((int)st->scene + 1) % AQ_SCENE_COUNT);
		aq_populate_scene(st);
		aq_save_conf(st);
		st->toast_timer = 1.6f;
		st->tex_dirty = true;
		aq_damage(st);
		return true;
	}

	/* Tap anywhere else in the tank to drop sinking fish food flakes + bubbles */
	float ux = (w > 1.0) ? (float)(lx * ((double)AQ_W / w)) : (AQ_W * 0.5f);
	float uy = (h > 1.0) ? (float)(ly * ((double)AQ_H / h)) : 14.0f;
	if (ux < 8.0f) ux = 8.0f;
	if (ux > (float)(AQ_W - 9)) ux = (float)(AQ_W - 9);
	if (uy < 8.0f) uy = 8.0f;
	if (uy > (float)(AQ_H - 18)) uy = (float)(AQ_H - 18);

	int dropped = 0;
	for (int i = 0; i < AQ_MAX_FOOD && dropped < 5; i++) {
		if (!st->food[i].active) {
			st->food[i].active = true;
			st->food[i].x = ux + (aq_frand(st) - 0.5f) * 14.0f;
			st->food[i].y = uy + aq_frand(st) * 4.0f;
			st->food[i].vy = 6.5f + aq_frand(st) * 4.5f;
			st->food[i].phase = aq_frand(st) * 6.28f;
			st->food[i].col = (dropped % 2 == 0) ? rgb(238, 174, 82) : rgb(212, 128, 62);
			dropped++;
		}
	}
	for (int b = 0; b < 3; b++) {
		aq_spawn_bubble(st, ux + (aq_frand(st) - 0.5f) * 10.0f, uy,
				11.0f + aq_frand(st) * 6.0f, (b == 0) ? 2 : 1, 0);
	}
	st->tex_dirty = true;
	aq_damage(st);
	return true;
}

static const struct il_widget_desc g_aquarium_desc = {
	.api_version = IL_WIDGET_API_VERSION,
	.id = "aquarium",
	.name = "Pixel Aquarium",
	.default_enabled = true,
	.default_w = (double)IL_AQUARIUM_DEFAULT_W,
	.default_h = (double)IL_AQUARIUM_DEFAULT_H,
	.default_x = 16.0,
	.default_y = 442.0,
	.init = aquarium_init,
	.fini = aquarium_fini,
	.measure = aquarium_measure,
	.render = aquarium_render,
	.on_tap = aquarium_on_tap,
	.on_drag = NULL,
};

const struct il_widget_desc *il_aquarium_widget_desc(void)
{
	return &g_aquarium_desc;
}

void il_aquarium_widget_set_size(struct il_server *server, double width_px, bool final_commit)
{
	(void)server;
	struct il_aquarium_state *st = g_aquarium_state;
	if (!st) return;
	int w = (int)round(width_px);
	if (w < IL_AQUARIUM_MIN_W) w = IL_AQUARIUM_MIN_W;
	if (w > IL_AQUARIUM_MAX_W) w = IL_AQUARIUM_MAX_W;
	if (st->width_px != w) {
		st->width_px = w;
		st->tex_dirty = true;
	}
	if (final_commit) {
		aq_save_conf(st);
	}
}
