/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_APPMENU_H
#define LABWC_APPMENU_H
struct wl_display;
struct wl_resource;
void anlabwc_appmenu_init(struct wl_display *display);
void anlabwc_appmenu_watch(struct wl_resource *resource);
void anlabwc_appmenu_unwatch(struct wl_resource *resource);
void anlabwc_appmenu_refresh(void);
#endif
