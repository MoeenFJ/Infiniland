#ifndef INFINILAND_WEATHER_WIDGET_H
#define INFINILAND_WEATHER_WIDGET_H

#include <stdbool.h>

struct il_server;
struct il_widget_desc;

#define IL_WEATHER_DEFAULT_SIZE 212
#define IL_WEATHER_MIN_SIZE     120
#define IL_WEATHER_MAX_SIZE     560

/* Returns the built-in Pixel Weather widget descriptor (ID: "weather"). */
const struct il_widget_desc *il_weather_widget_desc(void);

/* Advance smooth hour-scrubbing and rolling temperature digit animations. */
bool il_weather_widget_tick(struct il_server *server, double dt);

/* Reload ~/.config/infiniland/weather.conf (called on inotify change). */
void il_weather_widget_reload_config(struct il_server *server);

/* Resize the square Pixel Weather widget (persists to weather.conf on final_commit). */
void il_weather_widget_set_size(struct il_server *server, double side_px, bool final_commit);

#endif
