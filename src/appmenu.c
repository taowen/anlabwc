/* SPDX-License-Identifier: GPL-2.0-only */
#include "appmenu.h"
#include "arlinux-window-v1-protocol.h"
#include "kde-appmenu-protocol.h"
#include "labwc.h"
#include "view.h"

#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>

struct appmenu {
	struct wl_list link;
	struct wl_resource *resource;
	struct wlr_surface *surface;
	struct wl_listener destroy;
	char *service, *path;
};

struct appmenu_watcher {
	struct wl_list link;
	struct wl_resource *resource;
};

/* Compositor thread only. */
static struct wl_list menus = { &menus, &menus };
static struct wl_list watchers = { &watchers, &watchers };

static struct appmenu *menu_for_surface(const struct wlr_surface *surface)
{
	struct appmenu *menu;
	wl_list_for_each(menu, &menus, link) {
		if (menu->surface == surface) return menu;
	}
	return NULL;
}

static void publish(struct wl_resource *resource)
{
	struct view *view = server.active_view;
	const struct appmenu *menu = view && view->mapped ? menu_for_surface(view->surface) : NULL;
	arlinux_window_manager_v1_send_active_appmenu(
		resource, menu && menu->service ? menu->service : "", menu && menu->path ? menu->path : "");
}

void anlabwc_appmenu_refresh(void)
{
	struct appmenu_watcher *watcher;
	wl_list_for_each(watcher, &watchers, link) publish(watcher->resource);
}

void anlabwc_appmenu_watch(struct wl_resource *resource)
{
	if (wl_resource_get_user_data(resource)) return;
	struct appmenu_watcher *watcher = calloc(1, sizeof(*watcher));
	if (!watcher) { wl_resource_post_no_memory(resource); return; }
	watcher->resource = resource;
	wl_resource_set_user_data(resource, watcher);
	wl_list_insert(&watchers, &watcher->link);
	publish(resource);
}

void anlabwc_appmenu_unwatch(struct wl_resource *resource)
{
	struct appmenu_watcher *watcher = wl_resource_get_user_data(resource);
	if (watcher) {
		wl_list_remove(&watcher->link);
		free(watcher);
	}
}

static void remove_menu(struct wl_resource *resource)
{
	struct appmenu *menu = wl_resource_get_user_data(resource);
	if (!menu) return;
	wl_list_remove(&menu->link);
	wl_list_remove(&menu->destroy.link);
	free(menu->service);
	free(menu->path);
	free(menu);
	anlabwc_appmenu_refresh();
}

static void surface_destroyed(struct wl_listener *listener, void *data)
{
	(void)data;
	struct appmenu *menu = wl_container_of(listener, menu, destroy);
	// Keep the inert protocol object alive so the client can still release it.
	struct wl_resource *resource = menu->resource;
	remove_menu(resource);
	wl_resource_set_user_data(resource, NULL);
}

static void release(struct wl_client *client, struct wl_resource *resource)
{
	(void)client;
	wl_resource_destroy(resource);
}

static void set_address(struct wl_client *client, struct wl_resource *resource,
		const char *service, const char *path)
{
	(void)client;
	struct appmenu *menu = wl_resource_get_user_data(resource);
	if (!menu) return;
	if (!*service || !*path) {
		free(menu->service);
		free(menu->path);
		menu->service = menu->path = NULL;
		anlabwc_appmenu_refresh();
		return;
	}
	if (path[0] != '/' || strlen(service) > 255 || strlen(path) > 1024) return;
	char *name = strdup(service);
	char *object = strdup(path);
	if (!name || !object) {
		free(name);
		free(object);
		wl_resource_post_no_memory(resource);
		return;
	}
	free(menu->service);
	free(menu->path);
	menu->service = name;
	menu->path = object;
	anlabwc_appmenu_refresh();
}

static const struct org_kde_kwin_appmenu_interface menu_impl = {
	.set_address = set_address, .release = release,
};

static void create_menu(struct wl_client *client, struct wl_resource *resource,
		uint32_t id, struct wl_resource *surface_resource)
{
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
	struct wl_resource *object = wl_resource_create(client, &org_kde_kwin_appmenu_interface,
		wl_resource_get_version(resource), id);
	if (!object) { wl_client_post_no_memory(client); return; }
	wl_resource_set_implementation(object, &menu_impl, NULL, remove_menu);
	struct appmenu *prior = menu_for_surface(surface);
	if (prior) {
		struct wl_resource *old = prior->resource;
		remove_menu(old);
		wl_resource_set_user_data(old, NULL);
	}
	struct appmenu *menu = calloc(1, sizeof(*menu));
	if (!menu) { wl_client_post_no_memory(client); return; }
	menu->surface = surface;
	menu->resource = object;
	menu->destroy.notify = surface_destroyed;
	wl_signal_add(&surface->events.destroy, &menu->destroy);
	wl_resource_set_user_data(object, menu);
	wl_list_insert(&menus, &menu->link);
}

static const struct org_kde_kwin_appmenu_manager_interface manager_impl = {
	.create = create_menu, .release = release,
};

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	(void)data;
	struct wl_resource *resource = wl_resource_create(client, &org_kde_kwin_appmenu_manager_interface, version, id);
	if (!resource) { wl_client_post_no_memory(client); return; }
	wl_resource_set_implementation(resource, &manager_impl, NULL, NULL);
}

void anlabwc_appmenu_init(struct wl_display *display)
{
	wl_list_init(&menus);
	wl_list_init(&watchers);
	wl_global_create(display, &org_kde_kwin_appmenu_manager_interface, 2, NULL, bind_manager);
}
