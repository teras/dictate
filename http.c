// The little of HTTP that dictate-server hears: a request that came whole, and a form with a file in it.
#define _GNU_SOURCE
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "server.h"

// header finds a header's value in the head (which ends at end); NULL: it has none.
static const char *header(const char *head, const char *end, const char *name, size_t *n) {
    size_t len = strlen(name);
    for (const char *line = memmem(head, end - head, "\r\n", 2); line && line + 2 < end; line = memmem(line, end - line, "\r\n", 2)) {
        line += 2;
        if ((size_t)(end - line) <= len || strncasecmp(line, name, len) || line[len] != ':') continue;
        const char *v = line + len + 1, *e = memmem(v, end - v, "\r\n", 2);
        if (!e) e = end;
        while (v < e && (*v == ' ' || *v == '\t')) v++;
        while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
        *n = e - v;
        return v;
    }
    return NULL;
}

int request_read(const buf *in, request *r) {
    const char *end = in->n ? memmem(in->p, in->n, "\r\n\r\n", 4) : NULL;
    if (!end) return in->n > MAX_HEAD ? 431 : 0;
    if (end - in->p > MAX_HEAD) return 431;
    *r = (request){0};
    const char *sp = memchr(in->p, ' ', end - in->p), *sp2 = sp ? memchr(sp + 1, ' ', end - sp - 1) : NULL;
    if (!sp2) return 400;
    r->method = (span){in->p, sp - in->p};
    r->path = (span){sp + 1, sp2 - sp - 1};
    size_t n, len = 0;
    if (header(in->p, end, "Transfer-Encoding", &n)) return 411;
    const char *v = header(in->p, end, "Content-Length", &n);
    if (v) {
        if (!n) return 400;
        for (size_t i = 0; i < n; i++) {
            if (!isdigit((unsigned char)v[i])) return 400;
            if ((len = len * 10 + (v[i] - '0')) > MAX_BODY) return 413;
        }
    }
    if ((v = header(in->p, end, "Host", &n))) r->host = (span){v, n};
    r->ours = header(in->p, end, "X-Dictate", &n) != NULL;
    if ((v = header(in->p, end, "Expect", &n))) r->waits = n == 12 && !strncasecmp(v, "100-continue", 12);
    if ((v = header(in->p, end, "Content-Type", &n))) {
        const char *b = memmem(v, n, "boundary=", 9);
        if (b && !strncasecmp(v, "multipart/form-data", 19)) {
            b += 9;
            size_t bn = v + n - b;
            if (bn && *b == '"') {
                const char *q = memchr(b + 1, '"', bn - 1);
                if (!q) return 400;
                b++;
                bn = q - b;
            } else if (memchr(b, ';', bn)) bn = (const char *)memchr(b, ';', bn) - b;
            if (!bn || bn > 200) return 400;
            r->boundary = (span){b, bn};
        }
    }
    r->body = (span){end + 4, len};
    return in->n - (end + 4 - in->p) >= len ? 200 : 0;
}

int span_is(span s, const char *t) { return s.n == strlen(t) && !memcmp(s.p, t, s.n); }

span form_field(const request *r, const char *name) {
    span none = {0};
    if (!r->boundary.n) return none;
    char mark[208] = "\r\n--", want[64];
    memcpy(mark + 4, r->boundary.p, r->boundary.n);
    size_t mn = 4 + r->boundary.n, wn = strlen(name) + 8;
    if (wn >= sizeof want) return none;
    strcat(strcat(strcpy(want, " name=\""), name), "\"");
    const char *p = r->body.p, *end = p + r->body.n;
    if (r->body.n < mn - 2 || memcmp(p, mark + 2, mn - 2)) return none;
    for (p += mn - 2; end - p > 2 && p[0] == '\r' && p[1] == '\n';) {
        const char *head = p, *e = memmem(p, end - p, "\r\n\r\n", 4);
        if (!e) return none;
        p = e + 4;
        const char *next = memmem(p, end - p, mark, mn);
        if (!next) return none;
        size_t n;
        const char *d = header(head, e, "Content-Disposition", &n);
        if (d && memmem(d, n, want, wn)) return (span){p, next - p};
        p = next + mn;
    }
    return none;
}

void json_string(buf *b, const char *s) {
    buf_str(b, "\"");
    for (; *s; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\') buf_add(b, "\\", 1);
        if (c < 0x20) {
            char *u = fmt("\\u%04x", c);
            buf_str(b, u);
            free(u);
        } else buf_add(b, s, 1);
    }
    buf_str(b, "\"");
}
