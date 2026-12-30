// edit.c: the text being dictated. It is frozen text with one slot where the voice goes: the
// slot shows what whisper hears in the current piece of audio, or, while that is nothing yet,
// the text that was selected there (so a selection is replaced only once something is said).
// An edit (a click, a selection, a key) first freezes the slot as it is, then works on the plain
// text; afterwards the slot opens again at the caret or the selection.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dictate.h"

static buf pre, orig, post, live, disp;
static size_t live_over; // so much of live is settled
static int backward;          // the selection was made from right to left
static int editing;           // between ed_freeze and ed_open_slot: disp is the plain text
static size_t anchor, caret;  // while editing

static void set(buf *b, const char *s, size_t n) {
    b->n = 0;
    buf_add(b, s, n);
}

static uint32_t cp_at(const char *s, size_t o, size_t *len) {
    const unsigned char *p = (const unsigned char *)s + o;
    uint32_t c = p[0];
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    if (n > 1) {
        c &= 0xff >> (n + 1);
        for (int i = 1; i < n; i++) {
            if ((p[i] & 0xc0) != 0x80) {
                n = 1;
                c = 0xfffd;
                break;
            }
            c = c << 6 | (p[i] & 0x3f);
        }
    }
    if (len) *len = n;
    return c;
}

static size_t put_cp(char *o, uint32_t c) {
    if (c < 0x80) return o[0] = c, 1;
    if (c < 0x800) return o[0] = 0xc0 | c >> 6, o[1] = 0x80 | (c & 0x3f), 2;
    if (c < 0x10000) return o[0] = 0xe0 | c >> 12, o[1] = 0x80 | (c >> 6 & 0x3f), o[2] = 0x80 | (c & 0x3f), 3;
    return o[0] = 0xf0 | c >> 18, o[1] = 0x80 | (c >> 12 & 0x3f), o[2] = 0x80 | (c >> 6 & 0x3f), o[3] = 0x80 | (c & 0x3f), 4;
}

// Latin and Greek capitals, with the accented ones; anything else stays.
uint32_t ed_lower(uint32_t c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 0xc0 && c <= 0xde && c != 0xd7)) return c + 0x20;
    if (c >= 0x391 && c <= 0x3a9 && c != 0x3a2) return c + 0x20;
    if ((c >= 0x100 && c <= 0x12f) || (c >= 0x132 && c <= 0x137) || (c >= 0x14a && c <= 0x177) || (c >= 0x1e00 && c <= 0x1e95) || (c >= 0x1ea0 && c <= 0x1eff))
        return c | 1; // Polish, Vietnamese...: a capital, and its small one after it
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e) || c == 0x1af) return c + (c & 1);
    switch (c) {
    case 0x178: return 0xff;
    case 0x1a0: return 0x1a1;
    case 0x386: return 0x3ac;
    case 0x388: return 0x3ad;
    case 0x389: return 0x3ae;
    case 0x38a: return 0x3af;
    case 0x38c: return 0x3cc;
    case 0x38e: return 0x3cd;
    case 0x38f: return 0x3ce;
    }
    return c;
}
static int is_upper(uint32_t c) { return ed_lower(c) != c; }

int ed_is_upper(const char *s) { return is_upper(cp_at(s, 0, NULL)); }

static int is_space(uint32_t c) { return c == ' ' || c == '\t' || c == '\n'; }

// an emoji, or what joins or changes one
int ed_emoji(uint32_t c) { return (c >= 0x1f000 && c <= 0x1faff) || (c >= 0x2600 && c <= 0x27bf) || (c >= 0x2b00 && c <= 0x2bff) || c == 0xfe0f || c == 0x200d; }

int ed_word_char(uint32_t c) {
    if (c < 0x80) return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    return !(ed_emoji(c) || c == 0xab || c == 0xbb || c == 0xb7 || c == 0x387 || (c >= 0x2010 && c <= 0x206f)); // «» · and the punctuation block
}

// The voice's text as it goes into the slot: a space where it meets other text, and, in the middle
// of a sentence, without the capital letter and the full stop that whisper gives every piece.
static void adjusted(buf *out) {
    out->n = 0;
    buf_add(out, "", 0);
    const char *s = live.p ? live.p : "";
    size_t n = strlen(s);
    while (n && is_space((unsigned char)s[n - 1])) n--;
    while (n && is_space((unsigned char)*s)) s++, n--;
    if (!n) return;
    // what is before and after, past the spaces
    size_t i = pre.n;
    while (i && is_space((unsigned char)pre.p[i - 1])) i--;
    int glued_before = pre.n && !is_space((unsigned char)pre.p[pre.n - 1]);
    int mid_sentence = 0;
    if (i) {
        size_t k = i - 1;
        while (k && ((unsigned char)pre.p[k] & 0xc0) == 0x80) k--;
        uint32_t last = cp_at(pre.p, k, NULL);
        mid_sentence = !(last == '.' || last == '!' || last == '?' || last == ';' || last == 0x37e || last == 0x2026 || last == ':' || ed_emoji(last));
    }
    size_t j = 0;
    while (j < post.n && post.p[j] == ' ') j++;
    int text_after = j < post.n && post.p[j] != '\n';
    uint32_t first_len;
    size_t fl;
    uint32_t first = cp_at(s, 0, &fl);
    first_len = fl;
    if (glued_before && !(first == ',' || first == '.' || first == ';' || first == ':' || first == '!' || first == '?' || first == ')' || words_mark_first(s)))
        buf_add(out, " ", 1);
    if (mid_sentence && is_upper(first)) {
        uint32_t second = first_len < n ? cp_at(s, first_len, NULL) : 0;
        if (!is_upper(second)) { // not an acronym
            char tmp[4];
            buf_add(out, tmp, put_cp(tmp, ed_lower(first)));
            s += first_len, n -= first_len;
        }
    }
    if (text_after && n >= 1 && s[n - 1] == '.' && !(n >= 2 && s[n - 2] == '.')) n--;
    buf_add(out, s, n);
    if (text_after && post.n && !is_space((unsigned char)post.p[0])) {
        uint32_t nx = cp_at(post.p, 0, NULL);
        if (ed_word_char(nx) || ed_emoji(nx) || nx == 0xab || nx == '(') buf_add(out, " ", 1);
    }
}

static size_t slot_len, slot_over, pre_len; // pre_len: so much of pre is shown

static void compose(void) {
    buf a = {0};
    adjusted(&a);
    disp.n = 0;
    pre_len = pre.n;
    if (a.n && words_mark_first(a.p)) // «ερωτηματικό», or another mark, was said after a sentence that is here already: its mark goes
        pre_len -= words_marks_before(pre.p, pre.p + pre_len);
    buf_add(&disp, pre.p ? pre.p : "", pre_len);
    if (a.n) {
        buf_add(&disp, a.p, a.n);
        slot_len = a.n;
        slot_over = live_over ? live_over + (*a.p == ' ') : 0;
        if (slot_over > a.n) slot_over = a.n;
    } else {
        buf_add(&disp, orig.p ? orig.p : "", orig.n);
        slot_len = slot_over = orig.n;
    }
    buf_add(&disp, post.p ? post.p : "", post.n);
    buf_free(&a);
}

void ed_reset(void) {
    set(&pre, "", 0), set(&orig, "", 0), set(&post, "", 0), set(&live, "", 0);
    backward = editing = 0;
    compose();
}

void ed_live(const char *s, size_t over) {
    set(&live, s, strlen(s));
    live_over = over;
    compose();
}

const char *ed_text(void) { return disp.p ? disp.p : ""; }
size_t ed_len(void) { return disp.n; }

void ed_slot(size_t *s, size_t *e) {
    *s = pre_len;
    *e = pre_len + slot_len;
}
size_t ed_over(void) { return pre_len + slot_over; }
int ed_frozen(void) { return pre.n || post.n || (orig.n && !(live.p && *live.p)); }
int ed_hearing(void) { return live.p && *live.p; }

void ed_sel(size_t *a, size_t *c) {
    if (editing) {
        *a = anchor, *c = caret;
        return;
    }
    size_t s = pre_len, e = pre_len + slot_len;
    if (ed_hearing()) *a = *c = e;
    else if (backward) *a = e, *c = s;
    else *a = s, *c = e;
}

void ed_freeze(void) {
    if (editing) return;
    ed_sel(&anchor, &caret);
    editing = 1;
}

void ed_open_slot(void) {
    if (!editing) return;
    size_t s = anchor < caret ? anchor : caret, e = anchor < caret ? caret : anchor;
    buf d = {0};
    buf_add(&d, disp.p ? disp.p : "", disp.n);
    set(&pre, d.p, s);
    set(&orig, d.p + s, e - s);
    set(&post, d.p + e, d.n - e);
    buf_free(&d);
    backward = caret < anchor;
    set(&live, "", 0);
    editing = 0;
    compose();
}

// ---- while editing ----

static uint32_t at(size_t o) { return o < disp.n ? cp_at(disp.p, o, NULL) : 0; }
static size_t cp_prev(size_t o) {
    if (!o) return 0;
    o--;
    while (o && ((unsigned char)disp.p[o] & 0xc0) == 0x80) o--;
    return o;
}
static size_t cp_next(size_t o) {
    if (o >= disp.n) return disp.n;
    size_t l;
    cp_at(disp.p, o, &l);
    return o + l < disp.n ? o + l : disp.n;
}
// An emoji may be of more than one: how it looks, its skin, and others that are joined to it. It is one letter to the keys.
static int goes_on(uint32_t c) { return c == 0xfe0f || c == 0x200d || (c >= 0x1f3fb && c <= 0x1f3ff); }
size_t ed_prev(size_t o) {
    o = cp_prev(o);
    while (o && (goes_on(at(o)) || at(cp_prev(o)) == 0x200d)) o = cp_prev(o);
    return o;
}
size_t ed_next(size_t o) {
    int joined;
    do {
        joined = at(o) == 0x200d;
        o = cp_next(o);
    } while (o < disp.n && (joined || goes_on(at(o))));
    return o;
}

// the word (or run of spaces, or of other marks) around o, for a double click
void ed_word_at(size_t o, size_t *s, size_t *e) {
    if (o >= disp.n && o) o = ed_prev(disp.n);
    uint32_t c = at(o);
    int kind = ed_word_char(c) ? 1 : is_space(c) ? 2 : 3;
#define KIND(x) (ed_word_char(x) ? 1 : is_space(x) ? 2 : 3)
    size_t a = o, b = o;
    while (a && KIND(at(ed_prev(a))) == kind) a = ed_prev(a);
    while (b < disp.n && KIND(at(b)) == kind) b = ed_next(b);
#undef KIND
    *s = a, *e = b;
}
// Ctrl+Left and Ctrl+Right: to the start of this or the previous word, to the end of this or the next
size_t ed_word_left(size_t o) {
    while (o && !ed_word_char(at(ed_prev(o)))) o = ed_prev(o);
    while (o && ed_word_char(at(ed_prev(o)))) o = ed_prev(o);
    return o;
}
size_t ed_word_right(size_t o) {
    while (o < disp.n && !ed_word_char(at(o))) o = ed_next(o);
    while (o < disp.n && ed_word_char(at(o))) o = ed_next(o);
    return o;
}

void ed_set_sel(size_t a, size_t c) {
    anchor = a < disp.n ? a : disp.n;
    caret = c < disp.n ? c : disp.n;
}

// ed_replace puts s in place of the selection, the caret after it.
void ed_replace(const char *s) {
    size_t a = anchor < caret ? anchor : caret, b = anchor < caret ? caret : anchor, n = strlen(s);
    buf d = {0};
    buf_add(&d, disp.p, a);
    buf_add(&d, s, n);
    buf_add(&d, disp.p + b, disp.n - b);
    buf_free(&disp);
    disp = d;
    anchor = caret = a + n;
}

// ed_delete removes the selection, or else from the caret to o.
void ed_delete(size_t o) {
    if (anchor == caret) anchor = o;
    ed_replace("");
}
