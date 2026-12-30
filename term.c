// The terminal: the dot and the status, then the text as it is so far.
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include "dictate.h"

static struct termios saved;
static int raw;
static char *st, *body;
static int on, failed;

static void draw(void) {
    printf("\x1b[H\x1b[2J%s \x1b[2m%s\x1b[0m\n\n", on ? "\x1b[32m●\x1b[0m" : "\x1b[2m●\x1b[0m", st ? st : "");
    if (body && *body) printf(failed ? "\x1b[31m%s\x1b[0m\n" : "%s\n", body);
    fflush(stdout);
}

// open turns off line buffering and echo (keys arrive one by one), keeping Ctrl+C.
static int t_open(char **err) {
    if (tcgetattr(0, &saved) < 0) {
        *err = fmt(T("dictate -t needs a terminal", "το dictate -t θέλει τερματικό"));
        return -1;
    }
    struct termios t = saved;
    t.c_lflag &= ~(ICANON | ECHO);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &t);
    raw = 1;
    return 0;
}

static void set(char **dst, const char *s) {
    free(*dst);
    *dst = strdup(s);
}
static void t_status(const char *s) {
    set(&st, s);
    draw();
}
static void t_listening(int v) {
    on = v;
    draw();
}
static void t_text(const char *s, size_t over, int error) {
    (void)over;
    set(&body, s);
    failed = error;
    draw();
}
static int t_fd(void) { return 0; }
static void t_before_poll(void) {}

static int t_after_poll(short revents) {
    if (!(revents & (POLLIN | POLLHUP))) return KEY_NONE;
    char c;
    if (read(0, &c, 1) != 1) return KEY_GONE;
    return c == 0x1b ? KEY_ESC : (c == '\r' || c == '\n') ? KEY_ENTER : KEY_NONE;
}

static void t_close(void) {
    if (raw) tcsetattr(0, TCSANOW, &saved);
    raw = 0;
}

static void t_commit(void) {}
static char *t_result(void) { return strdup(body && !failed ? body : ""); }

static int t_done(const char *text, int enter) {
    (void)enter;
    t_status(T("Text:", "Κείμενο:"));
    t_text(text, 0, 0);
    copy_clipboard(text);
    printf(T("\x1b[2m(and in the clipboard)\x1b[0m\n", "\x1b[2m(και στο πρόχειρο)\x1b[0m\n"));
    return 0;
}

const view term_view = {t_open, t_status, t_listening, t_text, t_fd, t_before_poll, t_after_poll,
                        t_commit, t_result, t_close, t_done, NULL};
