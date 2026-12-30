#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dictate.h"

int greek;

void buf_add(buf *b, const void *data, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        while (c < b->n + n + 1) c *= 2;
        b->p = realloc(b->p, c);
        if (!b->p) die("out of memory");
        b->cap = c;
    }
    memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = 0;
}

void buf_str(buf *b, const char *s) { buf_add(b, s, strlen(s)); }

void buf_free(buf *b) {
    free(b->p);
    *b = (buf){0};
}

double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

#ifndef _WIN32 // windows/dictate.c has its own
void die(const char *f, ...) {
    va_list a;
    va_start(a, f);
    vfprintf(stderr, f, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
#endif

char *fmt(const char *f, ...) {
    va_list a;
    char *s;
    va_start(a, f);
    if (vasprintf(&s, f, a) < 0) die("out of memory");
    va_end(a);
    return s;
}

char *conf_path(const char *name) {
    const char *home = getenv("HOME"), *x = getenv("XDG_CONFIG_HOME");
    return x && *x ? fmt("%s/dictate/%s", x, name) : fmt("%s/.config/dictate/%s", home ? home : "", name);
}

char *read_file(const char *p) {
    FILE *f = fopen(p, "r");
    if (!f) return NULL;
    buf b = {0};
    char tmp[4096];
    size_t n;
    buf_add(&b, "", 0);
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_add(&b, tmp, n);
    fclose(f);
    return b.p;
}

void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == '\t')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\n' || s[i] == '\t') i++;
    memmove(s, s + i, n - i + 1);
}

#ifndef _WIN32
int run(char *const argv[], const char *in, size_t inlen, buf *out) {
    int pin[2], pout[2];
    if (pipe2(pin, O_CLOEXEC) < 0) return -1;
    if (pipe2(pout, O_CLOEXEC) < 0) {
        close(pin[0]);
        close(pin[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        dup2(pin[0], 0);
        if (out) dup2(pout[1], 1);
        else {
            int dn = open("/dev/null", O_WRONLY);
            dup2(dn, 1);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pin[0]);
    close(pout[1]);
    for (size_t off = 0; in && off < inlen;) {
        ssize_t w = write(pin[1], in + off, inlen - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += w;
    }
    close(pin[1]);
    char tmp[65536];
    ssize_t r;
    while (out && ((r = read(pout[0], tmp, sizeof tmp)) > 0 || (r < 0 && errno == EINTR)))
        if (r > 0) buf_add(out, tmp, r);
    close(pout[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(st)) return WEXITSTATUS(st) == 127 ? -1 : WEXITSTATUS(st);
    return -1;
}
#endif
