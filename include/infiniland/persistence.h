#ifndef INFINILAND_PERSISTENCE_H
#define INFINILAND_PERSISTENCE_H

#include <stdbool.h>
#include <stddef.h>

struct il_server;

struct il_persistence {
	bool dirty;
};

bool il_persistence_load(struct il_server *server);
bool il_persistence_save(struct il_server *server);
void il_persistence_mark_dirty(struct il_server *server);

#endif
