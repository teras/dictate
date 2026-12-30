// The words that a model does not know, put right after it: ~/.config/dictate/words.txt has one to a line, as it is written and then as it
// may be heard.
//
//   Zorbel = ζόρμπελ, sorbell
//
// A phrase that is right though such a word is in it is given as itself: νότος και βορράς = νότος και βορράς
//
// Whole words are looked for, whatever their capitals and their Greek accents; a name may be heard as more than one word.
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "server.h"

// next is the letter at *p, which goes after it, without its capital and its accent (0 at the end).
static uint32_t next(const char **p, const char *end) {
    const unsigned char *s = (const unsigned char *)*p;
    if (*p >= end) return 0;
    int n = *s < 0x80 ? 1 : *s >= 0xf0 ? 4 : *s >= 0xe0 ? 3 : *s >= 0xc0 ? 2 : 1;
    if (n > end - *p) n = 1;
    uint32_t c = n == 1 ? *s : *s & (0x7f >> n);
    for (int i = 1; i < n; i++) c = c << 6 | (s[i] & 0x3f);
    *p += n;
    switch (c = ed_lower(c)) {
    case 0x3ac: return 0x3b1; // ά
    case 0x3ad: return 0x3b5; // έ
    case 0x3ae: return 0x3b7; // ή
    case 0x3aa: case 0x3af: case 0x3ca: case 0x390: return 0x3b9; // ί ϊ ΐ
    case 0x3cc: return 0x3bf; // ό
    case 0x3ab: case 0x3cd: case 0x3cb: case 0x3b0: return 0x3c5; // ύ ϋ ΰ
    case 0x3ce: return 0x3c9; // ώ
    case 0x3c2: return 0x3c3; // ς
    case '\t': case '\n': case '\r': case 0xa0: return ' ';
    }
    return c;
}

static size_t marks_at(const char *p);

// heard is how long the text at p is, when it begins with the word (0: it does not, or goes on as another word).
// loose: there may be marks between its words, as in «emoji, χαμόγελο».
static size_t heard(const char *p, const char *end, const char *word, const char *word_end, int loose) {
    const char *at = p;
    for (const char *w = word; w < word_end;) {
        uint32_t c = next(&w, word_end);
        size_t between = loose && c == ' ' ? marks_at(at) : 0;
        if (between) at += between;
        else if (next(&at, end) != c) return 0;
        while (c == ' ' && at < end && *at == ' ') at++; // however many spaces
        while (c == ' ' && w < word_end && *w == ' ') w++;
    }
    const char *after = at;
    uint32_t c = next(&after, end);
    return c && ed_word_char(c) ? 0 : (size_t)(at - p);
}

static void cut(const char **a, const char **z) {
    while (*a < *z && (**a == ' ' || **a == '\t' || **a == '\r')) ++*a;
    while (*z > *a && ((*z)[-1] == ' ' || (*z)[-1] == '\t' || (*z)[-1] == '\r')) --*z;
}

char *words_right(const char *text, const char *list) {
    buf out = {0};
    buf_add(&out, "", 0);
    const char *end = text + strlen(text);
    int within = 0; // a word goes on
    for (const char *p = text; p < end;) {
        const char *right = NULL, *right_end = NULL;
        size_t most = 0;
        int itself = 0;
        for (const char *line = list; !within && *line;) {
            const char *z = line + strcspn(line, "\n"), *eq = memchr(line, '=', z - line);
            if (*line != '#' && eq) {
                const char *a = line, *b = eq;
                cut(&a, &b);
                for (const char *w = eq + 1, *comma; a < b && w <= z; w = comma + 1) { // the one that takes the most of the text
                    if (!(comma = memchr(w, ',', z - w))) comma = z;
                    const char *x = w, *y = comma;
                    cut(&x, &y);
                    size_t n = x < y ? heard(p, end, x, y, 0) : 0;
                    // a phrase that is given as itself is left as it stands: it holds a word that is put right elsewhere
                    if (n > most) most = n, right = a, right_end = b, itself = b - a == y - x && !memcmp(a, x, b - a);
                }
            }
            line = *z ? z + 1 : z;
        }
        if (most) {
            if (itself) buf_add(&out, p, most);
            else buf_add(&out, right, right_end - right);
            p += most;
            within = 1;
            continue;
        }
        const char *from = p;
        within = ed_word_char(next(&p, end));
        buf_add(&out, from, p - from);
    }
    return out.p;
}

char *words_file(char *text) {
    char *path = conf_path("words.txt"), *list = read_file(path);
    free(path);
    if (!list) return text;
    char *right = words_right(text, list);
    free(list);
    free(text);
    return right;
}

// ---- the marks that are said: marks.txt ----
// In Greek a question is most often a statement in another tone, and the model, which does not hear the tone, ends it with
// a full stop. So one says «ερωτηματικό» after it, and gets the mark, in the place of whatever marks the model wrote around it. The
// same for the other marks of a sentence. An emoji, or any other symbol, is written wherever its name is said.
//
//   ... = τελίτσες, τελείτσες | οι, τις, *ες
//
// After the | are the words that show, before it, that one talks about the mark; a line that begins with | has those of all marks.

// marks_at and marks_before are how many bytes of marks and spaces there are from p on, and before p back to start: however
// many, and of more than a byte too.
static size_t mark_at(const char *p) {
    static const char *const wide[] = {"…", "–", "—", "·", "\u037e", "\u0387", "\u00a0"};
    if (*p && strchr(" .,;:!?-", *p)) return 1;
    for (size_t i = 0; i < sizeof wide / sizeof *wide; i++)
        if (!strncmp(p, wide[i], strlen(wide[i]))) return strlen(wide[i]);
    return 0;
}
static size_t marks_at(const char *p) {
    size_t n = 0;
    for (size_t k; (k = mark_at(p + n));) n += k;
    return n;
}
size_t words_marks_before(const char *start, const char *p) {
    const char *a = p;
    for (int found = 1; found;) {
        found = 0;
        for (size_t k = 1; k <= 3 && !found && k <= (size_t)(a - start); k++)
            if (mark_at(a - k) == k) a -= k, found = 1;
    }
    return p - a;
}

// quote_at is how many bytes of a quotation mark, Greek or English, are at p: one that opens, or one that closes.
static size_t quote_at(const char *p, int closes) {
    static const char *const both[2][6] = {{"«", "“", "„", "‘", "\"", "'"}, {"»", "”", "“", "’", "\"", "'"}};
    for (size_t i = 0; i < 6; i++)
        if (!strncmp(p, both[closes][i], strlen(both[closes][i]))) return strlen(both[closes][i]);
    return 0;
}

// stop_at is how many bytes of a mark that ends a sentence, or a part of it, are at p.
static size_t stop_at(const char *p) { return *p && strchr(" -", *p) ? 0 : !strncmp(p, "–", 3) || !strncmp(p, "—", 3) || !strncmp(p, "\u00a0", 2) ? 0 : mark_at(p); }

// among: the word from a to end is one of the list's; *ες there is any that ends so.
static int among(const char *a, const char *end, const char *list, const char *list_end) {
    for (const char *w = list, *comma; w < list_end; w = comma + 1) {
        if (!(comma = memchr(w, ',', list_end - w))) comma = list_end;
        const char *x = w, *y = comma;
        cut(&x, &y);
        int tail = x < y && *x == '*';
        x += tail;
        if (x == y) continue;
        for (const char *q = a; q < end; next(&q, end)) {
            if (heard(q, end, x, y, 0) == (size_t)(end - q)) return 1;
            if (!tail) break;
        }
    }
    return 0;
}

typedef struct {
    const char *mark, *mark_end, *not_after, *not_after_end;
} said;

// line_read takes a line of the list apart: 0 when it is not of a mark. *names to *names_end is how it is said.
static int line_read(const char *line, const char *z, said *m, const char **names, const char **names_end) {
    const char *eq = memchr(line, '=', z - line);
    if (!eq || *line == '|') return 0;
    m->mark = line, m->mark_end = eq;
    cut(&m->mark, &m->mark_end);
    if (m->mark == m->mark_end || (*line == '#' && m->mark_end - m->mark > 1)) return 0; // # alone is a mark too
    const char *bar = memchr(eq, '|', z - eq);
    *names = eq + 1, *names_end = bar ? bar : z;
    m->not_after = bar ? bar + 1 : z, m->not_after_end = z;
    return 1;
}

// said_at is how long the name of a mark at p is (0: there is none), the longest of the list.
static size_t said_at(const char *p, const char *end, const char *list, said *found) {
    size_t most = 0;
    for (const char *line = list; *line;) {
        const char *z = line + strcspn(line, "\n"), *w, *names_end;
        said m;
        if (line_read(line, z, &m, &w, &names_end))
            for (const char *comma; w < names_end; w = comma + 1) {
                if (!(comma = memchr(w, ',', names_end - w))) comma = names_end;
                const char *x = w, *y = comma;
                cut(&x, &y);
                size_t n = x < y ? heard(p, end, x, y, !stop_at(m.mark)) : 0;
                if (n > most) most = n, *found = m;
            }
        line = *z ? z + 1 : z;
    }
    return most;
}

// spoken_of: the word before (up to end) shows that the mark is what one talks about, and does not ask for it.
static int spoken_of(const char *text, const char *end, const char *list, const said *m) {
    const char *a = end;
    while (a > text && !strchr(" \n.,;!?", a[-1])) a--;
    if (a == end) return 0;
    if (among(a, end, m->not_after, m->not_after_end)) return 1;
    for (const char *line = list; *line;) {
        const char *z = line + strcspn(line, "\n");
        if (*line == '|' && among(a, end, line + 1, z)) return 1;
        line = *z ? z + 1 : z;
    }
    return 0;
}

// emoji_put writes an emoji after what is in out, and gives where the text goes on: a sentence that was ended before it keeps its
// mark, a comma before it goes, and so does the full stop that the model wrote after it.
static const char *emoji_put(buf *out, const said *m, const char *after) {
    size_t b = out->n;
    while (b && out->p[b - 1] == ' ') b--;
    int spaced = b < out->n;
    if (b && out->p[b - 1] == ',') b--, spaced = 1;
    size_t k = b;
    while (k && ((unsigned char)out->p[--k] & 0xc0) == 0x80) {}
    const char *last = out->p + k;
    int alone = !b || stop_at(last) || ed_emoji(next(&last, out->p + b)); // it is in no sentence
    out->n = b;
    if (b && spaced) buf_add(out, " ", 1);
    buf_add(out, m->mark, m->mark_end - m->mark);
    const char *then = after;
    if (alone) then += marks_at(then);
    else
        while (*then == '.' || !strncmp(then, "…", 3)) then += *then == '.' ? 1 : 3;
    return then > after && *then && then[-1] == ' ' ? then - 1 : then;
}

char *words_marks(char *text, const char *list) {
    buf out = {0};
    buf_add(&out, "", 0);
    const char *end = text + strlen(text);
    int within = 0;
    for (const char *p = text; p < end;) {
        said m;
        size_t n = within ? 0 : said_at(p, end, list, &m);
        if (n && !stop_at(m.mark)) {
            const char *first = m.mark;
            if (ed_emoji(next(&first, m.mark_end))) p = emoji_put(&out, &m, p + n);
            else buf_add(&out, m.mark, m.mark_end - m.mark), p += n;
            continue;
        }
        if (n) {
            const char *after = p + n;
            size_t b = out.n; // without the spaces, and then without the marks
            size_t inner = strspn(after, ".,;!?"), close = quote_at(after + inner, 1);
            for (size_t k = 1; close && k <= 3 && k <= b; k++)
                if (quote_at(out.p + b - k, 0) == k) { // the word alone is in quotation marks: they are the model's, and go with it
                    b -= k;
                    after += inner + close;
                    close = 0;
                }
            while (b && out.p[b - 1] == ' ') b--;
            size_t s = b - words_marks_before(out.p, out.p + b);
            const char *then = after;
            while (*then == ' ') then++;
            const char *peek = then;
            uint32_t c = next(&peek, end);
            // it is the end of something: a mark before it or after it, nothing after it, or a capital
            int ends = s < b || mark_at(then) || quote_at(then, 1) || !*then || (ed_word_char(c) && ed_is_upper(then));
            if (ends && !(s == b && spoken_of(out.p, out.p + b, list, &m))) {
                out.n = s;
                out.p[s] = 0;
                buf_add(&out, m.mark, m.mark_end - m.mark);
                p = after;
                if (mark_at(then)) { // what is marked after it goes too, but for the space before what follows
                    p = then + marks_at(then);
                    if (*p && p[-1] == ' ') p--;
                }
                continue;
            }
        }
        const char *from = p;
        within = ed_word_char(next(&p, end));
        buf_add(&out, from, p - from);
    }
    free(text);
    return out.p;
}

size_t words_mark_first(const char *text) {
    size_t n = 0;
    for (size_t k; (k = stop_at(text + n));) n += k;
    const char *p = text + n;
    uint32_t c = next(&p, p + strlen(p));
    return c && ed_word_char(c) ? 0 : n; // .NET
}

void words_marks_after(char **over, char *text) {
    size_t m = words_mark_first(text);
    if (!m) return;
    size_t n = strlen(*over);
    n -= words_marks_before(*over, *over + n);
    char *asked = fmt("%.*s%.*s", (int)n, *over, (int)m, text);
    free(*over);
    *over = asked;
    m += strspn(text + m, " ");
    memmove(text, text + m, strlen(text + m) + 1);
}
