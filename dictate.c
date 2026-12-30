// dictate: local dictation. This is its window (or terminal); the model is dictate-server's (server/).
//
//   dictate             a small window shows the text while you speak; Enter (or dictate again)
//                       types it into the window you were in, Esc cancels
//   dictate -t          the same in the terminal; the text is printed and copied
//   dictate FILE        transcribe an audio file (anything ffmpeg reads)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "dictate.h"

static const char usage_en[] =
    "Local dictation.\n"
    "  dictate              a window with the text while you speak: Enter (or dictate again) types it\n"
    "                       into the window you were in and presses Enter, Ctrl+Enter without Enter, Esc cancels.\n"
    "                       Click in the text: what you say goes there. Select: what you say replaces it.\n"
    "  dictate -t           the same in the terminal: the text is printed and copied\n"
    "  dictate FILE         transcribe an audio file (anything ffmpeg reads)\n"
    "  dictate --no-history the dictation is not written to ~/.local/share/dictate/history.log\n"
    "  dictate --typist     a service that keeps the connection with the portal open for the whole login,\n"
    "                       so that KDE asks once (dictate-typist.service)\n"
    "Languages and words: http://127.0.0.1:8611/admin\n"
    "Variables: DICTATE_KEEP=1 keeps the audio in samples/.\n";
static const char usage_el[] =
    "Τοπική υπαγόρευση.\n"
    "  dictate              παράθυρο με το κείμενο όσο μιλάς: Enter (ή ξανά dictate) το γράφει\n"
    "                       στο παράθυρο όπου ήσουν και πατά Enter, Ctrl+Enter χωρίς Enter, Esc ακύρωση.\n"
    "                       Κλικ στο κείμενο: ό,τι πεις μπαίνει εκεί. Επιλογή: ό,τι πεις την αντικαθιστά.\n"
    "  dictate -t           το ίδιο στο τερματικό: το κείμενο τυπώνεται και μπαίνει στο πρόχειρο\n"
    "  dictate ΑΡΧΕΙΟ       μεταγραφή ενός αρχείου ήχου (ό,τι διαβάζει το ffmpeg)\n"
    "  dictate --no-history χωρίς ιστορικό: η υπαγόρευση δεν γράφεται στο ~/.local/share/dictate/history.log\n"
    "  dictate --typist     υπηρεσία που κρατά ανοιχτή τη σύνδεση με το portal για όλο το login,\n"
    "                       ώστε το KDE να ειδοποιεί μία φορά (dictate-typist.service)\n"
    "Γλώσσες και λέξεις: http://127.0.0.1:8611/admin\n"
    "Μεταβλητές: DICTATE_KEEP=1 κρατά τον ήχο στο samples/.\n";

#define REFRESH_MS 1000                  // how often the text is refreshed while you speak
#define MIN_FIRST (BYTES_PER_SEC * 3 / 2) // with less audio a model tends to invent text
#define START_TIMEOUT 2.0                 // seconds to wait for the microphone's first audio

#define ERR_SERVER T("dictate-server does not answer (systemctl --user status dictate-server.socket).", "Ο dictate-server δεν απαντά (systemctl --user status dictate-server.socket).")

// ---- settings ----

static struct {
    char *conf, *data, *run, *url;
    int keep, no_history;
} E;

static char *path(const char *dir, const char *name) { return fmt("%s/%s", dir, name); }

static void load_settings(void) {
    const char *home = getenv("HOME"), *x;
    E.conf = (x = getenv("XDG_CONFIG_HOME")) && *x ? path(x, "dictate") : fmt("%s/.config/dictate", home);
    E.data = fmt("%s/.local/share/dictate", home);
    E.run = (x = getenv("XDG_RUNTIME_DIR")) && *x ? path(x, "dictate") : strdup("/tmp/dictate");
    E.url = (x = getenv("DICTATE_URL")) && *x ? strdup(x) : strdup("http://127.0.0.1:8611");
    E.keep = (x = getenv("DICTATE_KEEP")) && strcmp(x, "1") == 0;
    mkdir(E.conf, 0755);
    mkdir(E.data, 0755);
    mkdir(E.run, 0700);
}

// ---- the desktop ----

// mic_name describes the default input; NULL and *err if there is none.
static char *mic_name(char **err) {
    buf out = {0};
    char *a1[] = {"pactl", "get-default-source", NULL};
    int st = run(a1, NULL, 0, &out);
    char *src = out.p ? out.p : strdup("");
    if (src) trim(src);
    size_t n = strlen(src);
    if (st != 0 || !n || (n > 8 && !strcmp(src + n - 8, ".monitor"))) {
        free(src);
        *err = fmt(T("No microphone was found (the system has no audio source).", "Δεν βρέθηκε μικρόφωνο (καμία πηγή ήχου στο σύστημα)."));
        return NULL;
    }
    buf list = {0};
    char *a2[] = {"pactl", "list", "sources", NULL};
    run(a2, NULL, 0, &list);
    char *desc = NULL;
    int this = 0;
    for (char *line = list.p ? strtok(list.p, "\n") : NULL; line && !desc; line = strtok(NULL, "\n")) {
        while (*line == ' ' || *line == '\t') line++;
        if (!strncmp(line, "Name: ", 6)) this = !strcmp(line + 6, src);
        else if (this && !strncmp(line, "Description: ", 13)) desc = strdup(line + 13);
    }
    buf_free(&list);
    if (desc) {
        free(src);
        return desc;
    }
    return src;
}

static char *check_ready(char **err) {
    char *mic = mic_name(err);
    if (mic && !server_up(E.url)) {
        free(mic);
        *err = strdup(ERR_SERVER);
        return NULL;
    }
    return mic;
}

// save_history appends to history.log (not with --no-history) and, with DICTATE_KEEP=1, keeps the audio in samples/.
static void save_history(const char *pcm, size_t n, const char *text, double secs) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char when[32], stamp[32];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    char *p = path(E.data, "history.log");
    int fd = E.no_history ? -1 : open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) fchmod(fd, 0600); // one that was there before may be open to others
    FILE *f = fd >= 0 ? fdopen(fd, "a") : NULL;
    if (f) {
        fprintf(f, "%s (%.2fs)\n%s\n\n", when, secs, text);
        fclose(f);
    }
    free(p);
    if (!E.keep) return;
    char *dir = path(E.data, "samples");
    mkdir(dir, 0755);
    char *w = fmt("%s/%s.wav", dir, stamp), *tx = fmt("%s/%s.txt", dir, stamp);
    if ((f = fopen(w, "w"))) {
        unsigned char h[44];
        wav_header(h, n);
        fwrite(h, 1, 44, f);
        fwrite(pcm, 1, n, f);
        fclose(f);
    }
    if ((f = fopen(tx, "w"))) {
        fprintf(f, "%s\n", text);
        fclose(f);
    }
    free(w);
    free(tx);
    free(dir);
}

void copy_clipboard(const char *text) {
    char *argv[] = {"wl-copy", NULL};
    run(argv, text, strlen(text), NULL);
}

// paste types the text into the window you were in (type.c: whole, without the clipboard),
// through the service if it runs.
// If it cannot, the text goes to the clipboard, so that it is not lost.
int paste(const char *text, int enter) {
    char *err = NULL, *tok = path(E.data, "portal-token"), *sock = path(E.run, "typist.sock");
    int r = type_by_typist(sock, text, enter, &err);
    if (r == -2) r = type_text(text, enter, tok, &err); // the service is not running: a session of our own
    free(tok);
    free(sock);
    if (r < 0) {
        fprintf(stderr, T("dictate: %s (the text is in the clipboard)\n", "dictate: %s (το κείμενο είναι στο πρόχειρο)\n"), err ? err : "");
        copy_clipboard(text);
        notice(T("The text is in the clipboard", "Το κείμενο είναι στο πρόχειρο"), err ? err : "");
    }
    free(err);
    return r;
}

// ---- the dictation ----

// A refresh while you speak runs in a thread; its answer comes back through a pipe.
typedef struct {
    char *pcm, *text, *err; // err when text is NULL
    size_t over; // so much of text is settled
    size_t cs, n; // the piece of audio it had: from cs, n bytes
    int fd;
} refresh;

// hear is the text of PCM, by the server. One that is stuck, as when the other GPU leaves amdgpu for a VM
// (the kfd hangs it), only gets well by starting again, so the next dictation finds it working.
static char *hear(const char *pcm, size_t n, size_t *over, char **err) {
    int stuck = 0;
    char *text = transcribe(E.url, pcm, n, over, &stuck, err);
    if (stuck) {
        char *argv[] = {"systemctl", "--user", "--no-block", "restart", "dictate-server.service", NULL};
        run(argv, NULL, 0, NULL);
    }
    return text;
}

static void *refresh_run(void *arg) {
    refresh *r = arg;
    r->text = hear(r->pcm, r->n, &r->over, &r->err);
    free(r->pcm);
    r->pcm = NULL;
    if (write(r->fd, &r, sizeof r) != sizeof r) {}
    return NULL;
}

static int sigfd = -1;

// finish_running tells a dictation already running to finish (the shortcut pressed again).
static int finish_running(void) {
    char *p = path(E.run, "dictate.pid"), *s = read_file(p);
    free(p);
    int pid = s ? atoi(s) : 0;
    free(s);
    return pid > 0 && pid != getpid() && kill(pid, 0) == 0 && kill(pid, SIGUSR1) == 0;
}

// wait_key waits for a key in the view or a signal.
static int wait_key(const view *v) {
    for (;;) {
        struct pollfd fds[2] = {{v->fd(), POLLIN, 0}, {sigfd, POLLIN, 0}};
        v->before_poll();
        if (poll(fds, 2, -1) < 0 && errno != EINTR) return KEY_GONE;
        int k = v->after_poll(fds[0].revents);
        if (k) return k;
        if (fds[1].revents & POLLIN) {
            struct signalfd_siginfo si;
            if (read(sigfd, &si, sizeof si) > 0) return si.ssi_signo == SIGUSR1 ? KEY_ENTER : KEY_ESC;
        }
    }
}

// fail shows an error and waits for a key (or the shortcut) before closing.
static int fail(const view *v, char *msg) {
    v->listening(0);
    v->status(T("Esc closes", "Esc κλείσιμο"));
    v->text(msg, 0, 1);
    free(msg);
    wait_key(v);
    v->close();
    return 1;
}

// The audio goes to the server in pieces: a piece starts when the dictation starts and again after
// each edit, and its text goes into the view's slot (where the caret or the selection was).
typedef struct {
    recorder rec;
    const view *v;
    char *status;
    size_t cs;          // where the current piece starts in the recording
    char *shown;        // the piece's text on view, and up to where in the recording it goes
    size_t shown_n;
    int busy, pipefd[2]; // a refresh on its way, and where it answers
    double secs;        // the last transcription's time, for the history
    size_t sent;        // up to where in the recording the last refresh went
    int paused;         // until the first audio after it
    double resume;      // paused, but the microphone is opening: until when to wait for it
} session;

#define PAUSED T("Paused, not listening. Enter sends and presses Enter, Esc cancels.", "Σε παύση, δεν ακούω. Enter αποστολή και Enter, Esc ακύρωση.")
#define NO_MIC T("Paused: no sound comes from the microphone.", "Σε παύση: δεν έρχεται ήχος από το μικρόφωνο.")
#define OPENING T("Getting ready...", "Ετοιμασία...")

// hush closes the microphone. What was said until now stays in the current piece, which goes on after the pause.
static void hush(session *s, const char *status) {
    rec_stop(&s->rec);
    s->paused = 1, s->resume = 0;
    s->v->paused(1);
    s->v->status(status);
}

static void go_on(session *s) {
    s->resume = now() + START_TIMEOUT;
    s->v->status(OPENING);
    if (rec_start(&s->rec) < 0) hush(s, NO_MIC);
}

static void take(session *s, refresh *r) {
    if (r->cs == s->cs && r->text && *r->text) {
        free(s->shown);
        s->shown = r->text, s->shown_n = r->cs + r->n;
        s->v->text(s->shown, r->over, 0);
    } else free(r->text); // empty, or a piece already frozen
    free(r->err);
    free(r);
}

// refresh_start sends the current piece to the server in a thread, if it has speech and enough audio
static void refresh_start(session *s) {
    size_t n = rec_len(&s->rec), len = n - s->cs;
    const char *pcm = s->rec.pcm.p;
    if (s->busy || n == s->sent || len < MIN_FIRST || speech_in(pcm + s->cs, len, pcm, n) < MIN_SPEECH) return;
    refresh *r = calloc(1, sizeof *r);
    r->pcm = malloc(len);
    memcpy(r->pcm, pcm + s->cs, len);
    r->cs = s->cs, r->n = len;
    r->fd = s->pipefd[1];
    pthread_t th;
    if (pthread_create(&th, NULL, refresh_run, r) == 0) {
        pthread_detach(th);
        s->busy = 1;
        s->sent = n;
    } else {
        free(r->pcm);
        free(r);
    }
}

// settle gives the current piece its final text: what is shown, unless something was said after
// it (then the piece goes once more to it). Nothing said, nothing. NULL and *err if it
// fails.
static char *settle(session *s, char **err) {
    if (s->busy) { // a refresh is on its way: it may already hold everything
        refresh *r;
        s->busy = 0;
        if (read(s->pipefd[0], &r, sizeof r) == sizeof r) {
            if (!r->text && r->err) { // it failed: asking again would wait as long once more
                *err = r->err;
                r->err = NULL;
                take(s, r);
                free(s->shown);
                s->shown = NULL;
                return NULL;
            }
            take(s, r);
        }
    }
    size_t n = rec_len(&s->rec), from = s->shown ? s->shown_n : s->cs;
    const char *pcm = s->rec.pcm.p;
    char *text;
    size_t over;
    if (speech_in(pcm + from, n - from, pcm, n) < MIN_SPEECH) {
        text = s->shown ? s->shown : strdup("");
        s->shown = NULL;
        return text;
    }
    s->v->status(T("Transcribing...", "Μεταγραφή..."));
    double t0 = now();
    text = hear(pcm + s->cs, n - s->cs, &over, err);
    s->secs = now() - t0;
    if (text && !*text && s->shown) { // nothing was heard more: what was shown stays
        free(text);
        text = s->shown;
    } else free(s->shown);
    s->shown = NULL;
    return text;
}

// freeze ends the current piece (its text final in the view), applies the waiting edits and
// starts a new piece at the caret
static void freeze(session *s) {
    char *err = NULL, *text = settle(s, &err);
    if (text) s->v->text(text, strlen(text), 0);
    s->v->commit();
    s->cs = rec_len(&s->rec);
    s->shown_n = s->cs;
    s->v->status(err ? err : !s->paused ? s->status : s->resume ? OPENING : PAUSED);
    free(text);
    free(err);
}

// dictate records until Enter (or the shortcut again), showing what is heard so far; edits in
// the window start new pieces (see session). Esc, Ctrl+C or the window closing cancel.
static int dictate(const view *v) {
    char *err = NULL;
    if (v->open(&err) < 0) die("%s", err);
    char *pidfile = path(E.run, "dictate.pid");
    FILE *pf = fopen(pidfile, "w");
    if (pf) {
        fprintf(pf, "%d\n", getpid());
        fclose(pf);
    }

    // the microphone opens at once, the checks run meanwhile
    session S = {.v = v};
    v->listening(0);
    v->status(T("Getting ready...", "Ετοιμασία..."));
    if (rec_start(&S.rec) < 0) {
        unlink(pidfile);
        return fail(v, fmt("pw-record: %s", strerror(errno)));
    }
    char *mic = check_ready(&err);
    if (!mic) {
        rec_stop(&S.rec);
        unlink(pidfile);
        return fail(v, err);
    }

    if (pipe2(S.pipefd, O_CLOEXEC) < 0) die("pipe: %s", strerror(errno));
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec its = {{REFRESH_MS / 1000, REFRESH_MS % 1000 * 1000000}, {REFRESH_MS / 1000, REFRESH_MS % 1000 * 1000000}};
    timerfd_settime(tfd, 0, &its, NULL);

    int started = 0, outcome = 0; // outcome: 1 finish, 2 cancel, 3 no audio
    int enter = 0, copy = 0, again = 0; // again: the shortcut was pressed once more
    double deadline = now() + START_TIMEOUT;
    S.status = fmt(T("Listening. Enter sends and presses Enter, Ctrl+Enter only sends, Esc cancels. (%s)", "Ακούω. Enter αποστολή και Enter, Ctrl+Enter χωρίς Enter, Esc ακύρωση. (%s)"), mic);

    while (!outcome) {
        struct pollfd fds[5] = {{v->fd(), POLLIN, 0}, {sigfd, POLLIN, 0}, {tfd, POLLIN, 0},
                                {S.pipefd[0], POLLIN, 0}, {S.rec.fd, POLLIN, 0}};
        v->before_poll();
        int wait = started ? -1 : (int)((deadline - now()) * 1000) + 1;
        if (poll(fds, S.rec.fd >= 0 ? 5 : 4, wait < 0 && !started ? 0 : wait) < 0 && errno != EINTR) break;
        int k = v->after_poll(fds[0].revents);
        if ((k == KEY_ENTER || k == KEY_SEND_ONLY || k == KEY_COPY) && started) outcome = 1, enter = k == KEY_ENTER, copy = k == KEY_COPY;
        else if (k == KEY_ESC || k == KEY_GONE) outcome = 2;
        else if (k == KEY_PAUSE && started) {
            if (S.paused && !S.resume) go_on(&S);
            else hush(&S, PAUSED);
        }
        if (fds[1].revents & POLLIN) {
            struct signalfd_siginfo si;
            if (read(sigfd, &si, sizeof si) > 0) {
                again = si.ssi_signo == SIGUSR1;
                outcome = again && started ? 1 : 2;
                enter = 1; // the shortcut again: as Enter
            }
        }
        if (S.rec.fd >= 0 && (fds[4].revents & (POLLIN | POLLHUP))) {
            ssize_t r;
            while ((r = rec_read(&S.rec)) > 0)
                if (!started) {
                    started = 1;
                    v->listening(1);
                    v->status(S.status);
                } else if (S.paused) {
                    S.paused = 0, S.resume = 0;
                    v->paused(0);
                    v->status(S.status);
                }
            if (r == 0 && S.paused) hush(&S, NO_MIC);
            else if (r == 0 && !outcome) outcome = started ? 1 : 3; // pw-record ended
        }
        if (S.resume && now() > S.resume) hush(&S, NO_MIC);
        if (!started && !outcome && now() > deadline) outcome = 3;
        if (fds[3].revents & POLLIN) {
            refresh *r;
            if (read(S.pipefd[0], &r, sizeof r) == sizeof r) {
                S.busy = 0;
                take(&S, r);
            }
        }
        if (k == KEY_FREEZE && !outcome) freeze(&S);
        if (fds[2].revents & POLLIN) {
            uint64_t ticks;
            if (read(tfd, &ticks, sizeof ticks)) {}
            if (started) refresh_start(&S);
        }
    }
    free(S.status);
    rec_stop(&S.rec);
    unlink(pidfile);
    free(pidfile);
    if (outcome == 2) {
        v->close();
        return 0;
    }
    if (outcome == 3) return fail(v, fmt(T("No sound comes from the microphone (it was unplugged or does not respond).", "Δεν έρχεται ήχος από το μικρόφωνο (αποσυνδέθηκε ή δεν αποκρίνεται).")));

    size_t n = rec_len(&S.rec);
    const char *pcm = S.rec.pcm.p;
    v->listening(0);
    char *last = settle(&S, &err);
    if (!last) return fail(v, err);
    v->text(last, strlen(last), 0);
    free(last);
    v->commit();
    char *text = v->result();
    trim(text);
    if (!*text) {
        free(text);
        if (again && peak_db(pcm, n) > MUTED) { // nothing was said, and it is asked to go
            v->close();
            return 0;
        }
        return fail(v, why_empty(pcm, n, mic));
    }
    save_history(pcm, n, text, S.secs);
    v->close();
    int r = 0;
    if (copy) copy_clipboard(text);
    else r = v->done(text, enter);
    free(text);
    return r < 0;
}

static int transcribe_file(const char *file) {
    if (!server_up(E.url)) die("%s", ERR_SERVER);
    buf pcm = {0};
    char *err = NULL;
    if (decode_file(file, &pcm, &err) < 0) die("%s", err);
    double t0 = now();
    size_t over;
    char *text = pcm.n ? hear(pcm.p, pcm.n, &over, &err) : strdup("");
    if (!text) die("%s", err);
    double secs = now() - t0;
    if (!*text) {
        printf(T("Nothing from %s.\n", "Τίποτα από το %s.\n"), file);
        return 0;
    }
    save_history(pcm.p, pcm.n, text, secs);
    printf(T("\x1b[1mText\x1b[0m \x1b[2m(%.2fs)\x1b[0m:\n%s\n", "\x1b[1mΚείμενο\x1b[0m \x1b[2m(%.2fs)\x1b[0m:\n%s\n"), secs, text);
    return 0;
}

int main(int argc, char **argv) {
    load_settings();
    tongue_load();

    int term = 0, i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "--terminal")) term = 1;
        else if (!strcmp(argv[i], "--no-history")) E.no_history = 1;
        else if (!strcmp(argv[i], "--typist")) {
            signal(SIGPIPE, SIG_IGN);
            return typist(path(E.run, "typist.sock"), path(E.data, "portal-token"));
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs(T(usage_en, usage_el), stdout);
            return 0;
        } else die(T("unknown option: %s (dictate -h)", "άγνωστη επιλογή: %s (dictate -h)"), argv[i]);
    }
    if (i < argc && strcmp(argv[i], "toggle")) return transcribe_file(argv[i]); // toggle: what the shortcut ran before
    if (finish_running()) return 0;

    // the signals come through sigfd, in every thread
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGINT);
    pthread_sigmask(SIG_BLOCK, &s, NULL);
    sigfd = signalfd(-1, &s, SFD_CLOEXEC);
    signal(SIGPIPE, SIG_IGN);
    return dictate(term ? &term_view : &popup_view);
}
