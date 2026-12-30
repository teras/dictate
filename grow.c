// A dictation comes again and again, each time with more at its end. Its sentences that are over, with a pause after them, are kept with
// their text, and only what comes after them is heard anew: a long dictation is as quick as a short one.
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "server.h"

#define LONG (8.0 * BYTES_PER_SEC)  // what goes on is not cut before it is so long
#define PAUSE 0.4                   // seconds of quiet between two sentences
#define KEPT 4                      // dictations at once

static struct {
    buf pcm, text; // what is over
    double last;
} kept[KEPT];

static struct { // what was heard last: may a part of it be kept
    buf pcm;
    char *text;
    int of; // the place in kept that it goes on from, -1: none
} just;

static struct { // the last pause that was looked at, and what is said up to it: it may be over once more comes after it
    buf pcm;
    char *text;
} upto;

// ends says whether text begins with a whole sentence, one, or more, as part has it.
static int ends(const char *text, const char *part) {
    size_t n = strlen(part);
    if (!n || strncmp(text, part, n) || text[n] != ' ') return 0;
    return strchr(".!?;", part[n - 1]) != NULL || (n >= 3 && !memcmp(part + n - 3, "…", 3)) || (n >= 3 && !memcmp(part + n - 3, "。", 3));
}

char *grow_hear(const char *pcm, size_t n, hearing hear, char **over, char **err) {
    *over = NULL;
    int of = -1;
    for (int i = 0; i < KEPT; i++)
        if (kept[i].pcm.n && kept[i].pcm.n <= n && (of < 0 || kept[i].pcm.n > kept[of].pcm.n) && !memcmp(kept[i].pcm.p, pcm, kept[i].pcm.n)) of = i;
    size_t from = of < 0 ? 0 : kept[of].pcm.n;
    char *rest = hear(pcm + from, n - from, err);
    free(just.text);
    just.text = NULL;
    just.pcm.n = 0;
    if (!rest) return NULL;
    buf_add(&just.pcm, pcm, n);
    just.text = rest;
    just.of = of;
    if (of >= 0) {
        kept[of].last = now();
        *over = strdup(kept[of].text.p);
    }
    return strdup(rest);
}

void grow_keep(hearing hear) {
    if (!just.text) return;
    size_t from = just.of < 0 ? 0 : kept[just.of].pcm.n, n = just.pcm.n;
    if (n - from < LONG) return;
    size_t cut = pause_in(just.pcm.p + from, n - from, PAUSE);
    if (!cut) return;
    const char *pcm = just.pcm.p + from;
    if (!upto.text || upto.pcm.n != cut || memcmp(upto.pcm.p, pcm, cut)) {
        char *err = NULL;
        free(upto.text);
        upto.text = hear(pcm, cut, &err);
        free(err);
        upto.pcm.n = 0;
        buf_add(&upto.pcm, pcm, cut);
    }
    const char *part = upto.text;
    if (part && ends(just.text, part)) { // cut there it says the same as with what follows: the sentence is over
        int at = just.of;
        if (at < 0) {
            at = 0;
            for (int i = 1; i < KEPT; i++)
                if (kept[i].last < kept[at].last) at = i;
            kept[at].pcm.n = kept[at].text.n = 0;
        }
        buf_add(&kept[at].pcm, pcm, cut);
        if (kept[at].text.n) buf_str(&kept[at].text, " ");
        buf_str(&kept[at].text, part);
        kept[at].last = now();
    }
    free(just.text);
    just.text = NULL;
}

void grow_forget(void) {
    for (int i = 0; i < KEPT; i++) {
        buf_free(&kept[i].pcm);
        buf_free(&kept[i].text);
        kept[i].last = 0;
    }
    buf_free(&just.pcm);
    buf_free(&upto.pcm);
    free(upto.text);
    upto.text = NULL;
    free(just.text);
    just.text = NULL;
}
