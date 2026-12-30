#ifndef INFINILAND_AQUARIUM_WIDGET_H
#define INFINILAND_AQUARIUM_WIDGET_H

#include <stdbool.h>

struct il_server;
struct il_widget_desc;

#define IL_AQUARIUM_DEFAULT_W 212
#define IL_AQUARIUM_DEFAULT_H 148
#define IL_AQUARIUM_MIN_W     140
#define IL_AQUARIUM_MAX_W     600
#define IL_AQUARIUM_GRID_W    106
#define IL_AQUARIUM_GRID_H     74

/* Returns the built-in Pixel Aquarium widget descriptor (ID: "aquarium"). */
const struct il_widget_desc *il_aquarium_widget_desc(void);

/* Resize the aspect-locked Pixel Aquarium widget (persists to aquarium.conf on final_commit). */
void il_aquarium_widget_set_size(struct il_server *server, double width_px, bool final_commit);

#endif
