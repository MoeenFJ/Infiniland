#ifndef INFINILAND_PROGRESS_WIDGET_H
#define INFINILAND_PROGRESS_WIDGET_H

#include <stdbool.h>

struct il_server;
struct il_widget_desc;

#define IL_PROGRESS_DEFAULT_W 212
#define IL_PROGRESS_DEFAULT_H 122

/* Returns the built-in Year/Month/Week/Day Progress widget descriptor (ID: "year_progress"). */
const struct il_widget_desc *il_progress_widget_desc(void);

#endif
