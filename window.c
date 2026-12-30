// window.c: which window you were in when the dictation began, and back to it when it is over: another may have
// come to the front meanwhile. By KWin's org_kde_plasma_window_management, which it gives only to a program whose
// .desktop file asks for it (X-KDE-Wayland-Interfaces). Each question has a connection of its own, not kept.
#define _GNU_SOURCE
#include "dictate.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

#include "plasma-window-management.h"

#define ACTIVE ORG_KDE_PLASMA_WINDOW_MANAGEMENT_STATE_ACTIVE

typedef struct window {
    struct window *next;
    struct org_kde_plasma_window *w;
    char *uuid;
    uint32_t state;
    int gone;
} window;

typedef struct {
    struct wl_display *dpy;
    struct org_kde_plasma_window_management *wm;
    window *all;
} desk;

static void state_changed(void *d, struct org_kde_plasma_window *w, uint32_t flags) { (void)w, ((window *)d)->state = flags; }
static void unmapped(void *d, struct org_kde_plasma_window *w) { (void)w, ((window *)d)->gone = 1; }

// The other events say nothing to us, but each must have somebody.
#define NOTHING(name, ...) static void name(void *d, struct org_kde_plasma_window *w, ##__VA_ARGS__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
NOTHING(text_event, const char *s) {}
NOTHING(two_texts, const char *s, const char *t) {}
NOTHING(plain_event) {}
NOTHING(number_event, uint32_t n) {}
NOTHING(int_event, int32_t n) {}
NOTHING(window_event, struct org_kde_plasma_window *p) {}
NOTHING(place_event, int32_t x, int32_t y, uint32_t cx, uint32_t cy) {}
static void m_show(void *d, struct org_kde_plasma_window_management *m, uint32_t s) {}
static void m_window(void *d, struct org_kde_plasma_window_management *m, uint32_t id) {}
static void m_order(void *d, struct org_kde_plasma_window_management *m, struct wl_array *a) {}
static void m_order_uuid(void *d, struct org_kde_plasma_window_management *m, const char *s) {}
#pragma GCC diagnostic pop

static const struct org_kde_plasma_window_listener window_listener = {
    .title_changed = text_event, .app_id_changed = text_event, .state_changed = state_changed,
    .virtual_desktop_changed = int_event, .themed_icon_name_changed = text_event, .unmapped = unmapped,
    .initial_state = plain_event, .parent_window = window_event, .geometry = place_event, .icon_changed = plain_event,
    .pid_changed = number_event, .virtual_desktop_entered = text_event, .virtual_desktop_left = text_event,
    .application_menu = two_texts,
};

static void m_window_uuid(void *d, struct org_kde_plasma_window_management *m, uint32_t id, const char *uuid) {
    (void)id;
    desk *k = d;
    window *x = calloc(1, sizeof *x);
    x->uuid = strdup(uuid);
    x->w = org_kde_plasma_window_management_get_window_by_uuid(m, uuid);
    org_kde_plasma_window_add_listener(x->w, &window_listener, x);
    x->next = k->all;
    k->all = x;
}
static const struct org_kde_plasma_window_management_listener wm_listener = {
    .show_desktop_changed = m_show, .window = m_window, .stacking_order_changed = m_order,
    .stacking_order_uuid_changed = m_order_uuid, .window_with_uuid = m_window_uuid,
};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
    desk *k = d;
    if (strcmp(iface, org_kde_plasma_window_management_interface.name) || v < 13) return;
    k->wm = wl_registry_bind(r, name, &org_kde_plasma_window_management_interface, 13); // the first with uuids to all
    org_kde_plasma_window_management_add_listener(k->wm, &wm_listener, k);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d, (void)r, (void)n; }
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void leave(desk *k) {
    for (window *x = k->all, *next; x; x = next) {
        next = x->next;
        org_kde_plasma_window_destroy(x->w);
        free(x->uuid);
        free(x);
    }
    if (k->dpy) wl_display_disconnect(k->dpy);
}

// look connects and learns of the windows; 0 where that is not to be had.
static int look(desk *k) {
    *k = (desk){0};
    if (!(k->dpy = wl_display_connect(NULL))) return 0;
    wl_registry_add_listener(wl_display_get_registry(k->dpy), &registry_listener, k);
    for (int i = 0; i < 3; i++) // the globals, the windows, their states
        if (wl_display_roundtrip(k->dpy) < 0) return 0;
    return k->wm != NULL;
}

char *window_now(void) {
    desk k;
    char *uuid = NULL;
    if (look(&k))
        for (window *x = k.all; x && !uuid; x = x->next)
            if (x->state & ACTIVE) uuid = strdup(x->uuid);
    leave(&k);
    return uuid;
}

int window_back(const char *uuid) {
    desk k;
    window *x = NULL;
    if (look(&k))
        for (x = k.all; x && strcmp(x->uuid, uuid); x = x->next) {}
    if (x && !(x->state & ACTIVE)) org_kde_plasma_window_set_state(x->w, ACTIVE, ACTIVE);
    for (double end = now() + 1; x && !x->gone && !(x->state & ACTIVE);) {
        int ms = (int)((end - now()) * 1000);
        struct pollfd f = {wl_display_get_fd(k.dpy), POLLIN, 0};
        if (wl_display_dispatch_pending(k.dpy) < 0) break;
        if (x->gone || x->state & ACTIVE) break;
        wl_display_flush(k.dpy);
        if (ms <= 0 || (poll(&f, 1, ms) < 0 && errno != EINTR)) break;
        if (f.revents && wl_display_dispatch(k.dpy) < 0) break;
    }
    int there = x && !x->gone && (x->state & ACTIVE);
    leave(&k);
    return there;
}
