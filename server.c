// dictate-server: writes down what is said, for dictate and for any other program.
//
//   dictate-server                 on 127.0.0.1:8611, or on the socket that systemd holds for it
//     GET  /                       200: it is there (no model is loaded for that)
//     POST /inference              a form with a WAV (16 kHz, mono, 16-bit) in "file":
//                                  {"text": "...", "segments": [{"text": "..."}, ...]}, as whisper-server
//                                  has it; when more of the same comes, only the last segment may change
//     GET  /admin                  a page for the user: the languages, the words that are put right, and the marks that are said
//
// One thread has everybody who is connected; another has the model, alone, and lets it go when nobody has
// wanted it for a while. Started by systemd's socket the program then ends too: the next that comes starts it.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "server.h"

#define PORT 8611
#define KEEP (15 * 60)  // seconds that the model stays after its last use (DICTATE_KEEP_MODEL)
#define LINGER 30       // seconds that the program stays without a model
#define SLOW 20         // seconds for somebody to send or to take the next piece
#define MOST 32         // connected at once; more wait at the door

// ---- the model's thread ----

typedef struct job {
    struct job *next;
    char *pcm; // its input
    size_t n;
    char *over, *text, *err; // its output: the sentences that are over, and what goes on
} job;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t come;
    job *todo, **last, *done;
    int loaded;
    int wake; // an eventfd: something is done
} W = {.mu = PTHREAD_MUTEX_INITIALIZER, .last = &W.todo};

// marks_list is the user's marks.txt; there are none until some are written in the admin page.
static char *marks_list(void) {
    char *path = conf_path("marks.txt"), *list = read_file(path);
    free(path);
    return list ? list : strdup("");
}

static void job_free(job *j) {
    if (!j) return;
    free(j->pcm);
    free(j->over);
    free(j->text);
    free(j->err);
    free(j);
}

static void tell(void) {
    uint64_t one = 1;
    if (write(W.wake, &one, sizeof one) < 0) {}
}

static void *model_run(void *arg) {
    const int keep = *(int *)arg;
    pthread_mutex_lock(&W.mu);
    for (;;) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += keep;
        while (!W.todo) {
            if (!W.loaded) pthread_cond_wait(&W.come, &W.mu);
            else if (pthread_cond_timedwait(&W.come, &W.mu, &until) == ETIMEDOUT && !W.todo) {
                pthread_mutex_unlock(&W.mu);
                model_free();
                grow_forget();
                fprintf(stderr, "the model has left the card\n");
                pthread_mutex_lock(&W.mu);
                W.loaded = 0;
                tell();
            }
        }
        job *j = W.todo;
        if (!(W.todo = j->next)) W.last = &W.todo;
        pthread_mutex_unlock(&W.mu);

        double t0 = now();
        j->text = grow_hear(j->pcm, j->n, model_hear, &j->over, &j->err);
        char *marks = marks_list();
        if (j->over) j->over = words_marks(words_file(j->over), marks);
        if (j->text) j->text = words_marks(words_file(j->text), marks);
        free(marks);
        if (j->over && j->text) words_marks_after(&j->over, j->text);
        if (j->text) fprintf(stderr, "%.1fs of audio in %.2fs\n", (double)j->n / BYTES_PER_SEC, now() - t0); // never what was said
        else fprintf(stderr, "%s\n", j->err);

        pthread_mutex_lock(&W.mu);
        W.loaded = model_loaded();
        j->next = W.done;
        W.done = j;
        tell();
        if (!W.todo) {
            pthread_mutex_unlock(&W.mu);
            grow_keep(model_hear);
            pthread_mutex_lock(&W.mu);
        }
    }
    return NULL;
}

// ---- who is connected ----

typedef struct {
    int fd; // -1: a free place
    enum { READS, WAITS, WRITES } state;
    buf in, out;
    size_t sent;
    double last; // when it last moved
    job *job;    // what it waits for
    int told;    // to go on and send its body
} conn;

static conn C[MOST];

static void hang_up(conn *c) {
    close(c->fd);
    buf_free(&c->in);
    buf_free(&c->out);
    *c = (conn){.fd = -1}; // (its job, if it left before the end, is freed when it is done)
}

static void answer(conn *c, int code, const char *type, const char *body) {
    const char *why = code == 200 ? "OK" : code < 500 ? "Bad Request" : "Error";
    char *head = fmt("HTTP/1.1 %d %s\r\nContent-Type: %s; charset=utf-8\r\nContent-Length: %zu\r\nConnection: close\r\n"
                     "X-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\n"
                     "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'; "
                     "form-action 'none'; base-uri 'none'; frame-ancestors 'none'\r\n\r\n", code, why, type, strlen(body));
    buf_free(&c->out);
    buf_str(&c->out, head);
    buf_str(&c->out, body);
    free(head);
    buf_free(&c->in);
    c->sent = 0;
    c->state = WRITES;
    c->last = now();
}

static char *copy(span s) {
    char *t = malloc(s.n + 1);
    if (!t) die("out of memory");
    if (s.n) memcpy(t, s.p, s.n);
    t[s.n] = 0;
    return t;
}

static void give(job *j) {
    pthread_mutex_lock(&W.mu);
    *W.last = j;
    W.last = &j->next;
    pthread_cond_signal(&W.come);
    pthread_mutex_unlock(&W.mu);
}

static void ask(conn *c, const request *r) {
    span file = form_field(r, "file"), pcm = {0};
    if (file.p) pcm.p = wav_pcm(file.p, file.n, &pcm.n);
    if (!pcm.p) {
        answer(c, 400, "text/plain", T("the field file must be a WAV: 16 kHz, one channel, 16 bit\n", "θέλω στο πεδίο file ένα WAV: 16 kHz, ένα κανάλι, 16 bit\n"));
        return;
    }
    job *j = calloc(1, sizeof *j);
    if (!j) die("out of memory");
    j->pcm = copy(pcm);
    j->n = pcm.n;
    buf_free(&c->in);
    c->job = j;
    c->state = WAITS;
    give(j);
}

// ---- the user's page ----

extern const char page[] __asm__("_binary_admin_html_start"), page_end[] __asm__("_binary_admin_html_end");

// at_home: from this computer, and by its own address: another site's page may have its name lead here.
static int at_home(const conn *c, const request *r) {
    struct sockaddr_storage a;
    socklen_t n = sizeof a;
    if (getpeername(c->fd, (void *)&a, &n) || a.ss_family != AF_INET) return 0;
    if (ntohl(((struct sockaddr_in *)&a)->sin_addr.s_addr) >> 24 != 127) return 0;
    span h = r->host;
    const char *port = h.n ? memchr(h.p, ':', h.n) : NULL;
    if (port) h.n = port - h.p;
    return span_is(h, "127.0.0.1") || span_is(h, "localhost");
}

static void state(conn *c) {
    tongue_load();
    char *path = conf_path("words.txt"), *words = read_file(path), *marks = marks_list();
    buf b = {0};
    pthread_mutex_lock(&W.mu);
    int loaded = W.loaded;
    pthread_mutex_unlock(&W.mu);
    const char *both[2];
    languages_chosen(both);
    buf_str(&b, loaded ? "{\"loaded\":true,\"first\":" : "{\"loaded\":false,\"first\":");
    json_string(&b, both[0]);
    buf_str(&b, ",\"second\":");
    json_string(&b, both[1] ? both[1] : "");
    buf_str(&b, greek ? ",\"interface\":\"el\"" : ",\"interface\":\"en\"");
#ifdef _WIN32
    buf_str(&b, ",\"shortcut\":");
    json_string(&b, shortcut_now());
#endif
    buf_str(&b, ",\"words\":");
    json_string(&b, words ? words : "");
    buf_str(&b, ",\"marks\":");
    json_string(&b, marks);
    for (int i = 0; languages[i]; i++) {
        buf_str(&b, i ? "," : ",\"languages\":[");
        json_string(&b, languages[i]);
    }
    buf_str(&b, "]}");
    answer(c, 200, "application/json", b.p);
    buf_free(&b);
    free(words);
    free(marks);
    free(path);
}

// lines is a field of a form that has many: a browser ends them as Windows does
static char *lines(span field) {
    char *s = copy(field);
    size_t n = 0;
    for (const char *p = s; *p; p++)
        if (*p != '\r') s[n++] = *p;
    s[n] = 0;
    return s;
}

static void file_choose(conn *c, const char *name, const char *text) {
    char *path = conf_path(name);
    if (write_file(path, text, strlen(text))) answer(c, 500, "text/plain", strerror(errno));
    else answer(c, 200, "text/plain", "");
    free(path);
}

static void admin(conn *c, const request *r) {
    int post = span_is(r->method, "POST");
    if (!at_home(c, r) || (post && !r->ours)) {
        answer(c, 403, "text/plain", T("only from this computer, at http://127.0.0.1:8611/admin\n", "μόνο από αυτόν τον υπολογιστή, στο http://127.0.0.1:8611/admin\n"));
        return;
    }
    char *words = lines(form_field(r, "words")), *marks = lines(form_field(r, "marks")), *text = copy(form_field(r, "text")), *first = copy(form_field(r, "first")), *second = copy(form_field(r, "second"));
    if (!post && span_is(r->path, "/admin")) {
        char *all = copy((span){page, page_end - page});
        answer(c, 200, "text/html", all);
        free(all);
    } else if (!post && span_is(r->path, "/admin/state")) state(c);
    else if (post && span_is(r->path, "/admin/try")) {
        char *right = words_marks(words_right(text, words), marks);
        answer(c, 200, "text/plain", right);
        free(right);
    } else if (post && span_is(r->path, "/admin/words") && form_field(r, "words").p) file_choose(c, "words.txt", words);
    else if (post && span_is(r->path, "/admin/marks") && form_field(r, "marks").p) file_choose(c, "marks.txt", marks);
    else if (post && span_is(r->path, "/admin/languages") && language_known(first) && (!*second || language_known(second))) {
        if (languages_choose(first, second)) answer(c, 500, "text/plain", strerror(errno));
        else answer(c, 200, "text/plain", "");
#ifdef _WIN32
    } else if (post && span_is(r->path, "/admin/shortcut")) {
        char *name = copy(form_field(r, "shortcut"));
        int st = shortcut_take(name);
        if (st == SHORTCUT_BAD) answer(c, 400, "text/plain", T("These keys cannot be a shortcut.", "Αυτά τα πλήκτρα δεν γίνονται συντόμευση."));
        else if (st == SHORTCUT_TAKEN) answer(c, 409, "text/plain", T("Another program has this shortcut.", "Αυτή τη συντόμευση την έχει άλλο πρόγραμμα."));
        else if (shortcut_save(name)) answer(c, 500, "text/plain", strerror(errno));
        else answer(c, 200, "text/plain", "");
        free(name);
#endif
    } else if (post && span_is(r->path, "/admin/interface") && (span_is(form_field(r, "interface"), "en") || span_is(form_field(r, "interface"), "el"))) {
        if (tongue_choose(span_is(form_field(r, "interface"), "el"))) answer(c, 500, "text/plain", strerror(errno));
        else answer(c, 200, "text/plain", "");
    } else answer(c, 404, "text/plain", T("not found\n", "δεν υπάρχει\n"));
    free(words);
    free(marks);
    free(text);
    free(first);
    free(second);
}

static void reads(conn *c) {
    char tmp[65536];
    ssize_t n;
    while ((n = recv(c->fd, tmp, sizeof tmp, 0)) > 0) {
        c->last = now();
        buf_add(&c->in, tmp, n);
        request r = {0};
        int code = request_read(&c->in, &r);
        if (!code) {
            if (r.waits && !c->told) {
                static const char go_on[] = "HTTP/1.1 100 Continue\r\n\r\n";
                c->told = send(c->fd, go_on, sizeof go_on - 1, MSG_NOSIGNAL) > 0;
            }
            continue;
        }
        if (code != 200) answer(c, code, "text/plain", T("not a request that I understand\n", "δεν είναι αίτημα που καταλαβαίνω\n"));
        else if (span_is(r.method, "GET") && span_is(r.path, "/")) answer(c, 200, "text/plain", "dictate-server\n");
        else if (span_is(r.method, "POST") && span_is(r.path, "/inference")) ask(c, &r);
        else if (r.path.n >= 6 && !memcmp(r.path.p, "/admin", 6)) admin(c, &r);
        else answer(c, 404, "text/plain", T("GET /, POST /inference or GET /admin\n", "GET /, POST /inference ή GET /admin\n"));
        return;
    }
    if (n == 0 || (errno != EAGAIN && errno != EINTR)) hang_up(c);
}

static void writes(conn *c) {
    ssize_t n = send(c->fd, c->out.p + c->sent, c->out.n - c->sent, MSG_NOSIGNAL);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0) c->last = now();
    if (n <= 0 || (c->sent += n) == c->out.n) {
        shutdown(c->fd, SHUT_WR);
        hang_up(c);
    }
}

// finished gives what the model's thread has done to those who wait for it.
static void finished(void) {
    pthread_mutex_lock(&W.mu);
    job *j = W.done;
    W.done = NULL;
    pthread_mutex_unlock(&W.mu);
    for (job *next; j; j = next) {
        next = j->next;
        for (int i = 0; i < MOST; i++) {
            if (C[i].fd < 0 || C[i].job != j) continue;
            C[i].job = NULL;
            if (!j->text) {
                answer(&C[i], 503, "text/plain", j->err);
                break;
            }
            buf b = {0};
            char *all = j->over ? fmt("%s%s%s", j->over, *j->text ? " " : "", j->text) : strdup(j->text);
            buf_str(&b, "{\"text\":");
            json_string(&b, all);
            free(all);
            buf_str(&b, ",\"segments\":[");
            if (j->over) {
                buf_str(&b, "{\"text\":");
                json_string(&b, j->over);
                buf_str(&b, "},");
            }
            if (j->over || *j->text) {
                char *last = fmt("%s%s", j->over && *j->text ? " " : "", j->text);
                buf_str(&b, "{\"text\":");
                json_string(&b, last);
                buf_str(&b, "}");
                free(last);
            }
            buf_str(&b, "]}\n");
            answer(&C[i], 200, "application/json", b.p);
            buf_free(&b);
            break;
        }
        job_free(j);
    }
}

// door is the socket that systemd holds for us (*held), or one of our own.
static int door(int *held) {
    const char *pid = getenv("LISTEN_PID"), *fds = getenv("LISTEN_FDS");
    if (pid && fds && atol(pid) == getpid() && atoi(fds) == 1) {
        *held = 1;
        return 3;
    }
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) || bind(fd, (void *)&a, sizeof a) || listen(fd, 64))
        die("127.0.0.1:%d: %s", PORT, strerror(errno));
    return fd;
}

int main(void) {
    const char *k = getenv("DICTATE_KEEP_MODEL");
    tongue_load();
    int keep = k && atoi(k) > 0 ? atoi(k) : KEEP, held = 0, in = door(&held);
    if (fcntl(in, F_SETFD, FD_CLOEXEC) || fcntl(in, F_SETFL, O_NONBLOCK)) die("%s", strerror(errno));
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < MOST; i++) C[i].fd = -1;
    W.wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    pthread_condattr_t clock;
    pthread_condattr_init(&clock);
    pthread_condattr_setclock(&clock, CLOCK_MONOTONIC);
    pthread_cond_init(&W.come, &clock);
    pthread_t model;
    if (W.wake < 0 || pthread_create(&model, NULL, model_run, &keep)) die("%s", strerror(errno));

    for (double last = now();;) {
        struct pollfd p[MOST + 2];
        int at[MOST], n = 0, room = 0;
        for (int i = 0; i < MOST; i++) {
            if (C[i].fd < 0) {
                room = 1;
                continue;
            }
            at[n] = i;
            p[n++] = (struct pollfd){C[i].fd, C[i].state == READS ? POLLIN : C[i].state == WRITES ? POLLOUT : 0, 0};
        }
        p[n] = (struct pollfd){W.wake, POLLIN, 0};
        p[n + 1] = (struct pollfd){room ? in : -1, POLLIN, 0};
        if (poll(p, n + 2, 1000) < 0 && errno != EINTR) die("poll: %s", strerror(errno));

        for (int i = 0; i < n; i++) {
            conn *c = &C[at[i]];
            if (c->state == READS && p[i].revents) reads(c);
            else if (c->state == WRITES && p[i].revents) writes(c);
            else if (c->state == WAITS && p[i].revents & (POLLHUP | POLLERR)) hang_up(c);
            else if (c->state != WAITS && now() - c->last > SLOW) hang_up(c);
        }
        if (p[n].revents) {
            uint64_t all;
            if (read(W.wake, &all, sizeof all) < 0) {}
            finished();
        }
        if (p[n + 1].revents) {
            int fd = accept4(in, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
            for (int i = 0; fd >= 0 && i < MOST; i++)
                if (C[i].fd < 0) {
                    C[i] = (conn){.fd = fd, .last = now()};
                    break;
                }
            last = now();
        }
        if (n) last = now();
        if (held && now() - last > LINGER) {
            pthread_mutex_lock(&W.mu);
            int idle = !W.loaded && !W.todo;
            pthread_mutex_unlock(&W.mu);
            if (idle) return 0; // whoever comes now is at systemd's socket, and has us started again
        }
    }
}
