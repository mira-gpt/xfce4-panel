/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef __TASKLIST_PINS_H__
#define __TASKLIST_PINS_H__

#include <libxfce4panel/libxfce4panel.h>

struct _WnckWindow;
#define TASKLIST_PINS_WIDGET_KEY "tasklist-pins-widget"

GtkWidget *tasklist_pins_new (XfcePanelPlugin *plugin);
void tasklist_pins_add_window_menu_item (GtkWidget *box, GtkWidget *menu, struct _WnckWindow *window);

#endif
