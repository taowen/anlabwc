/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "config.h"

#include "anlabwc-embed.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <semaphore.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/backend/android.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "arlinux-window-v1-protocol.h"
#include "appmenu.h"
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/util/log.h>
#include <wlr/version.h>
#include <xkbcommon/xkbcommon.h>
#include "common/font.h"
#include "common/fd-util.h"
#include "common/macros.h"
#include "common/string-helpers.h"
#include "config/rcxml.h"
#include "config/session.h"
#include "input/cursor.h"
#include "input/ime.h"
#include "labwc.h"
#include "menu/menu.h"
#include "ssd.h"
#include "theme.h"
#include "view.h"
#include "output.h"
#include "buffer.h"
#include "scaled-buffer/scaled-icon-buffer.h"

#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window.h>
#endif

static void (*input_focus)(int);
static int (*activation_permission)(int);

static void window_policy_destroy(struct wl_client *client, struct wl_resource *resource)
{
	(void)client;
	wl_resource_destroy(resource);
}

static void window_policy_focus(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *surface_resource, uint32_t enabled)
{
	pid_t pid;
	wl_client_get_credentials(client, &pid, NULL, NULL);
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(surface);
	struct view *view = xdg ? xdg->data : NULL;
	if (pid != getpid() || wl_resource_get_client(surface_resource) != client ||
			!view || view->been_mapped || enabled > 1) {
		wl_resource_post_error(resource, 0, "Invalid host window policy request");
		return;
	}
	view->inhibit_keyboard_focus = !enabled;
}

static void window_policy_minimized(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *surface_resource, uint32_t minimized)
{
	pid_t pid;
	wl_client_get_credentials(client, &pid, NULL, NULL);
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(surface);
	struct view *view = xdg ? xdg->data : NULL;
	if (pid != getpid() || wl_resource_get_client(surface_resource) != client ||
			!view || minimized > 1) {
		wl_resource_post_error(resource, 0, "Invalid host window minimize request");
		return;
	}
	view_minimize(view, minimized);
}

static void window_policy_watch_appmenu(struct wl_client *client, struct wl_resource *resource)
{
	pid_t pid;
	wl_client_get_credentials(client, &pid, NULL, NULL);
	if (pid != getpid()) {
		wl_resource_post_error(resource, 0, "Only the embedding host may observe application menus");
		return;
	}
	anlabwc_appmenu_watch(resource);
}

static const struct arlinux_window_manager_v1_interface window_policy_impl = {
	.destroy = window_policy_destroy,
	.set_keyboard_focus = window_policy_focus,
	.set_minimized = window_policy_minimized,
	.watch_appmenu = window_policy_watch_appmenu,
};

static void window_policy_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id)
{
	(void)data;
	struct wl_resource *resource = wl_resource_create(client,
		&arlinux_window_manager_v1_interface, version, id);
	if (!resource) { wl_client_post_no_memory(client); return; }
	wl_resource_set_implementation(resource, &window_policy_impl, NULL, anlabwc_appmenu_unwatch);
}

static char decoration_config[PATH_MAX];

int
anlabwc_configure_decorations(const char *config_dir)
{
	if (config_dir && (config_dir[0] != '/' || strlen(config_dir) >= sizeof(decoration_config))) {
		return -1;
	}
	snprintf(decoration_config, sizeof(decoration_config), "%s", config_dir ? config_dir : "");
	ssd_set_spatial_style(!config_dir);
	return 0;
}

static void (*ready_callback)(void);

void anlabwc_configure_ready(void (*callback)(void)) {
	ready_callback = callback;
}

void anlabwc_configure_input_focus(void (*callback)(int), int (*activation)(int)) {
	input_focus = callback; /* configured before the compositor thread starts */
	activation_permission = activation;
}

int anlabwc_permit_activation(int pid) {
	return activation_permission ? activation_permission(pid) : 1;
}

void anlabwc_report_input_focus(int pid) {
	if (input_focus) input_focus(pid);
}

enum {
	EMBED_PTR_MOTION = 1,
	EMBED_PTR_BUTTON,
	EMBED_KEY,
	EMBED_AXIS,
	EMBED_TOUCH,
	EMBED_UNICODE,
	EMBED_WINDOW,
	EMBED_PTR_RELATIVE,
	EMBED_DESKTOP_WINDOW,
	EMBED_WINDOW_ICON,
	EMBED_RESTORE_WINDOWS,
	EMBED_TOGGLE_FULLSCREEN,
	EMBED_CONTROLS_GEOMETRY,
	EMBED_WINDOW_ORIENTATION,
};

#define EVDEV_LEFTCTRL 29u
#define EVDEV_LEFTSHIFT 42u
#define EVDEV_SPACE 57u
#define EVDEV_U 22u

struct embed_msg {
	uint32_t type;
	uint32_t pointer_id;
	uint32_t button;
	uint32_t keycode;
	int32_t pressed;
	float x;
	float y;
	uintptr_t request;
};

static void
embed_cursor_init(void)
{
	/* Android draws the pointer above the compositor Surface. */
	cursor_set_visible(&server.seat, false);
	anlabwc_embed_set_cursor_position(server.seat.cursor->x, server.seat.cursor->y);
}

struct window_request {
	struct ANativeWindow *window;
	int width, height, result;
	sem_t done;
	atomic_int refs;
};

struct icon_request {
	uint64_t id;
	char *app_id;
	struct lab_data_buffer *buffer;
};

void anlabwc_configure_icon_resolver(void (*request)(uint64_t, const char *, const char *)) {
	scaled_icon_buffer_configure_resolver(request);
}

struct desktop_request {
	uint64_t id;
	int action, result, count;
	char **values;
	sem_t done;
	atomic_int refs;
	atomic_bool cancelled;
};

static void desktop_request_release(struct desktop_request *request)
{
	if (atomic_fetch_sub(&request->refs, 1) != 1) return;
	for (int i = 0; i < request->count; i++) free(request->values[i]);
	free(request->values);
	sem_destroy(&request->done);
	free(request);
}

static bool can_toggle_maximize(struct view *view)
{
	if (view->maximized || view->fullscreen) return true;
	struct view_size_hints hints = view_get_size_hints(view);
	return hints.min_width == 0 || hints.min_height == 0
		|| hints.max_width != hints.min_width || hints.max_height != hints.min_height;
}

static void desktop_request_dispatch(struct desktop_request *request)
{
	if (atomic_load(&request->cancelled)) return;
	request->result = -ENOENT;
	if (request->action == 0) {
		enum { WINDOW_FIELDS = 8 };
		int count = 0;
		struct view *view;
		wl_list_for_each(view, &server.views, link)
			if (view->mapped || view->minimized) count += WINDOW_FIELDS;
		request->values = calloc(count ? count : 1, sizeof(char *));
		if (!request->values) { request->result = -ENOMEM; return; }
		wl_list_for_each(view, &server.views, link) {
			if (!view->mapped && !view->minimized) continue;
			char id[32], pid[32];
			snprintf(id, sizeof(id), "%llx", (unsigned long long)view->creation_id + 1);
			snprintf(pid, sizeof(pid), "%d", view->impl->get_pid ? view->impl->get_pid(view) : 0);
			const char *fields[WINDOW_FIELDS] = {id, pid, view->title, view->app_id,
				view == server.active_view ? "1" : "0",
				view->maximized ? "1" : "0", view->fullscreen ? "1" : "0",
				can_toggle_maximize(view) ? "1" : "0"};
			for (int i = 0; i < WINDOW_FIELDS; i++) {
				char *value = strdup(fields[i]);
				if (!value) { request->result = -ENOMEM; return; }
				request->values[request->count++] = value;
			}
		}
		request->result = 0;
		return;
	}
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		if (view->creation_id + 1 != request->id || (!view->mapped && !view->minimized)) continue;
		if ((request->action == 3 || request->action == 4) && !can_toggle_maximize(view)) {
			request->result = -EOPNOTSUPP;
			return;
		}
		switch (request->action) {
		case 1: desktop_request_activation(view, true); break;
		case 2: view_close(view); break;
		case 3:
			if (view->fullscreen) view_set_fullscreen(view, false);
			else view_toggle_maximize(view, VIEW_AXIS_BOTH);
			break;
		case 4: view_set_fullscreen(view, !view->fullscreen); break;
		}
		request->result = 0;
		return;
	}
}

static void window_request_release(struct window_request *request) {
	if (atomic_fetch_sub(&request->refs, 1) != 1) return;
	if (request->window) ANativeWindow_release(request->window);
	sem_destroy(&request->done);
	free(request);
}

static char wayland_socket_path[512];
static volatile bool running;
static atomic_uint cursor_shape = 1;
static atomic_uint_fast64_t cursor_position = UINT64_MAX;
static atomic_bool pointer_locked;
static atomic_bool fullscreen_active;
static void (*controls_visibility)(int);
static atomic_int controls_right_padding;
static int restore_width, restore_height;

ANLABWC_API void
anlabwc_configure_restore_size(int width, int height)
{
	restore_width = width;
	restore_height = height;
}

void
anlabwc_embed_restore_geometry(struct view *view)
{
	if (!output_is_usable(view->output)) {
		return;
	}
	struct wlr_box usable = output_usable_area_in_layout_coords(view->output);
	struct wlr_box *geometry = &view->natural_geometry;
	int width = restore_width, height = restore_height;
	if (width <= 0 || height <= 0) {
		if (!wlr_box_empty(geometry)) return;
		/* A client that starts fullscreen has no floating size to restore.
		 * Sending 0x0 lets it retain a monitor-sized buffer, so choose a
		 * centered floating size instead. Known user geometry stays intact. */
		width = MAX(1, usable.width * 3 / 4);
		height = MAX(1, usable.height * 3 / 4);
	}
	geometry->width = MIN(width, usable.width);
	geometry->height = MIN(height, usable.height);
	view_adjust_size(view, &geometry->width, &geometry->height);
	view_compute_centered_position(view, &usable, geometry->width, geometry->height,
		&geometry->x, &geometry->y);
}

int
anlabwc_controls_right_padding(void)
{
	return atomic_load_explicit(&controls_right_padding, memory_order_relaxed);
}

void
anlabwc_embed_set_fullscreen(bool fullscreen)
{
	bool previous = atomic_exchange_explicit(&fullscreen_active, fullscreen, memory_order_relaxed);
	if (previous != fullscreen && controls_visibility) {
		controls_visibility(!fullscreen);
	}
}

ANLABWC_API int
anlabwc_fullscreen(void)
{
	return atomic_load_explicit(&fullscreen_active, memory_order_relaxed);
}
struct embed_cursor_image {
	pthread_mutex_t lock;
	uint32_t *pixels;
	int width;
	int height;
	int hotspot_x;
	int hotspot_y;
	uint32_t serial;
};

static struct embed_cursor_image cursor_image = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
};

void
anlabwc_embed_set_cursor_image(const uint32_t *pixels, int width, int height,
		int hotspot_x, int hotspot_y)
{
	size_t count = pixels && width > 0 && height > 0
		? (size_t)width * (size_t)height : 0;
	uint32_t *copy = count ? malloc(count * sizeof(*copy)) : NULL;
	if (count && !copy) {
		return;
	}
	if (copy) {
		memcpy(copy, pixels, count * sizeof(*copy));
	}

	pthread_mutex_lock(&cursor_image.lock);
	free(cursor_image.pixels);
	cursor_image.pixels = copy;
	cursor_image.width = count ? width : 0;
	cursor_image.height = count ? height : 0;
	cursor_image.hotspot_x = hotspot_x;
	cursor_image.hotspot_y = hotspot_y;
	cursor_image.serial++;
	pthread_mutex_unlock(&cursor_image.lock);
}

void
anlabwc_embed_set_cursor_shape(uint32_t shape)
{
	atomic_store_explicit(&cursor_shape, shape, memory_order_relaxed);
	anlabwc_embed_set_cursor_image(NULL, 0, 0, 0, 0);
}

ANLABWC_API int
anlabwc_cursor_shape(void)
{
	return (int)atomic_load_explicit(&cursor_shape, memory_order_relaxed);
}

void
anlabwc_embed_set_cursor_position(double x, double y)
{
	uint64_t position = ((uint64_t)(uint32_t)(int32_t)x << 32) | (uint32_t)(int32_t)y;
	atomic_store_explicit(&cursor_position, position, memory_order_relaxed);
}

ANLABWC_API uint64_t
anlabwc_cursor_position(void)
{
	return atomic_load_explicit(&cursor_position, memory_order_relaxed);
}

void
anlabwc_embed_set_pointer_locked(bool locked)
{
	atomic_store_explicit(&pointer_locked, locked, memory_order_relaxed);
}

ANLABWC_API int
anlabwc_pointer_locked(void)
{
	return atomic_load_explicit(&pointer_locked, memory_order_relaxed);
}

ANLABWC_API int
anlabwc_cursor_image(uint32_t *pixels, int capacity, int *width, int *height,
		int *hotspot_x, int *hotspot_y, uint32_t *serial)
{
	pthread_mutex_lock(&cursor_image.lock);
	int count = cursor_image.width * cursor_image.height;
	if (width) {
		*width = cursor_image.width;
	}
	if (height) {
		*height = cursor_image.height;
	}
	if (hotspot_x) {
		*hotspot_x = cursor_image.hotspot_x;
	}
	if (hotspot_y) {
		*hotspot_y = cursor_image.hotspot_y;
	}
	if (serial) {
		*serial = cursor_image.serial;
	}
	if (pixels && capacity >= count && count > 0) {
		memcpy(pixels, cursor_image.pixels, (size_t)count * sizeof(*pixels));
	}
	pthread_mutex_unlock(&cursor_image.lock);
	return count;
}

#ifdef __ANDROID__
static void
android_wlr_log(enum wlr_log_importance importance, const char *fmt, va_list args)
{
	int prio = ANDROID_LOG_INFO;
	if (importance <= WLR_ERROR) {
		prio = ANDROID_LOG_ERROR;
	} else if (importance >= WLR_DEBUG) {
		prio = ANDROID_LOG_DEBUG;
	}
	__android_log_vprint(prio, "anlabwc", fmt, args);
}
#endif

static int
send_msg(const struct embed_msg *msg)
{
	if (server.embed.input_wr < 0) {
		return -1;
	}
	ssize_t n = write(server.embed.input_wr, msg, sizeof(*msg));
	return n == (ssize_t)sizeof(*msg) ? 0 : -1;
}

static void
embed_send_key(uint32_t evdev, bool pressed)
{
	if (!server.embed.android) {
		return;
	}
	wlr_android_keyboard_key(server.embed.android, evdev, pressed);
}

static void
embed_tap_key(uint32_t evdev)
{
	embed_send_key(evdev, true);
	embed_send_key(evdev, false);
}

static uint32_t
embed_hex_key(unsigned int digit)
{
	static const uint32_t letter_keys[] = { 30, 48, 46, 32, 18, 33 };

	if (digit < 10) {
		return digit == 0 ? 11 : digit + 1;
	}
	return digit < 16 ? letter_keys[digit - 10] : 0;
}

/*
 * Fcitx's Unicode addon accepts Ctrl+Shift+U, hexadecimal digits, Space.
 * This is the text transport for codepoints absent from the physical keymap;
 * the Android IME remains responsible for composition and candidate choice.
 */
static void
embed_send_fcitx_unicode(struct wlr_keyboard *kb, uint32_t codepoint)
{
	char hex[9];
	int length = snprintf(hex, sizeof(hex), "%x", codepoint);
	xkb_mod_index_t ctrl_idx = xkb_keymap_mod_get_index(
		kb->keymap, XKB_MOD_NAME_CTRL);
	xkb_mod_index_t shift_idx = xkb_keymap_mod_get_index(
		kb->keymap, XKB_MOD_NAME_SHIFT);
	bool ctrl_down = ctrl_idx != XKB_MOD_INVALID
		&& xkb_state_mod_index_is_active(kb->xkb_state, ctrl_idx,
			XKB_STATE_MODS_DEPRESSED);
	bool shift_down = shift_idx != XKB_MOD_INVALID
		&& xkb_state_mod_index_is_active(kb->xkb_state, shift_idx,
			XKB_STATE_MODS_DEPRESSED);

	if (!ctrl_down) {
		embed_send_key(EVDEV_LEFTCTRL, true);
	}
	if (!shift_down) {
		embed_send_key(EVDEV_LEFTSHIFT, true);
	}
	embed_tap_key(EVDEV_U);
	embed_send_key(EVDEV_LEFTSHIFT, false);
	embed_send_key(EVDEV_LEFTCTRL, false);
	for (int i = 0; i < length; i++) {
		unsigned int digit = hex[i] <= '9'
			? (unsigned int)(hex[i] - '0')
			: (unsigned int)(hex[i] - 'a' + 10);
		embed_tap_key(embed_hex_key(digit));
	}
	embed_tap_key(EVDEV_SPACE);
	if (ctrl_down) {
		embed_send_key(EVDEV_LEFTCTRL, true);
	}
	if (shift_down) {
		embed_send_key(EVDEV_LEFTSHIFT, true);
	}
}

/*
 * Map a Unicode codepoint onto the current XKB layout (level 0 or Shift).
 * IME ASCII/punctuation lives here; CJK is typically not in the US map.
 */
static void
embed_send_unicode(uint32_t codepoint)
{
	struct wlr_keyboard *kb;
	struct xkb_keymap *keymap;
	xkb_keysym_t want;
	xkb_keycode_t min_kc, max_kc, kc;
	xkb_mod_index_t shift_idx;
	bool shift_down;
	int found_evdev = -1;
	bool need_shift = false;

	if (!server.seat.keyboard_group) {
		return;
	}
	kb = &server.seat.keyboard_group->keyboard;
	keymap = kb->keymap;
	if (!keymap || !kb->xkb_state) {
		return;
	}
	want = xkb_utf32_to_keysym(codepoint);
	if (want == XKB_KEY_NoSymbol) {
		return;
	}
	min_kc = xkb_keymap_min_keycode(keymap);
	max_kc = xkb_keymap_max_keycode(keymap);
	for (kc = min_kc; kc <= max_kc; kc++) {
		int level;
		int nlevels = xkb_keymap_num_levels_for_key(keymap, kc, 0);

		for (level = 0; level < nlevels && level < 2; level++) {
			const xkb_keysym_t *syms;
			int n = xkb_keymap_key_get_syms_by_level(keymap, kc, 0,
				(xkb_level_index_t)level, &syms);
			int i;

			for (i = 0; i < n; i++) {
				if (syms[i] != want) {
					continue;
				}
				found_evdev = (int)kc - 8;
				need_shift = level > 0;
				goto found;
			}
		}
	}
found:
	if (found_evdev <= 0) {
		char text[8];
		if (xkb_keysym_to_utf8(want, text, sizeof(text)) > 0
				&& input_method_relay_commit_text(
					server.seat.input_method_relay, text)) {
			return;
		}
		wlr_log(WLR_DEBUG, "embed unicode U+%04X through Fcitx",
			codepoint);
		embed_send_fcitx_unicode(kb, codepoint);
		return;
	}
	shift_idx = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_SHIFT);
	shift_down = shift_idx != XKB_MOD_INVALID
		&& xkb_state_mod_index_is_active(kb->xkb_state, shift_idx,
			XKB_STATE_MODS_DEPRESSED);
	if (need_shift && !shift_down) {
		embed_send_key(EVDEV_LEFTSHIFT, true);
	} else if (!need_shift && shift_down) {
		embed_send_key(EVDEV_LEFTSHIFT, false);
	}
	embed_send_key((uint32_t)found_evdev, true);
	embed_send_key((uint32_t)found_evdev, false);
	if (need_shift && !shift_down) {
		embed_send_key(EVDEV_LEFTSHIFT, false);
	} else if (!need_shift && shift_down) {
		embed_send_key(EVDEV_LEFTSHIFT, true);
	}
}

int
anlabwc_embed_input_dispatch(int fd, uint32_t mask, void *data)
{
	(void)mask;
	(void)data;
	struct embed_msg msg;
	ssize_t n = read(fd, &msg, sizeof(msg));
	if (n != (ssize_t)sizeof(msg) || !server.embed.android) {
		return 0;
	}
	switch (msg.type) {
	case EMBED_CONTROLS_GEOMETRY:
		output_update_all_usable_areas(false);
		break;
	case EMBED_TOGGLE_FULLSCREEN:
		if (server.active_view) {
			view_set_fullscreen(server.active_view, !server.active_view->fullscreen);
		}
		break;
	case EMBED_RESTORE_WINDOWS: {
		struct view *view;
		wl_list_for_each(view, &server.views, link) {
			if (view->fullscreen) view_set_fullscreen(view, false);
			if (view->maximized != VIEW_AXIS_NONE) view_maximize(view, VIEW_AXIS_NONE);
		}
		break;
	}
	case EMBED_WINDOW_ORIENTATION: {
		char *app_id = (char *)msg.request;
		struct view *view;
		wl_list_for_each(view, &server.views, link) {
			if (!view->app_id || strcmp(view->app_id, app_id)
					|| view->host_orientation == msg.pressed) continue;
			view->host_orientation = msg.pressed;
			view_move_resize(view, view->host_orientation_box.width > 0
				? view->host_orientation_box : view->pending);
		}
		free(app_id);
		break;
	}
	case EMBED_WINDOW_ICON: {
		struct icon_request *request = (struct icon_request *)msg.request;
		scaled_icon_buffer_resolve(request->id, request->app_id, request->buffer);
		wlr_buffer_drop(&request->buffer->base);
		free(request->app_id);
		free(request);
		break;
	}
	case EMBED_DESKTOP_WINDOW: {
		struct desktop_request *request = (struct desktop_request *)msg.request;
		desktop_request_dispatch(request);
		sem_post(&request->done);
		desktop_request_release(request);
		break;
	}
	case EMBED_PTR_RELATIVE:
		wlr_android_pointer_relative(server.embed.android, msg.x, msg.y);
		if (msg.button && msg.pressed >= 0) {
			wlr_android_pointer_button(server.embed.android, msg.button, msg.pressed != 0);
		}
		cursor_set_visible(&server.seat, false);
		break;
	case EMBED_PTR_MOTION:
		wlr_android_pointer_motion(server.embed.android, msg.x, msg.y);
		cursor_set_visible(&server.seat, false);
		break;
	case EMBED_PTR_BUTTON:
		/* A synthetic motion on release starts titlebar drag bindings even
		 * when the finger did not move, consuming an ordinary button click.
		 * Compare against the seat so virtual-pointer motion is also honored.
		 */
		if (fabs(server.seat.cursor->x - msg.x) > 0.01
				|| fabs(server.seat.cursor->y - msg.y) > 0.01) {
			wlr_android_pointer_motion(server.embed.android, msg.x, msg.y);
		}
		wlr_android_pointer_button(server.embed.android, msg.button,
			msg.pressed != 0);
		cursor_set_visible(&server.seat, false);
		break;
	case EMBED_KEY:
		wlr_android_keyboard_key(server.embed.android, msg.keycode,
			msg.pressed != 0);
		break;
	case EMBED_AXIS:
		wlr_android_pointer_axis(server.embed.android, msg.x, msg.y);
		break;
	case EMBED_TOUCH:
		wlr_android_touch(server.embed.android, msg.pointer_id, msg.pressed, msg.x, msg.y);
		break;
	case EMBED_UNICODE:
		embed_send_unicode(msg.button);
		break;
	case EMBED_WINDOW: {
		struct window_request *request = (struct window_request *)msg.request;
		request->result = wlr_android_backend_set_window(server.embed.android,
			request->window, request->width, request->height) ? 0 : -1;
		sem_post(&request->done);
		window_request_release(request);
		break;
	}

	default:
		break;
	}
	return 0;
}

ANLABWC_API int
anlabwc_resolve_window_icon(uint64_t id, const char *app_id,
		const uint32_t *pixels, int width, int height)
{
	if (!app_id || !pixels || width <= 0 || height <= 0 || width > 256 || height > 256) return -EINVAL;
	struct icon_request *request = calloc(1, sizeof(*request));
	uint32_t *copy = malloc((size_t)width * height * sizeof(*copy));
	if (!request || !copy) { free(request); free(copy); return -ENOMEM; }
	request->app_id = strdup(app_id);
	if (!request->app_id) { free(request); free(copy); return -ENOMEM; }
	memcpy(copy, pixels, (size_t)width * height * sizeof(*copy));
	request->id = id;
	request->buffer = buffer_create_from_data(copy, width, height, width * sizeof(*copy));
	struct embed_msg msg = {.type = EMBED_WINDOW_ICON, .request = (uintptr_t)request};
	int result = send_msg(&msg);
	if (result < 0) {
		wlr_buffer_drop(&request->buffer->base);
		free(request->app_id);
		free(request);
	}
	return result;
}

int
anlabwc_window_request(uint64_t id, int action, char ***values, int *count)
{
	if (action < 0 || action > 4 || !values || !count) return -EINVAL;
	*values = NULL; *count = 0;
	struct desktop_request *request = calloc(1, sizeof(*request));
	if (!request) return -ENOMEM;
	if (sem_init(&request->done, 0, 0)) { free(request); return -errno; }
	atomic_init(&request->refs, 2);
	atomic_init(&request->cancelled, false);
	request->id = id; request->action = action;
	struct embed_msg msg = {.type = EMBED_DESKTOP_WINDOW, .request = (uintptr_t)request};
	int result = send_msg(&msg);
	if (result == 0) {
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 2;
		int rc;
		do { rc = sem_timedwait(&request->done, &deadline); } while (rc < 0 && errno == EINTR);
		if (rc == 0) {
			result = request->result;
			if (result == 0) {
				*values = request->values; *count = request->count;
				request->values = NULL; request->count = 0;
			}
		} else { atomic_store(&request->cancelled, true); result = -ETIMEDOUT; }
	} else desktop_request_release(request);
	desktop_request_release(request);
	return result;
}

ANLABWC_API int
anlabwc_restore_windows(void)
{
	struct embed_msg msg = {.type = EMBED_RESTORE_WINDOWS};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_window_orientation(const char *app_id, int axis)
{
	if (!app_id || axis < 0 || axis > 2) return -EINVAL;
	char *copy = strdup(app_id);
	if (!copy) return -ENOMEM;
	struct embed_msg msg = {.type = EMBED_WINDOW_ORIENTATION,
		.pressed = axis, .request = (uintptr_t)copy};
	int result = send_msg(&msg);
	if (result < 0) free(copy);
	return result;
}

ANLABWC_API void
anlabwc_configure_controls(int right_padding, void (*visibility)(int))
{
	controls_visibility = visibility;
	int previous = atomic_exchange_explicit(&controls_right_padding,
		MAX(0, right_padding), memory_order_relaxed);
	if (previous != MAX(0, right_padding) && running) {
		struct embed_msg msg = {.type = EMBED_CONTROLS_GEOMETRY};
		send_msg(&msg);
	}
}

ANLABWC_API int
anlabwc_toggle_fullscreen(void)
{
	struct embed_msg msg = {.type = EMBED_TOGGLE_FULLSCREEN};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_relative_pointer(float dx, float dy, int button, int pressed)
{
	if (!isfinite(dx) || !isfinite(dy)) {
		return -EINVAL;
	}
	struct embed_msg msg = {
		.type = EMBED_PTR_RELATIVE,
		.x = dx, .y = dy,
		.button = button > 0 ? (uint32_t)button : 0,
		.pressed = pressed,
	};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_pointer(float x, float y, int button, int pressed)
{
	struct embed_msg msg = {
		.type = pressed < 0 ? EMBED_PTR_MOTION : EMBED_PTR_BUTTON,
		.button = button > 0 ? (uint32_t)button : 0x110u,
		.pressed = pressed,
		.x = x,
		.y = y,
	};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_set_window(struct ANativeWindow *window, int width, int height)
{
	struct window_request *request = calloc(1, sizeof(*request));
	if (!request) return -1;
	if (sem_init(&request->done, 0, 0) != 0) { free(request); return -1; }
	atomic_init(&request->refs, 2);
	request->window = window;
	request->width = width;
	request->height = height;
	if (window) ANativeWindow_acquire(window);
	struct embed_msg msg = {.type=EMBED_WINDOW, .request=(uintptr_t)request};
	int result = -1;
	if (send_msg(&msg) == 0) {
		// Acknowledge EGL detachment before Android releases the old Surface.
		// The event-loop reference remains valid even if a stalled GPU times out.
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 5;
		int rc;
		do { rc = sem_timedwait(&request->done, &deadline); } while (rc < 0 && errno == EINTR);
		if (rc == 0) result = request->result;
	} else {
		window_request_release(request);
	}
	window_request_release(request);
	return result;
}

ANLABWC_API int
anlabwc_axis(float dx, float dy)
{
	struct embed_msg msg = {
		.type = EMBED_AXIS,
		.x = dx,
		.y = dy,
	};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_key(int evdev, int pressed)
{
	if (evdev <= 0) {
		return -1;
	}
	struct embed_msg msg = {
		.type = EMBED_KEY,
		.keycode = (uint32_t)evdev,
		.pressed = pressed,
	};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_touch(int id, int action, float x, float y)
{
	if (id < 0 || id >= 32 || action < 0 || action > 3) return -1;
	struct embed_msg msg = {
		.type = EMBED_TOUCH,
		.pointer_id = id,
		.pressed = action,
		.x = x,
		.y = y,
	};
	return send_msg(&msg);
}

ANLABWC_API int
anlabwc_unicode(uint32_t codepoint)
{
	if (codepoint == 0 || codepoint > 0x10FFFFu) {
		return -1;
	}
	struct embed_msg msg = {
		.type = EMBED_UNICODE,
		.button = codepoint,
	};
	return send_msg(&msg);
}

ANLABWC_API const char *
anlabwc_wayland_socket(void)
{
	return wayland_socket_path[0] ? wayland_socket_path : NULL;
}

ANLABWC_API void
anlabwc_request_stop(void)
{
	if (server.wl_display) {
		wl_display_terminate(server.wl_display);
	}
}

static void
write_embed_rc(const char *runtime_dir)
{
	char dir[700];
	char path[720];
	FILE *f;

	snprintf(dir, sizeof(dir), "%s/labwc", runtime_dir);
	if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
		wlr_log(WLR_ERROR, "mkdir %s: %s", dir, strerror(errno));
		return;
	}
	snprintf(path, sizeof(path), "%s/rc.xml", dir);
	f = fopen(path, "w");
	if (!f) {
		wlr_log(WLR_ERROR, "write %s: %s", path, strerror(errno));
		return;
	}
	fprintf(f,
		"<?xml version=\"1.0\"?>\n"
		"<labwc_config>\n"
		"  <core>\n"
		"    <decoration>server</decoration>\n"
		"    <xwaylandPersistence>yes</xwaylandPersistence>\n"
		"  </core>\n"
		"  <theme>\n"
		"    <font place=\"ActiveWindow\" name=\"sans\" size=\"%d\"/>\n"
		"    <font place=\"InactiveWindow\" name=\"sans\" size=\"%d\"/>\n"
		"    <titlebar>\n"
		"      <layout>%s</layout>\n"
		"      <showTitle>yes</showTitle>\n"
		"    </titlebar>\n"
		"  </theme>\n"
		"  <mouse>\n"
		"    <default />\n"
		"    <context name=\"Root\">\n"
		"      <mousebind button=\"Left\" action=\"Press\"><action name=\"None\"/></mousebind>\n"
		"      <mousebind button=\"Right\" action=\"Press\"><action name=\"None\"/></mousebind>\n"
		"      <mousebind button=\"Middle\" action=\"Press\"><action name=\"None\"/></mousebind>\n"
		"    </context>\n"
		"%s"
		"  </mouse>\n"
		"  <windowRules>\n"
		"    <windowRule identifier=\"io.taowen.arlinux.input-method\">\n"
		"      <action name=\"ToggleAlwaysOnTop\"/>\n"
		"    </windowRule>\n"
		"  </windowRules>\n"
		"</labwc_config>\n",
		ssd_spatial_style_enabled() ? 14 : 12,
		ssd_spatial_style_enabled() ? 14 : 12,
		ssd_spatial_style_enabled() ? ":close" : "menu:iconify,max,close",
		ssd_spatial_style_enabled()
			? "    <context name=\"Close\">\n"
			  "      <mousebind button=\"Left\" action=\"Drag\"><action name=\"Move\"/></mousebind>\n"
			  "    </context>\n"
			: "");
	fclose(f);
	wlr_log(WLR_INFO, "embed rc.xml %s", path);
}

ANLABWC_API int
anlabwc_run(struct ANativeWindow *window, int width, int height,
	const char *runtime_dir)
{
	if (!window || !runtime_dir || width <= 0 || height <= 0) {
		return -1;
	}

#ifdef __ANDROID__
	wlr_log_init(WLR_INFO, android_wlr_log);
#else
	wlr_log_init(WLR_INFO, NULL);
#endif

	server.wlr_version = _LAB_CALC_WLR_VERSION_NUM(
		wlr_version_get_major(),
		wlr_version_get_minor(),
		wlr_version_get_micro()
	);

	setenv("XDG_RUNTIME_DIR", runtime_dir, 1);
	setenv("HOME", runtime_dir, 1);
	setenv("XDG_CONFIG_HOME", runtime_dir, 1);
	setenv("XDG_DATA_HOME", decoration_config[0] ? decoration_config : runtime_dir, 1);
	setenv("XDG_SESSION_TYPE", "wayland", 1);
	setenv("XDG_CURRENT_DESKTOP", "wlroots:labwc", 1);

	char xkb[512];
	snprintf(xkb, sizeof(xkb), "%s", runtime_dir);
	char *slash = strrchr(xkb, '/');
	if (slash) {
		snprintf(slash + 1, sizeof(xkb) - (size_t)(slash + 1 - xkb), "xkb");
	} else {
		snprintf(xkb, sizeof(xkb), "xkb");
	}
	setenv("XKB_CONFIG_ROOT", xkb, 1);

	char cache[600];
	snprintf(cache, sizeof(cache), "%s/cache", runtime_dir);
	if (mkdir(cache, 0700) < 0 && errno != EEXIST) {
		wlr_log(WLR_ERROR, "mkdir %s: %s", cache, strerror(errno));
	}
	setenv("XDG_CACHE_HOME", cache, 1);

	char fonts_dir[600];
	snprintf(fonts_dir, sizeof(fonts_dir), "%s/fonts", runtime_dir);
	if (mkdir(fonts_dir, 0700) < 0 && errno != EEXIST) {
		wlr_log(WLR_ERROR, "mkdir %s: %s", fonts_dir, strerror(errno));
	} else {
		char fc_cache[600];
		snprintf(fc_cache, sizeof(fc_cache), "%s/fontconfig", cache);
		if (mkdir(fc_cache, 0700) < 0 && errno != EEXIST) {
			wlr_log(WLR_ERROR, "mkdir %s: %s", fc_cache, strerror(errno));
		}
		char fonts_conf[700];
		snprintf(fonts_conf, sizeof(fonts_conf), "%s/fonts.conf", fonts_dir);
		FILE *fc = fopen(fonts_conf, "w");
		if (fc) {
			fprintf(fc,
				"<?xml version=\"1.0\"?>\n"
				"<fontconfig>\n"
				"  <dir>/system/fonts</dir>\n"
				"  <cachedir>%s</cachedir>\n"
				"  <alias>\n"
				"    <family>sans</family>\n"
				"    <prefer>\n"
				"      <family>Roboto</family>\n"
				"      <family>Noto Sans</family>\n"
				"      <family>MiSans</family>\n"
				"      <family>sans-serif</family>\n"
				"    </prefer>\n"
				"  </alias>\n"
				"  <alias>\n"
				"    <family>sans-serif</family>\n"
				"    <prefer>\n"
				"      <family>Roboto</family>\n"
				"      <family>Noto Sans</family>\n"
				"    </prefer>\n"
				"  </alias>\n"
				"</fontconfig>\n",
				fc_cache);
			fclose(fc);
			setenv("FONTCONFIG_PATH", fonts_dir, 1);
			setenv("FONTCONFIG_FILE", "fonts.conf", 1);
			wlr_log(WLR_INFO, "fontconfig %s (cache %s)",
				fonts_conf, fc_cache);
		} else {
			wlr_log(WLR_ERROR, "write %s: %s", fonts_conf,
				strerror(errno));
		}
	}

	char stale[600];
	snprintf(stale, sizeof(stale), "%s/wayland-0", runtime_dir);
	unlink(stale);
	snprintf(stale, sizeof(stale), "%s/wayland-0.lock", runtime_dir);
	unlink(stale);
	snprintf(wayland_socket_path, sizeof(wayland_socket_path),
		"%s/wayland-0", runtime_dir);

	int fds[2];
	if (pipe(fds) < 0) {
		wlr_log_errno(WLR_ERROR, "embed input pipe");
		return -1;
	}
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	server.embed.native_window = window;
	server.embed.width = width;
	server.embed.height = height;
	server.embed.input_rd = fds[0];
	server.embed.input_wr = fds[1];
	server.embed.android = NULL;

	if (decoration_config[0]) {
		rc.config_dir = decoration_config;
	} else {
		write_embed_rc(runtime_dir);
	}
	session_environment_init();
	rcxml_read(rc.config_file);

	char pid[32];
	snprintf(pid, sizeof(pid), "%d", getpid());
	setenv("LABWC_PID", pid, 1);
	setenv("LABWC_VER", LABWC_VERSION, 1);

	if (string_null_or_empty(server.title_fmt)) {
		server.title_fmt = "anlabwc";
	}

	increase_nofile_limit();
	server_init();
	anlabwc_appmenu_init(server.wl_display);
	wl_global_create(server.wl_display, &arlinux_window_manager_v1_interface,
		3, NULL, window_policy_bind);
	server_start();
	embed_cursor_init();

	struct theme theme = { 0 };
	theme_init(&theme, rc.theme_name);
	rc.theme = &theme;
	menu_init();

	running = true;
	if (ready_callback) ready_callback();
	wlr_log(WLR_INFO, "anlabwc running on %s (%dx%d)",
		wayland_socket_path, width, height);
	wl_display_run(server.wl_display);
	running = false;

	menu_finish();
	theme_finish(&theme);
	rcxml_finish();
	font_finish();
	server_finish();

	if (server.embed.input_rd >= 0) {
		close(server.embed.input_rd);
		server.embed.input_rd = -1;
	}
	if (server.embed.input_wr >= 0) {
		close(server.embed.input_wr);
		server.embed.input_wr = -1;
	}
	wayland_socket_path[0] = '\0';
	memset(&server, 0, sizeof(server));
	server.embed.input_rd = -1;
	server.embed.input_wr = -1;
	return 0;
}
