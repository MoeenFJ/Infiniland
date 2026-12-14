#ifndef INFINILAND_PERSISTENCE_H
#define INFINILAND_PERSISTENCE_H

#include <stdbool.h>
#include <stddef.h>

#define IL_MAX_SAVED_VIEWS 64

struct il_server;
struct il_view;

struct il_saved_view_rule {
	bool used;
	bool claimed;
	char app_id[96];
	double wx;
	double wy;
	int width;
	int height;
};

struct il_persistence {
	bool dirty;
	struct il_saved_view_rule view_rules[IL_MAX_SAVED_VIEWS];
};

bool il_persistence_load(struct il_server *server);
bool il_persistence_save(struct il_server *server);
void il_persistence_mark_dirty(struct il_server *server);

/* Update or append saved rule for a mapped view, and claim matching saved geometry on open. */
bool il_persistence_claim_view_size(struct il_server *server, const char *app_id,
		int *out_w, int *out_h);
bool il_persistence_claim_view_pos(struct il_server *server, struct il_view *view);
void il_persistence_snapshot_views(struct il_server *server);

#endif
