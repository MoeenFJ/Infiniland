#include "infiniland/persistence.h"
#include "infiniland/canvas.h"
#include "infiniland/launcher.h"
#include "infiniland/notes.h"
#include "infiniland/server.h"
#include "infiniland/view.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

static bool get_state_path(char *buf, size_t sz, bool create_dir)
{
	const char *xdg = getenv("XDG_STATE_HOME");
	char dir[512];
	if (xdg && xdg[0] != '\0') {
		snprintf(dir, sizeof(dir), "%.480s/infiniland", xdg);
	} else {
		const char *home = getenv("HOME");
		if (!home || home[0] == '\0') {
			return false;
		}
		snprintf(dir, sizeof(dir), "%.450s/.local/state/infiniland", home);
	}

	if (create_dir) {
		char tmp[512];
		snprintf(tmp, sizeof(tmp), "%s", dir);
		for (char *p = tmp + 1; *p; p++) {
			if (*p == '/') {
				*p = '\0';
				mkdir(tmp, 0755);
				*p = '/';
			}
		}
		if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
			return false;
		}
	}

	snprintf(buf, sz, "%.480s/layout.dat", dir);
	return true;
}

static void trim_eol(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
		s[--n] = '\0';
	}
}

void il_persistence_mark_dirty(struct il_server *server)
{
	server->persistence.dirty = true;
}

void il_persistence_snapshot_views(struct il_server *server)
{
	struct il_persistence *p = &server->persistence;
	/* Refresh active mapped views into view_rules without discarding unclaimed rules */
	struct il_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (!v->mapped || !v->xdg_toplevel || !v->xdg_toplevel->app_id ||
		    v->xdg_toplevel->app_id[0] == '\0') {
			continue;
		}
		const char *app_id = v->xdg_toplevel->app_id;
		double wx, wy, ww, wh;
		il_view_get_world_box(v, &wx, &wy, &ww, &wh);

		if (v->saved_rule_idx >= 0 && v->saved_rule_idx < IL_MAX_SAVED_VIEWS) {
			struct il_saved_view_rule *r = &p->view_rules[v->saved_rule_idx];
			r->used = true;
			r->claimed = true;
			snprintf(r->app_id, sizeof(r->app_id), "%s", app_id);
			r->wx = wx;
			r->wy = wy;
			r->width = (int)llround(ww);
			r->height = (int)llround(wh);
			continue;
		}

		for (int i = 0; i < IL_MAX_SAVED_VIEWS; i++) {
			if (!p->view_rules[i].used) {
				struct il_saved_view_rule *r = &p->view_rules[i];
				r->used = true;
				r->claimed = true;
				snprintf(r->app_id, sizeof(r->app_id), "%s", app_id);
				r->wx = wx;
				r->wy = wy;
				r->width = (int)llround(ww);
				r->height = (int)llround(wh);
				v->saved_rule_idx = i;
				break;
			}
		}
	}
}

bool il_persistence_claim_view_size(struct il_server *server, const char *app_id,
		int *out_w, int *out_h)
{
	if (!app_id || app_id[0] == '\0') {
		return false;
	}
	struct il_persistence *p = &server->persistence;
	for (int i = 0; i < IL_MAX_SAVED_VIEWS; i++) {
		struct il_saved_view_rule *r = &p->view_rules[i];
		if (r->used && !r->claimed && strcmp(r->app_id, app_id) == 0 &&
		    r->width >= 160 && r->height >= 120) {
			*out_w = r->width;
			*out_h = r->height;
			return true;
		}
	}
	return false;
}

bool il_persistence_claim_view_pos(struct il_server *server, struct il_view *view)
{
	if (!view || !view->xdg_toplevel || !view->xdg_toplevel->app_id ||
	    view->xdg_toplevel->app_id[0] == '\0') {
		return false;
	}
	const char *app_id = view->xdg_toplevel->app_id;
	struct il_persistence *p = &server->persistence;
	for (int i = 0; i < IL_MAX_SAVED_VIEWS; i++) {
		struct il_saved_view_rule *r = &p->view_rules[i];
		if (r->used && !r->claimed && strcmp(r->app_id, app_id) == 0) {
			r->claimed = true;
			view->saved_rule_idx = i;
			view->wx = r->wx;
			view->wy = r->wy;
			return true;
		}
	}
	return false;
}

bool il_persistence_save(struct il_server *server)
{
	char path[544];
	if (!get_state_path(path, sizeof(path), true)) {
		return false;
	}
	char tmp_path[560];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

	FILE *fp = fopen(tmp_path, "w");
	if (!fp) {
		return false;
	}

	il_persistence_snapshot_views(server);

	const struct il_canvas *c = &server->canvas;
	fprintf(fp, "INFINILAND_LAYOUT 1\n");
	fprintf(fp, "CAMERA %.6f %.6f %.6f %d %d\n",
			c->cam_x, c->cam_y, c->zoom,
			c->locked ? 1 : 0, c->snap_focused ? 1 : 0);

	for (size_t i = 0; i < IL_CANVAS_MAX_BOOKMARKS; i++) {
		if (!c->bookmarks[i].used) {
			continue;
		}
		fprintf(fp, "ISLAND %zu %.6f %.6f %.6f %s\n",
				i, c->bookmarks[i].x, c->bookmarks[i].y,
				c->bookmarks[i].zoom, c->bookmarks[i].name);
	}

	const struct il_launcher *l = &server->launcher;
	if (l->pins_loaded) {
		fprintf(fp, "PINS_SET 1\n");
		for (size_t i = 0; i < l->pinned_count; i++) {
			fprintf(fp, "PINNED %s\n", l->pinned_ids[i]);
		}
	}

	const struct il_persistence *p = &server->persistence;
	for (int i = 0; i < IL_MAX_SAVED_VIEWS; i++) {
		const struct il_saved_view_rule *r = &p->view_rules[i];
		if (!r->used || r->app_id[0] == '\0') {
			continue;
		}
		fprintf(fp, "VIEW %.6f %.6f %d %d %s\n",
				r->wx, r->wy, r->width, r->height, r->app_id);
	}

	const struct il_whiteboard *wb = &server->whiteboard;
	for (size_t i = 0; i < wb->stroke_count; i++) {
		const struct il_ink_stroke *st = &wb->strokes[i];
		if (st->count == 0) {
			continue;
		}
		fprintf(fp, "STROKE %.4f %.4f %.4f %.2f %zu\n",
				st->r, st->g, st->b, st->width, st->count);
		for (size_t k = 0; k < st->count; k++) {
			fprintf(fp, "PT %.3f %.3f %.3f\n",
					st->pts[k].wx, st->pts[k].wy, st->pts[k].pressure);
		}
	}

	if (fclose(fp) != 0) {
		unlink(tmp_path);
		return false;
	}
	if (rename(tmp_path, path) != 0) {
		unlink(tmp_path);
		return false;
	}

	server->persistence.dirty = false;
	server->whiteboard.dirty = false;
	return true;
}

bool il_persistence_load(struct il_server *server)
{
	char path[544];
	if (!get_state_path(path, sizeof(path), false)) {
		return false;
	}
	FILE *fp = fopen(path, "r");
	if (!fp) {
		return false;
	}

	struct il_canvas *c = &server->canvas;
	struct il_persistence *p = &server->persistence;
	memset(p, 0, sizeof(*p));
	int rule_count = 0;

	struct il_ink_point *pt_buf = NULL;
	size_t pt_cap = 0, pt_expected = 0, pt_got = 0;
	float sr = 0.35f, sg = 0.90f, sb = 0.88f, sw = 4.0f;

	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		trim_eol(line);
		if (strncmp(line, "CAMERA ", 7) == 0) {
			double x = 0.0, y = 0.0, z = 1.0;
			int locked = 0, snap_f = 0;
			if (sscanf(line + 7, "%lf %lf %lf %d %d", &x, &y, &z, &locked, &snap_f) >= 3) {
				if (z < IL_CANVAS_MIN_ZOOM) z = IL_CANVAS_MIN_ZOOM;
				if (z > IL_CANVAS_MAX_ZOOM) z = IL_CANVAS_MAX_ZOOM;
				c->cam_x = x;
				c->cam_y = y;
				c->zoom = z;
				c->locked = (locked != 0);
				c->snap_focused = (snap_f != 0);
			}
		} else if (strncmp(line, "ISLAND ", 7) == 0) {
			size_t slot = 0;
			double x = 0.0, y = 0.0, z = 1.0;
			int off = 0;
			if (sscanf(line + 7, "%zu %lf %lf %lf %n", &slot, &x, &y, &z, &off) >= 4 &&
			    slot < IL_CANVAS_MAX_BOOKMARKS) {
				c->bookmarks[slot].used = true;
				c->bookmarks[slot].x = x;
				c->bookmarks[slot].y = y;
				c->bookmarks[slot].zoom = z;
				const char *nm = (off > 0) ? (line + 7 + off) : "Island";
				snprintf(c->bookmarks[slot].name, sizeof(c->bookmarks[slot].name),
						"%.31s", nm[0] ? nm : "Island");
			}
		} else if (strncmp(line, "PINS_SET ", 9) == 0) {
			server->launcher.pins_loaded = true;
		} else if (strncmp(line, "PINNED ", 7) == 0) {
			server->launcher.pins_loaded = true;
			il_launcher_pin_id(&server->launcher, line + 7);
		} else if (strncmp(line, "VIEW ", 5) == 0) {
			if (rule_count < IL_MAX_SAVED_VIEWS) {
				double x = 0.0, y = 0.0;
				int w = 0, h = 0, off = 0;
				if (sscanf(line + 5, "%lf %lf %d %d %n", &x, &y, &w, &h, &off) >= 4 && off > 0) {
					struct il_saved_view_rule *r = &p->view_rules[rule_count++];
					r->used = true;
					r->claimed = false;
					r->wx = x;
					r->wy = y;
					r->width = w;
					r->height = h;
					snprintf(r->app_id, sizeof(r->app_id), "%.95s", line + 5 + off);
				}
			}
		} else if (strncmp(line, "STROKE ", 7) == 0) {
			size_t npts = 0;
			if (sscanf(line + 7, "%f %f %f %f %zu", &sr, &sg, &sb, &sw, &npts) == 5 &&
			    npts > 0 && npts <= 32768) {
				if (npts > pt_cap) {
					struct il_ink_point *np = realloc(pt_buf, npts * sizeof(*np));
					if (!np) {
						pt_expected = 0;
						continue;
					}
					pt_buf = np;
					pt_cap = npts;
				}
				pt_expected = npts;
				pt_got = 0;
			}
		} else if (strncmp(line, "PT ", 3) == 0 && pt_expected > 0) {
			double wx = 0.0, wy = 0.0;
			float pr = 0.75f;
			if (sscanf(line + 3, "%lf %lf %f", &wx, &wy, &pr) >= 2) {
				pt_buf[pt_got++] = (struct il_ink_point){
					.wx = wx, .wy = wy, .pressure = pr,
				};
				if (pt_got == pt_expected) {
					il_whiteboard_append_stroke(&server->whiteboard,
							sr, sg, sb, sw, pt_buf, pt_got);
					pt_expected = 0;
					pt_got = 0;
				}
			}
		}
	}

	free(pt_buf);
	fclose(fp);
	wlr_log(WLR_INFO, "Loaded layout (%zu strokes, %d saved window rules)",
			server->whiteboard.stroke_count, rule_count);
	return true;
}
