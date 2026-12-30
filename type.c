// type.c: gives the text to the focused window, by libei on a session of the xdg-desktop-portal's
// RemoteDesktop interface. The compositor (KWin since 6.8) hands a field the whole text at once, as
// from an input method, so neither the keyboard's layout nor the clipboard has a part in it. The
// permission is asked once; the portal's restore token, kept in a file, lets later sessions start
// without asking. The service (dictate --typist) keeps one session open for the whole login.
#define _GNU_SOURCE
#include "dictate.h"

#include <errno.h>
#include <fcntl.h>
#include <libei.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define DEST "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define RD "org.freedesktop.portal.RemoteDesktop"

typedef struct {
    int done;
    unsigned code;
    char *session, *token;
} answer;

static int on_response(sd_bus_message *m, void *ud, sd_bus_error *e) {
    (void)e;
    answer *a = ud;
    if (sd_bus_message_read(m, "u", &a->code) < 0) a->code = 2;
    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *k;
            sd_bus_message_read(m, "s", &k);
            if (!strcmp(k, "session_handle") || !strcmp(k, "restore_token")) {
                const char *v;
                if (sd_bus_message_enter_container(m, 'v', "s") >= 0) {
                    sd_bus_message_read(m, "s", &v);
                    sd_bus_message_exit_container(m);
                    char **dst = !strcmp(k, "session_handle") ? &a->session : &a->token;
                    free(*dst);
                    *dst = strdup(v);
                } else sd_bus_message_skip(m, "v");
            } else sd_bus_message_skip(m, "v");
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    a->done = 1;
    return 0;
}

// request calls a portal method that answers through a Request object, and waits for it.
// The match on the request's path is made before the call, so the answer cannot be missed.
static int request(sd_bus *bus, const char *method, const char *session, const char *tok,
                   unsigned persist, const char *restore, answer *a, char **err) {
    static int n;
    const char *me;
    sd_bus_get_unique_name(bus, &me);
    char *sender = strdup(me + 1);
    for (char *c = sender; *c; c++)
        if (*c == '.') *c = '_';
    char *handle = fmt("dictate%d_%d", getpid(), ++n);
    char *rpath = fmt(PATH "/request/%s/%s", sender, handle);
    free(sender);
    sd_bus_slot *slot = NULL;
    int r = sd_bus_match_signal(bus, &slot, DEST, rpath, "org.freedesktop.portal.Request", "Response",
                                on_response, a);
    free(rpath);
    sd_bus_message *m = NULL, *reply = NULL;
    sd_bus_error e = SD_BUS_ERROR_NULL;
    if (r >= 0) r = sd_bus_message_new_method_call(bus, &m, DEST, PATH, RD, method);
    if (r >= 0 && session) r = sd_bus_message_append(m, "o", session);
    if (r >= 0 && !strcmp(method, "Start")) r = sd_bus_message_append(m, "s", "");
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = sd_bus_message_append(m, "{sv}", "handle_token", "s", handle);
    if (r >= 0 && tok) r = sd_bus_message_append(m, "{sv}", "session_handle_token", "s", tok);
    if (r >= 0 && persist) {
        r = sd_bus_message_append(m, "{sv}", "types", "u", 1u); // the keyboard
        if (r >= 0) r = sd_bus_message_append(m, "{sv}", "persist_mode", "u", persist);
        if (r >= 0 && restore && *restore) r = sd_bus_message_append(m, "{sv}", "restore_token", "s", restore);
    }
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r >= 0) r = sd_bus_call(bus, m, 0, &e, &reply);
    free(handle);
    if (r < 0) {
        *err = fmt("RemoteDesktop.%s: %s", method, e.message ? e.message : strerror(-r));
        goto out;
    }
    // wait for the answer: the first time there is a dialog for the person to answer
    while (!a->done) {
        r = sd_bus_process(bus, NULL);
        if (r < 0) {
            *err = fmt("RemoteDesktop.%s: %s", method, strerror(-r));
            goto out;
        }
        if (r == 0) sd_bus_wait(bus, UINT64_MAX);
    }
    if (a->code != 0) {
        *err = a->code == 1 ? strdup(T("The permission to type was not given", "Η άδεια για πληκτρολόγηση δεν δόθηκε"))
                            : fmt(T("RemoteDesktop.%s failed", "RemoteDesktop.%s απέτυχε"), method);
        r = -1;
    }
out:
    sd_bus_error_free(&e);
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_slot_unref(slot);
    return r < 0 ? -1 : 0;
}

static char *read_token(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[512] = "";
    char *ok = fgets(line, sizeof line, f);
    fclose(f);
    if (!ok) return NULL;
    trim(line);
    return *line ? strdup(line) : NULL;
}

static void save_token(const char *path, const char *tok) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", tok);
    fclose(f);
}

// step is the length of the UTF-8 character at s.
static size_t step(const char *s) {
    size_t n = 1;
    while (((unsigned char)s[n] & 0xc0) == 0x80) n++;
    return n;
}

// A connection to the portal with a RemoteDesktop session that can type.
typedef struct {
    sd_bus *bus;
    sd_bus_slot *closed_slot;
    char *session;
    int closed; // the portal ended the session (revoked, or the portal restarted)
    struct ei *ei;
    struct ei_device *dev; // what takes text, once the compositor gave it
    int ready, pongs;
} portal;

static int on_closed(sd_bus_message *m, void *ud, sd_bus_error *e) {
    (void)m, (void)e;
    ((portal *)ud)->closed = 1;
    return 0;
}

// events takes what the compositor said.
static void events(portal *p) {
    ei_dispatch(p->ei);
    for (struct ei_event *e; (e = ei_get_event(p->ei)); ei_event_unref(e)) {
        switch (ei_event_get_type(e)) {
        case EI_EVENT_SEAT_ADDED: ei_seat_bind_capabilities(ei_event_get_seat(e), EI_DEVICE_CAP_TEXT, NULL); break;
        case EI_EVENT_DEVICE_ADDED:
            if (!p->dev && ei_device_has_capability(ei_event_get_device(e), EI_DEVICE_CAP_TEXT))
                p->dev = ei_device_ref(ei_event_get_device(e));
            break;
        case EI_EVENT_DEVICE_RESUMED:
            if (ei_event_get_device(e) == p->dev) p->ready = 1;
            break;
        case EI_EVENT_DEVICE_PAUSED:
            if (ei_event_get_device(e) == p->dev) p->ready = 0;
            break;
        case EI_EVENT_DEVICE_REMOVED:
            if (ei_event_get_device(e) == p->dev) p->closed = 1;
            break;
        case EI_EVENT_DISCONNECT: p->closed = 1; break;
        case EI_EVENT_PONG: p->pongs++; break;
        default: break;
        }
    }
}

static double seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

// until waits for *what to become at least n, two seconds at most; 0 if it did.
static int until(portal *p, const int *what, int n) {
    for (double end = seconds() + 2; !p->closed && *what < n;) {
        int ms = (int)((end - seconds()) * 1000);
        struct pollfd f = {ei_get_fd(p->ei), POLLIN, 0};
        if (ms <= 0 || (poll(&f, 1, ms) < 0 && errno != EINTR)) break;
        events(p);
    }
    return !p->closed && *what >= n ? 0 : -1;
}

// ei_open speaks libei on fd (which becomes its own), until there is a device that takes text.
static int ei_open(portal *p, int fd, char **err) {
    p->ei = ei_new_sender(NULL);
    ei_configure_name(p->ei, "dictate");
    if (ei_setup_backend_fd(p->ei, fd) == 0 && until(p, &p->ready, 1) == 0) return 0;
    *err = strdup(T("The system does not take a whole text (KDE Plasma 6.8 or newer is needed)", "Το σύστημα δεν δέχεται ολόκληρο κείμενο (χρειάζεται KDE Plasma 6.8 ή νεότερο)"));
    return -1;
}

static void portal_close(portal *p) {
    if (p->dev) ei_device_unref(p->dev);
    if (p->ei) ei_unref(p->ei);
    if (p->bus && p->session && !p->closed)
        sd_bus_call_method(p->bus, DEST, p->session, "org.freedesktop.portal.Session", "Close", NULL, NULL, "");
    sd_bus_slot_unref(p->closed_slot);
    free(p->session);
    if (p->bus) sd_bus_flush_close_unref(p->bus);
    *p = (portal){0};
}

// portal_open connects and starts a session. With register, the connection first tells the portal
// it is the app "dictate" (as the window, which runs from dictate.desktop), so that a service
// shares the window's permission.
static int portal_open(portal *p, int register_app, const char *token_path, char **err) {
    *p = (portal){0};
    if (sd_bus_open_user(&p->bus) < 0) {
        *err = strdup(T("The session bus was not found", "Δεν βρέθηκε το session bus"));
        return -1;
    }
    if (register_app)
        sd_bus_call_method(p->bus, DEST, PATH, "org.freedesktop.host.portal.Registry", "Register", NULL, NULL,
                           "sa{sv}", "dictate", 0);
    answer a = {0}, b = {0}, c = {0};
    char *restore = read_token(token_path);
    int ok = request(p->bus, "CreateSession", NULL, "dictate", 0, NULL, &a, err) == 0 && a.session;
    if (ok) {
        p->session = a.session;
        a.session = NULL;
        sd_bus_match_signal(p->bus, &p->closed_slot, DEST, p->session, "org.freedesktop.portal.Session", "Closed",
                            on_closed, p);
        ok = request(p->bus, "SelectDevices", p->session, NULL, 2, restore, &b, err) == 0; // 2: until revoked
    }
    if (ok) ok = request(p->bus, "Start", p->session, NULL, 0, NULL, &c, err) == 0;
    if (ok && c.token) save_token(token_path, c.token); // a token is good once: the next is kept
    free(a.session), free(a.token), free(b.session), free(b.token), free(c.session), free(c.token);
    free(restore);
    if (ok) {
        sd_bus_error e = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL;
        int fd = -1;
        int r = sd_bus_call_method(p->bus, DEST, PATH, RD, "ConnectToEIS", &e, &m, "oa{sv}", p->session, 0);
        if (r >= 0) r = sd_bus_message_read(m, "h", &fd);
        if (r >= 0) fd = fcntl(fd, F_DUPFD_CLOEXEC, 3); // the message has its own
        if (r < 0 || fd < 0) *err = fmt("RemoteDesktop.ConnectToEIS: %s", e.message ? e.message : strerror(r < 0 ? -r : errno));
        ok = r >= 0 && fd >= 0 && ei_open(p, fd, err) == 0;
        sd_bus_error_free(&e);
        sd_bus_message_unref(m);
    }
    if (!ok) {
        if (!*err) *err = strdup(T("RemoteDesktop: no session was given", "RemoteDesktop: δεν δόθηκε session"));
        portal_close(p);
        return -1;
    }
    return 0;
}

// in_field: the caret is in a field that takes text, by KWin.
static int in_field(sd_bus *bus) {
    int yes = 0;
    sd_bus_get_property_trivial(bus, "org.kde.KWin", "/VirtualKeyboard", "org.kde.kwin.VirtualKeyboard", "active", NULL,
                                'b', &yes);
    return yes;
}

// give sends the first n bytes of s, or Enter where s is NULL, and waits until the compositor has them.
static int give(portal *p, const char *s, size_t n) {
    if (s) ei_device_text_utf8_with_length(p->dev, s, n);
    else ei_device_text_keysym(p->dev, 0xff0d, true);
    ei_device_frame(p->dev, ei_now(p->ei));
    if (!s) {
        ei_device_text_keysym(p->dev, 0xff0d, false);
        ei_device_frame(p->dev, ei_now(p->ei));
    }
    struct ei_ping *ping = ei_new_ping(p->ei);
    int before = p->pongs;
    ei_ping(ping);
    ei_ping_unref(ping);
    return until(p, &p->pongs, before + 1);
}

enum { PIECE = 250 }; // bytes; libei takes at most 255 at once, with its own

// portal_type: 0, -1 when nothing was given (another session may do), or -2.
// Without a field that takes text (in a program of X11, say) nothing is typed: KWin would do it letter by letter,
// and for each that is not in the active layout it would send every program a keyboard made for that letter, and
// then the usual one again. Hundreds of them at once passed the system's limit of descriptors on their way, and
// the desktop went down; and programs of X11 lost those letters anyhow.
static int portal_type(portal *p, const char *text, int enter, char **err) {
    if (p->closed || until(p, &p->ready, 1) < 0) {
        *err = strdup(T("The system closed the connection for typing", "Το σύστημα έκλεισε τη σύνδεση για την πληκτρολόγηση"));
        return -1;
    }
    int field = in_field(p->bus);
    for (int i = 0; !field && i < 20; i++) { // the field you were in says so a moment after its window is in front again
        usleep(20000);
        field = in_field(p->bus);
    }
    if (!field) {
        *err = strdup(T("The window has no field that takes a whole text", "Το παράθυρο δεν έχει πεδίο που να δέχεται ολόκληρο κείμενο"));
        return -2;
    }
    static uint32_t sequence;
    ei_device_start_emulating(p->dev, ++sequence);
    int r = 0;
    for (const char *s = text; *s && r == 0;) {
        size_t n = step(s);
        while (s[n] && n + step(s + n) <= PIECE) n += step(s + n);
        r = give(p, s, n);
        s += n;
    }
    if (r == 0 && enter) {
        // A program of the terminal that is busy for a moment reads the text and the Enter together, takes them for something
        // pasted, and makes a new line of the Enter. After 30 ms it was so with one that has a prompt, for a text of 400 letters.
        usleep(300000);
        r = give(p, NULL, 0);
    }
    ei_device_stop_emulating(p->dev);
    ei_dispatch(p->ei);
    if (r == 0) return 0;
    *err = strdup(T("The text may not have been written whole", "Το κείμενο ίσως δεν γράφτηκε ολόκληρο")); // and is not given again: it would be there twice
    return -2;
}

// type_text types on a session of its own, opened and closed around it.
int type_text(const char *text, int enter, const char *token_path, char **err) {
    portal p;
    if (portal_open(&p, 0, token_path, err) < 0) return -1;
    int r = portal_type(&p, text, enter, err);
    portal_close(&p);
    return r;
}

// ---- the service: one session for the whole login, from the first text on, so that KDE says
// "remote control started" once, not at every dictation. The window hands it the text through a socket: a byte '1' (and
// then Enter) or '0', then the text; it answers "ok" or the error.

static void drain(portal *p) {
    if (p->bus)
        while (sd_bus_process(p->bus, NULL) > 0) {}
    if (p->ei) events(p);
}

static void serve_one(int c, portal *p, const char *token_path) {
    struct timeval tv = {5, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    buf in = {0};
    char tmp[4096];
    ssize_t n;
    while ((n = read(c, tmp, sizeof tmp)) > 0) buf_add(&in, tmp, n);
    char *err = NULL;
    int r = -1;
    tongue_load(); // it may have been chosen since the login
    if (in.n >= 1) {
        for (int attempt = 0; attempt < 2 && r == -1; attempt++) {
            drain(p);
            if (p->bus && p->closed) portal_close(p);
            if (!p->bus && portal_open(p, 1, token_path, &err) < 0) break;
            free(err);
            err = NULL;
            r = portal_type(p, in.p + 1, in.p[0] == '1', &err);
            if (r == -1) portal_close(p); // a new session for the second attempt
        }
    }
    char *reply = r == 0 ? strdup("ok") : fmt("%s", err ? err : T("an empty request", "άδειο αίτημα"));
    if (write(c, reply, strlen(reply)) < 0) {}
    if (r < 0) fprintf(stderr, "dictate --typist: %s\n", reply);
    free(reply);
    free(err);
    buf_free(&in);
    close(c);
}

// notice tells the person, by the desktop's own notices and without a sound.
void notice(const char *title, const char *text) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) >= 0)
        sd_bus_call_method(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                           "org.freedesktop.Notifications", "Notify", NULL, NULL, "susssasa{sv}i", "dictate", 0u, "dictate",
                           title, text, 0, 1, "suppress-sound", "b", 1, 10000);
    sd_bus_flush_close_unref(bus);
}

int typist(const char *sock_path, const char *token_path) {
    int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    unlink(sock_path);
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) < 0 || listen(l, 4) < 0) {
        fprintf(stderr, "dictate --typist: %s: %s\n", sock_path, strerror(errno));
        return 1;
    }
    chmod(sock_path, 0600);
    portal p = {0}; // opened at the first text, so that KDE's notice comes when dictate first types
    for (;;) {
        struct pollfd fds[3] = {{l, POLLIN, 0}, {p.bus ? sd_bus_get_fd(p.bus) : -1, POLLIN, 0},
                                {p.ei ? ei_get_fd(p.ei) : -1, POLLIN, 0}};
        if (poll(fds, 3, -1) < 0 && errno != EINTR) return 1;
        if (fds[1].revents || fds[2].revents) drain(&p);
        if (p.closed) portal_close(&p); // the next text opens another
        if (fds[0].revents & POLLIN) {
            int c = accept4(l, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) serve_one(c, &p, token_path);
        }
    }
}

// type_by_typist hands the text to the service; -2 if it is not running.
int type_by_typist(const char *sock_path, const char *text, int enter, char **err) {
    int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    if (c < 0 || connect(c, (struct sockaddr *)&a, sizeof a) < 0) {
        if (c >= 0) close(c);
        return -2;
    }
    buf out = {0};
    buf_add(&out, enter ? "1" : "0", 1);
    buf_str(&out, text);
    int ok = write(c, out.p, out.n) == (ssize_t)out.n;
    buf_free(&out);
    shutdown(c, SHUT_WR);
    buf in = {0};
    char tmp[1024];
    ssize_t n;
    while (ok && (n = read(c, tmp, sizeof tmp)) > 0) buf_add(&in, tmp, n);
    close(c);
    int r = ok && in.p && !strcmp(in.p, "ok") ? 0 : -1;
    if (r < 0) *err = strdup(in.p ? in.p : T("the service did not answer", "η υπηρεσία δεν απάντησε"));
    buf_free(&in);
    return r;
}
