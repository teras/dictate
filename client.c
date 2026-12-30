#define _GNU_SOURCE
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "dictate.h"

#ifndef PATIENCE
#define PATIENCE 8 // seconds to wait for an answer, besides those that go by the audio
#endif

// ---- HTTP, enough for a server on this machine ----

static int dial(const char *base, int timeout_s, char **host_out) {
    const char *h = strncmp(base, "http://", 7) == 0 ? base + 7 : base;
    char host[256], port[16] = "80";
    size_t hl = strcspn(h, ":/");
    if (hl >= sizeof host) return -1;
    memcpy(host, h, hl);
    host[hl] = 0;
    if (h[hl] == ':') snprintf(port, sizeof port, "%.*s", (int)strcspn(h + hl + 1, "/"), h + hl + 1);
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *ai;
    if (getaddrinfo(host, port, &hints, &ai)) return -1;
    int fd = -1;
    for (struct addrinfo *a = ai; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        struct timeval tv = {timeout_s, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(ai);
    if (host_out) *host_out = fmt("%s:%s", host, port);
    return fd;
}

static int send_all(int fd, const void *p, size_t n) {
    for (size_t off = 0; off < n;) {
        ssize_t w = send(fd, (const char *)p + off, n - off, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        off += w;
    }
    return 0;
}

// response reads to the end; the status code, and the body in *body (chunked decoded).
static int response(int fd, buf *body) {
    buf raw = {0};
    char tmp[65536];
    ssize_t r;
    while ((r = recv(fd, tmp, sizeof tmp, 0)) > 0) buf_add(&raw, tmp, r);
    int code = 0;
    if (!raw.p || sscanf(raw.p, "HTTP/%*s %d", &code) != 1) {
        buf_free(&raw);
        return 0;
    }
    char *b = strstr(raw.p, "\r\n\r\n");
    if (b) {
        *b = 0;
        b += 4;
        if (strcasestr(raw.p, "transfer-encoding: chunked")) {
            for (;;) {
                size_t len = strtoul(b, &b, 16);
                b = strstr(b, "\r\n");
                if (!len || !b) break;
                b += 2;
                buf_add(body, b, len);
                b += len + 2;
            }
        } else buf_add(body, b, raw.n - (b - raw.p));
    }
    if (!body->p) buf_add(body, "", 0);
    buf_free(&raw);
    return code;
}

int server_up(const char *base) {
    char *host;
    int fd = dial(base, 2, &host);
    if (fd < 0) return 0;
    char *req = fmt("GET / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    buf body = {0};
    int code = send_all(fd, req, strlen(req)) == 0 ? response(fd, &body) : 0;
    close(fd);
    free(req);
    free(host);
    buf_free(&body);
    return code == 200;
}

char *transcribe(const char *base, const char *pcm, size_t n, size_t *over, int *stuck, char **err) {
    static const char B[] = "dictate-7f3a91c2e5b4";
    buf head = {0}, tail = {0};
    buf_str(&head, "--");
    buf_str(&head, B);
    buf_str(&head, "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
                   "Content-Type: audio/wav\r\n\r\n");
    unsigned char wh[44];
    wav_header(wh, n);
    buf_add(&head, wh, 44);
    const char *fields[][2] = {{"response_format", "verbose_json"}, {"temperature", "0"}};
    for (int i = 0; i < 2; i++) {
        char *f = fmt("\r\n--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s", B, fields[i][0], fields[i][1]);
        buf_str(&tail, f);
        free(f);
    }
    char *end = fmt("\r\n--%s--\r\n", B);
    buf_str(&tail, end);
    free(end);

    char *host = NULL, *text = NULL;
    buf body = {0};
    // The server answers only when it is done; one stuck on the GPU never does. The GPU does a minute of
    // audio in less than a second, and a CPU in about ten; the model may have to be loaded first.
    int limit = PATIENCE + (int)(n / BYTES_PER_SEC) / 2;
    int fd = dial(base, limit, &host);
    if (fd < 0) {
        *err = fmt(T("dictate-server: no answer at %s", "dictate-server: δεν απαντά στο %s"), base);
        goto out;
    }
    char *req = fmt("POST /inference HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                    "Content-Type: multipart/form-data; boundary=%s\r\nContent-Length: %zu\r\n\r\n",
                    host, B, head.n + n + tail.n);
    int ok = send_all(fd, req, strlen(req)) == 0 && send_all(fd, head.p, head.n) == 0 &&
             send_all(fd, pcm, n) == 0 && send_all(fd, tail.p, tail.n) == 0;
    free(req);
    int code = ok ? response(fd, &body) : 0;
    close(fd);
    if (code != 200) {
        *stuck = !code && ok;
        *err = code && body.n && body.n < 500 ? fmt("dictate-server: %s", body.p)
             : code ? fmt("dictate-server: HTTP %d", code)
             : ok   ? fmt(T("dictate-server: it got stuck (no answer in %d seconds) and is starting again: try in a moment.", "dictate-server: κόλλησε (καμία απάντηση σε %d δευτερόλεπτα), ξεκινά ξανά: δοκίμασε σε λίγο."), limit)
                    : fmt(T("dictate-server: it did not answer", "dictate-server: δεν απάντησε"));
        goto out;
    }
    text = segments_text(body.p, over);
    if (!text) *err = fmt(T("dictate-server: an answer that cannot be read", "dictate-server: απάντηση που δεν διαβάζεται"));
out:
    free(host);
    buf_free(&head);
    buf_free(&tail);
    buf_free(&body);
    return text;
}

// ---- JSON: only the segments' texts ----

static void ws(const char **p) {
    while (**p == ' ' || **p == '\n' || **p == '\r' || **p == '\t') (*p)++;
}

static void utf8(buf *b, unsigned c) {
    char s[4];
    int n;
    if (c < 0x80) s[0] = c, n = 1;
    else if (c < 0x800) s[0] = 0xc0 | c >> 6, s[1] = 0x80 | (c & 63), n = 2;
    else if (c < 0x10000) s[0] = 0xe0 | c >> 12, s[1] = 0x80 | (c >> 6 & 63), s[2] = 0x80 | (c & 63), n = 3;
    else s[0] = 0xf0 | c >> 18, s[1] = 0x80 | (c >> 12 & 63), s[2] = 0x80 | (c >> 6 & 63), s[3] = 0x80 | (c & 63), n = 4;
    buf_add(b, s, n);
}

static int hex4(const char *p, unsigned *v) {
    *v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        *v = *v << 4 | d;
    }
    return 0;
}

// jstring reads a string at *p into out (when not NULL).
static int jstring(const char **p, buf *out) {
    if (**p != '"') return -1;
    (*p)++;
    while (**p && **p != '"') {
        if (**p != '\\') {
            const char *s = *p;
            while (**p && **p != '"' && **p != '\\') (*p)++;
            if (out) buf_add(out, s, *p - s);
            continue;
        }
        (*p)++;
        char c = *(*p)++, e = 0;
        unsigned u;
        switch (c) {
        case 'n': e = '\n'; break;
        case 't': e = '\t'; break;
        case 'r': e = '\r'; break;
        case 'b': e = '\b'; break;
        case 'f': e = '\f'; break;
        case 'u':
            if (hex4(*p, &u)) return -1;
            *p += 4;
            if (u >= 0xd800 && u < 0xdc00 && (*p)[0] == '\\' && (*p)[1] == 'u') {
                unsigned lo;
                if (!hex4(*p + 2, &lo) && lo >= 0xdc00 && lo < 0xe000) {
                    u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00);
                    *p += 6;
                }
            }
            if (out) utf8(out, u);
            continue;
        default: e = c; // " \ /
        }
        if (!e) return -1;
        if (out) buf_add(out, &e, 1);
    }
    if (**p != '"') return -1;
    (*p)++;
    return 0;
}

// ctx: 1 this value is the top object's "segments", 2 this object is a segment
static int jvalue(const char **p, int ctx, int depth, buf *out, size_t *last) {
    ws(p);
    if (depth > 64) return -1;
    if (**p == '{') {
        (*p)++;
        for (;;) {
            ws(p);
            if (**p == '}') break;
            buf key = {0};
            if (jstring(p, &key)) return buf_free(&key), -1;
            ws(p);
            if (**p != ':') return buf_free(&key), -1;
            (*p)++;
            int is = key.p && (strcmp(key.p, "text") == 0), seg = key.p && strcmp(key.p, "segments") == 0;
            buf_free(&key);
            ws(p);
            int r;
            if (ctx == 2 && is && **p == '"') *last = out->n, r = jstring(p, out);
            else r = jvalue(p, depth == 0 && seg ? 1 : 0, depth + 1, out, last);
            if (r) return -1;
            ws(p);
            if (**p == ',') {
                (*p)++;
                continue;
            }
            if (**p == '}') break;
            return -1;
        }
        (*p)++;
        return 0;
    }
    if (**p == '[') {
        (*p)++;
        for (;;) {
            ws(p);
            if (**p == ']') break;
            if (jvalue(p, ctx == 1 ? 2 : 0, depth + 1, out, last)) return -1;
            ws(p);
            if (**p == ',') {
                (*p)++;
                continue;
            }
            if (**p == ']') break;
            return -1;
        }
        (*p)++;
        return 0;
    }
    if (**p == '"') return jstring(p, NULL);
    const char *s = *p;
    while (**p && !strchr(",}] \n\r\t", **p)) (*p)++;
    return *p > s ? 0 : -1;
}

// segments_text joins the segments' texts as they come (a piece starts with a space only when it
// starts a new word: a segment can end in the middle of one), runs of spaces becoming one. *over is how much
// of it is of the segments before the last, which will not change.
char *segments_text(const char *json, size_t *over) {
    buf raw = {0};
    size_t last = 0;
    const char *p = json;
    if (jvalue(&p, 0, 0, &raw, &last)) {
        buf_free(&raw);
        return NULL;
    }
    char *s = malloc(raw.n + 1), *o = s;
    int space = 1; // drops leading spaces
    *over = 0;
    for (size_t i = 0; i < raw.n; i++) {
        if (i == last) *over = o - s;
        char c = raw.p[i];
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            space = 1;
            continue;
        }
        if (space && o > s) *o++ = ' ';
        space = 0;
        *o++ = c;
    }
    if (last == raw.n) *over = o - s;
    *o = 0;
    buf_free(&raw);
    return s;
}
