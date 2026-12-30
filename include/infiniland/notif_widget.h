#ifndef INFINILAND_NOTIF_WIDGET_H
#define INFINILAND_NOTIF_WIDGET_H

struct il_server;
struct il_widget_desc;

#define IL_NOTIF_DEFAULT_W 212
#define IL_NOTIF_DEFAULT_H 198

/* Returns the built-in Notification Feed widget descriptor (ID: "notifications"). */
const struct il_widget_desc *il_notif_widget_desc(void);

#endif
