#define _GNU_SOURCE
// make test
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"

static int failures;
#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            fprintf(stderr, "FAIL %s: ", __func__); \
            fprintf(stderr, __VA_ARGS__);        \
            fputc('\n', stderr);                 \
            failures++;                          \
        }                                        \
    } while (0)

void copy_clipboard(const char *t) { (void)t; }
int paste(const char *t, int enter) { (void)t; (void)enter; return 0; }

static void segments_keep_words_split_across_them(void) {
    const char *json = "{\"task\":\"transcribe\",\"text\":\"ignored\",\"segments\":["
                       "{\"id\":0,\"text\":\" \\u0388\\u03c7\\u03b5\\u03b9 και άλλα β\",\"words\":[{\"word\":\"x\",\"text\":\"no\"}]},"
                       "{\"id\":1,\"text\":\"ιβλία.\",\"start\":1.5},"
                       "{\"id\":2,\"text\":\" Ζυγίζει 1,15 kg μ\"},{\"text\":\"αζί  με τη θήκη.\\n\"}]}";
    size_t over;
    char *got = segments_text(json, &over);
    const char *want = "Έχει και άλλα βιβλία. Ζυγίζει 1,15 kg μαζί με τη θήκη.";
    CHECK(got && !strcmp(got, want), "got \"%s\"", got ? got : "(null)");
    free(got);
    got = segments_text("{\"segments\":[]}", &over);
    CHECK(over == 0, "%zu of nothing", over);
    CHECK(got && !*got, "no segments gave \"%s\"", got ? got : "(null)");
    free(got);
    CHECK(segments_text("{\"segments\":[", &over) == NULL, "broken JSON was read");
}

// tone is seconds of a tone of amplitude amp (out of 32767)
static void tone(buf *b, double seconds, double amp) {
    int n = seconds * SAMPLE_RATE;
    for (int i = 0; i < n; i++) {
        short v = amp * sin(i * 2 * M_PI * 220 / SAMPLE_RATE);
        unsigned char le[2] = {v & 255, (v >> 8) & 255};
        buf_add(b, le, 2);
    }
}

static void speech_tells_silence_and_a_click_from_speech(void) {
    buf all = {0};
    tone(&all, 3, 8000);
    size_t at = all.n;
    tone(&all, 1, 30);
    double s = speech_in(all.p + at, all.n - at, all.p, all.n);
    CHECK(s < MIN_SPEECH, "silence counted as %.2fs of speech", s);
    buf_free(&all);

    tone(&all, 3, 8000);
    at = all.n;
    tone(&all, 0.4, 30);
    tone(&all, 0.04, 20000);
    tone(&all, 0.4, 30);
    s = speech_in(all.p + at, all.n - at, all.p, all.n);
    CHECK(s < MIN_SPEECH, "a click counted as %.2fs of speech", s);
    buf_free(&all);

    tone(&all, 3, 8000);
    at = all.n;
    tone(&all, 0.5, 8000);
    s = speech_in(all.p + at, all.n - at, all.p, all.n);
    CHECK(s >= MIN_SPEECH, "half a second of speech counted as %.2fs", s);
    buf_free(&all);

    tone(&all, 3, 8000); // little was said, and then nothing for long
    tone(&all, 60, 30);
    at = all.n;
    tone(&all, 1, 30);
    s = speech_in(all.p + at, all.n - at, all.p, all.n);
    CHECK(s < MIN_SPEECH, "silence after a long silence counted as %.2fs of speech", s);
    buf_free(&all);
}

static void wav_header_is_right(void) {
    unsigned char h[44];
    wav_header(h, 32000);
    CHECK(!memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVEfmt ", 8) && !memcmp(h + 36, "data", 4), "tags");
    CHECK(h[40] == (32000 & 255) && h[41] == (32000 >> 8), "data size");
    CHECK(h[24] == (16000 & 255) && h[25] == (16000 >> 8), "rate");
}


#define TEXT_IS(want) CHECK(!strcmp(ed_text(), want), "text \"%s\", want \"%s\"", ed_text(), want)

// find gives the offset of s in the text
static size_t find(const char *s) { return strstr(ed_text(), s) - ed_text(); }

static void a_selection_is_replaced_by_what_is_said(void) {
    ed_reset();
    ed_live("Το μικρό τρένο.", 0);
    TEXT_IS("Το μικρό τρένο.");
    size_t a, c;
    ed_sel(&a, &c);
    CHECK(a == c && c == ed_len(), "caret not at the end while hearing");

    // a double click on "μικρό": the word is selected, and stays until something is said
    ed_freeze();
    size_t s, e;
    ed_word_at(find("μικρό") + 2, &s, &e);
    CHECK(s == find("μικρό") && e == s + strlen("μικρό"), "word %zu..%zu", s, e);
    ed_set_sel(s, e);
    ed_open_slot();
    TEXT_IS("Το μικρό τρένο.");
    CHECK(ed_frozen() && !ed_hearing(), "slot state");
    ed_live("", 0);
    TEXT_IS("Το μικρό τρένο.");
    // whisper's capital and full stop go, in the middle of a sentence
    ed_live(" Παλιό.", 0);
    TEXT_IS("Το παλιό τρένο.");

    // a click at the end: what is said next comes after, with a space, capital after a full stop
    ed_freeze();
    ed_set_sel(ed_len(), ed_len());
    ed_open_slot();
    ed_live("Τι καιρός;", 0);
    TEXT_IS("Το παλιό τρένο. Τι καιρός;");

    // a click in the middle of a word's end: glued to the text after, a space is put
    ed_freeze();
    size_t at = find("τρένο") ; // before τρένο
    ed_set_sel(at, at);
    ed_open_slot();
    ed_live("Κόκκινο.", 0);
    TEXT_IS("Το παλιό κόκκινο τρένο. Τι καιρός;");

    // an acronym keeps its capitals
    ed_freeze();
    at = find(" τρένο");
    ed_set_sel(at, at);
    ed_open_slot();
    ed_live("NASA", 0);
    TEXT_IS("Το παλιό κόκκινο NASA τρένο. Τι καιρός;");
}

static void what_is_settled_is_told_from_what_is_not(void) {
    size_t over, a, z;
    char *got = segments_text("{\"segments\":[{\"text\":\"Ένα.  Δύο.\"},{\"text\":\" Και τρ\"}]}", &over);
    CHECK(!strcmp(got, "Ένα. Δύο. Και τρ") && over == strlen("Ένα. Δύο."), "%zu of \"%s\"", over, got);
    free(got);
    got = segments_text("{\"segments\":[{\"text\":\"Ένα.\"},{\"text\":\"\"}]}", &over);
    CHECK(!strcmp(got, "Ένα.") && over == strlen(got), "%zu of \"%s\"", over, got);
    free(got);
    ed_reset();
    ed_live("Ένα. Δύο", strlen("Ένα."));
    CHECK(ed_over() == strlen("Ένα."), "%zu", ed_over());
    ed_freeze();
    ed_open_slot();
    ed_live("Τρία. Τέσσερα", strlen("Τρία."));
    ed_slot(&a, &z);
    CHECK(!strncmp(ed_text() + ed_over(), " Τέσσερα", strlen(" Τέσσερα")) && ed_over() > a && ed_over() < z, "%zu of \"%s\"", ed_over(), ed_text());
    ed_live("", 0);
}

static void the_keyboard_edits_letters_not_bytes(void) {
    ed_reset();
    ed_live("Τι καιρός;", 0);
    ed_freeze();
    size_t a, c;
    ed_sel(&a, &c);
    ed_delete(ed_prev(c)); // ;
    ed_sel(&a, &c);
    ed_delete(ed_prev(c)); // ς, two bytes
    TEXT_IS("Τι καιρό");
    ed_replace("ς!");
    TEXT_IS("Τι καιρός!");
    ed_sel(&a, &c);
    CHECK(ed_word_left(c) == find("καιρός"), "Ctrl+Left to %zu", ed_word_left(c));
    CHECK(ed_word_right(0) == strlen("Τι"), "Ctrl+Right to %zu", ed_word_right(0));
    ed_set_sel(0, strlen("Τι "));
    ed_delete(0); // the selection goes, not the letter before it
    TEXT_IS("καιρός!");
    ed_set_sel(ed_len(), 0);
    ed_open_slot();
    ed_live("", 0);
    TEXT_IS("καιρός!");
    ed_sel(&a, &c);
    CHECK(c == 0 && a == ed_len(), "a selection made right to left keeps its direction");
    ed_live("Βρέχει.", 0);
    TEXT_IS("Βρέχει.");
}

static int asked(const char *text, size_t n, request *r) {
    // in a buffer of just its size, so that a step beyond it is seen
    static buf b;
    free(b.p);
    b = (buf){malloc(n ? n : 1), n, n};
    memcpy(b.p, text, n);
    return request_read(&b, r);
}
#define ASKED(text, r) asked(text, strlen(text), r)

static void a_request_comes_whole_or_not_at_all(void) {
    const char *all = "POST /inference HTTP/1.1\r\nHost: x\r\ncontent-type: multipart/form-data; boundary=\"-B-\"\r\n"
                      "Expect: 100-continue\r\nContent-Length: 162\r\n\r\n"
                      "---B-\r\nContent-Disposition: form-data; name=\"prompt\"\r\n\r\nΝαι\r\n"
                      "---B-\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a\"\r\n\r\n\r\n--x\r\n---B---\r\n";
    size_t n = strlen(all), head = strstr(all, "\r\n\r\n") + 4 - all;
    char sized[600];
    snprintf(sized, sizeof sized, "%.*sContent-Length: %zu%s", (int)(strstr(all, "Content-Length") - all), all, n - head, all + head - 4);
    n = strlen(sized);
    request r;
    for (size_t i = 0; i < n; i++) CHECK(asked(sized, i, &r) == 0, "whole after %zu of %zu", i, n);
    CHECK(asked(sized, n, &r) == 200 && r.waits && span_is(r.method, "POST") && span_is(r.path, "/inference"), "not read");
    CHECK(span_is(form_field(&r, "prompt"), "Ναι"), "the prompt");
    CHECK(span_is(form_field(&r, "file"), "\r\n--x"), "the file");
    CHECK(!form_field(&r, "fil").p && !form_field(&r, "language").p, "a field that is not there");

    CHECK(ASKED("GET / HTTP/1.1\r\n\r\n", &r) == 200 && !r.body.n && !form_field(&r, "file").p, "without a body");
    CHECK(ASKED("rubbish\r\n\r\n", &r) == 400, "rubbish");
    CHECK(ASKED("POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n", &r) == 400, "a length below 0");
    CHECK(ASKED("POST / HTTP/1.1\r\nContent-Length: 99999999999999999999999\r\n\r\n", &r) == 413, "a length beyond all");
    CHECK(ASKED("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", &r) == 411, "chunks");
    char *big = calloc(1, MAX_HEAD + 2);
    memset(big, 'x', MAX_HEAD + 1);
    CHECK(asked(big, MAX_HEAD + 1, &r) == 431, "a head without an end");
    free(big);
}

static void a_wav_is_known_by_its_head(void) {
    unsigned char w[44 + 6] = {0};
    size_t n = 0;
    wav_header(w, 6);
    memcpy(w + 44, "abcdef", 6);
    const char *p = wav_pcm((char *)w, sizeof w, &n);
    CHECK(p == (char *)w + 44 && n == 6, "%zu bytes", n);
    for (size_t i = 0; i < 44; i++) {
        char *cut = malloc(i ? i : 1);
        memcpy(cut, w, i);
        CHECK(!wav_pcm(cut, i, &n), "taken with %zu bytes", i);
        free(cut);
    }
    w[40] = w[41] = w[42] = w[43] = 0xff; // ffmpeg into a pipe
    CHECK(wav_pcm((char *)w, sizeof w, &n) && n == 6, "of unknown length: %zu", n);
    w[22] = 2;
    CHECK(!wav_pcm((char *)w, sizeof w, &n), "stereo is taken");
}

static void json_is_escaped(void) {
    buf b = {0};
    json_string(&b, "Γράφει \"ναι\"\n\\");
    CHECK(!strcmp(b.p, "\"Γράφει \\\"ναι\\\"\\u000a\\\\\""), "%s", b.p);
    buf_free(&b);
}

static void a_phrase_may_be_left_as_it_is(void) {
    const char *list = "Norvik = νότος βικ, νότος\nνότος και βορράς = νότος και βορράς\n";
    char *got = words_right("Νότος και βορράς, το πλοίο λέγεται νότος βικ. Νότος.", list);
    CHECK(!strcmp(got, "Νότος και βορράς, το πλοίο λέγεται Norvik. Norvik."), "\"%s\"", got);
    free(got);
}

static void a_question_is_asked_for(void) {
    char *list = read_file("marks.txt");
    static const char *both[][2] = {
        {"Το τρένο φεύγει. Ερωτηματικό.", "Το τρένο φεύγει;"}, {"Το τρένο φεύγει, ερωτηματικό.", "Το τρένο φεύγει;"},
        {"Το τρένο φεύγει ερωτηματικό", "Το τρένο φεύγει;"}, {"Το τρένο φεύγει; Ερωτηματικό.", "Το τρένο φεύγει;"},
        {"Το τρένο φεύγει;ερωτηματικο", "Το τρένο φεύγει;"}, {"Το τρένο φεύγει . ΕΡΩΤΗΜΑΤΙΚΟ !", "Το τρένο φεύγει;"},
        {"Ανοίγει το πρωί ερωτηματικό. Ναι.", "Ανοίγει το πρωί; Ναι."}, {"Ανοίγει το μεσημέρι ερωτηματικό Σωστά.", "Ανοίγει το μεσημέρι; Σωστά."},
        {"Βρέχει, ερωτηματικό, ή χιονίζει, ερωτηματικό.", "Βρέχει; ή χιονίζει;"}, {"Ερωτηματικό. Και μετά.", "; Και μετά."}, {"", ""},
        {"Το τρένο φεύγει... Ερωτηματικό...", "Το τρένο φεύγει;"}, {"Το τρένο φεύγει… Ερωτηματικό… Ναι.", "Το τρένο φεύγει; Ναι."},
        {"Το τρένο φεύγει . . . , ερωτηματικό . . . Ναι.", "Το τρένο φεύγει; Ναι."}, {"Το τρένο φεύγει - ερωτηματικό: ναι.", "Το τρένο φεύγει; ναι."},
        {"Το τρένο φεύγει —  Ερωτηματικό", "Το τρένο φεύγει;"}, {"Ανοίγει το βράδυ ερωτηματικό -", "Ανοίγει το βράδυ;"},
        {"Το τρένο φεύγει «ερωτηματικό».", "Το τρένο φεύγει;"}, {"Το τρένο φεύγει. «Ερωτηματικό.» Ναι.", "Το τρένο φεύγει; Ναι."},
        {"Το τρένο φεύγει, \"ερωτηματικό\".", "Το τρένο φεύγει;"}, {"Το τρένο φεύγει “ερωτηματικό”", "Το τρένο φεύγει;"},
        {"Η πινακίδα γράφει «στοπ». Ερωτηματικό.", "Η πινακίδα γράφει «στοπ»;"}, {"Η πινακίδα γράφει \"στοπ\" ερωτηματικό.", "Η πινακίδα γράφει \"στοπ\";"},
        {"Ρώτησε «τι ώρα είναι ερωτηματικό» και κάθισε.", "Ρώτησε «τι ώρα είναι;» και κάθισε."}, {"Ρώτησε \"τι ώρα είναι, ερωτηματικό\".", "Ρώτησε \"τι ώρα είναι;\"."},
        {"Η ομάδα κέρδισε. Θαυμαστικό.", "Η ομάδα κέρδισε!"}, {"Η ομάδα κέρδισε, θαυμαστικό", "Η ομάδα κέρδισε!"},
        {"Η ομάδα κέρδισε! «Θαυμαστικό»... Βρέχει, ερωτηματικό.", "Η ομάδα κέρδισε! Βρέχει;"}, {"Γκολ θαυμαστικό Συνεχίζεται ο αγώνας.", "Γκολ! Συνεχίζεται ο αγώνας."},
        {"Η αφίσα τελειώνει με το θαυμαστικό.", NULL}, {"Έχει κάτι θαυμαστικό που λάμπει.", NULL}, {"Βάλε θαυμαστικό.", NULL},
        {"Ο δρόμος συνεχίζει. Τελίτσες.", "Ο δρόμος συνεχίζει..."}, {"Ο δρόμος συνεχίζει τελίτσες", "Ο δρόμος συνεχίζει..."}, {"Ο δρόμος συνεχίζει, τελείτσες. Μετά στρίβει.", "Ο δρόμος συνεχίζει... Μετά στρίβει."},
        {"Έβρεξε χτες. Τελίτσες... Και μετά, ερωτηματικό.", "Έβρεξε χτες... Και μετά;"}, {"Ίσως τελίτσες Βρέχει.", "Ίσως... Βρέχει."},
        {"Το ύφασμα έχει κόκκινες τελίτσες.", NULL}, {"Μέτρα τις τελίτσες.", NULL}, {"Το φόρεμα έχει πολλές τελίτσες, όχι λίγες.", NULL},
        {"Η λέξη τελίτσες.", NULL}, {"Κάτι τελίτσες πάνω στο χαρτί.", NULL},
        {"Διάβασε τη λέξη «ερωτηματικό».", NULL}, {"Ο μαθητής βάζει \"ερωτηματικό\" στο τέλος.", NULL},
        // of the mark itself
        {"Ο τίτλος τελειώνει με ερωτηματικό, αλλά όχι πάντα.", NULL}, {"Ο μαθητής βάζει ερωτηματικό. Ο δάσκαλος όχι.", NULL},
        {"Το παιδί ζωγραφίζει το ερωτηματικό σαν γάντζο.", NULL}, {"Διάβασε τη λέξη ερωτηματικό, τότε γύρισε σελίδα.", NULL},
        {"Τελεία και μετά ερωτηματικό ή μια παύλα.", NULL}, {"Έγραψε κόμμα ερωτηματικό τελεία.", NULL},
        {"Χωρίς κόμμα ερωτηματικό, στην άλλη σελίδα τελεία ερωτηματικό. Τέλος.", NULL}, {"Στον τοίχο φαίνεται το ερωτηματικό.", NULL},
        {"Ο πίνακας έχει ερωτηματικά.", NULL}, {"Ερωτηματικότητα.", NULL}};
    for (size_t i = 0; i < sizeof both / sizeof *both; i++) {
        char *got = words_marks(strdup(both[i][0]), list);
        const char *want = both[i][1] ? both[i][1] : both[i][0];
        CHECK(!strcmp(got, want), "\"%s\" became \"%s\"", both[i][0], got);
        free(got);
    }
    char *over = strdup("Καλημέρα. Το τρένο φεύγει."), *text = words_marks(strdup("Ερωτηματικό. Και μετά."), list); // the sentence was over
    words_marks_after(&over, text);
    CHECK(!strcmp(over, "Καλημέρα. Το τρένο φεύγει;") && !strcmp(text, "Και μετά."), "\"%s\" \"%s\"", over, text);
    words_marks_after(&over, text);
    CHECK(!strcmp(over, "Καλημέρα. Το τρένο φεύγει;"), "\"%s\"", over);
    free(text);
    words_marks_after(&over, text = words_marks(strdup("Θαυμαστικό."), list));
    CHECK(!strcmp(over, "Καλημέρα. Το τρένο φεύγει!") && !*text, "\"%s\" \"%s\"", over, text);
    free(text);
    words_marks_after(&over, text = words_marks(strdup("Τελίτσες. Ναι."), list));
    CHECK(!strcmp(over, "Καλημέρα. Το τρένο φεύγει...") && !strcmp(text, "Ναι."), "\"%s\" \"%s\"", over, text);
    free(over), free(text);

    ed_reset(); // and in the window, when it is of another piece
    ed_live("Το τρένο φεύγει… ", 0);
    ed_freeze();
    ed_open_slot();
    ed_live(";", 0);
    CHECK(!strcmp(ed_text(), "Το τρένο φεύγει;"), "\"%s\"", ed_text());
    size_t a, z;
    ed_slot(&a, &z);
    CHECK(z == strlen(ed_text()) && a == z - 1, "%zu to %zu", a, z);
    ed_live("...", 0);
    CHECK(!strcmp(ed_text(), "Το τρένο φεύγει..."), "\"%s\"", ed_text());
    ed_live("Όχι.", 0); // it was heard otherwise after all
    CHECK(!strcmp(ed_text(), "Το τρένο φεύγει… Όχι."), "\"%s\"", ed_text());
    ed_reset();
    free(list);
}

static void an_emoji_is_written_where_it_is_said(void) {
    char *list = read_file("marks.txt");
    static const char *const both[][2] = {
        {"Η ομάδα κέρδισε. Emoji χαμόγελο.", "Η ομάδα κέρδισε. 😊"}, {"Η ομάδα κέρδισε, emoji χαμόγελο.", "Η ομάδα κέρδισε 😊"},
        {"Έχει ήλιο emoji χαμόγελο σήμερα.", "Έχει ήλιο 😊 σήμερα."}, {"Βάλε emoji καρδιά.", "Βάλε ❤️"},
        {"Emoji χαμόγελο και emoji καρδιά.", "😊 και ❤️"}, {"Emoji χαμόγελο, emoji κλαίω, emoji γέλιο.", "😊 😢 😂"},
        {"Καλό ταξίδι emoji καρδιά, καλή επιστροφή.", "Καλό ταξίδι ❤️, καλή επιστροφή."}, {"Πάλι βροχή. Emoji κοιτάω πάνω. Πάρε ομπρέλα.", "Πάλι βροχή. 🙄 Πάρε ομπρέλα."},
        {"Πάλι βροχή emoji, ΚΟΙΤΑΩ ΠΑΝΩ… Ναι.", "Πάλι βροχή 🙄 Ναι."}, {"Emoji: μπράβο!", "👍"}, {"Emoji γελάω!", "😂"}, {"Χιονίζει emoji χαμόγελο;", "Χιονίζει 😊;"},
        {"Χιονίζει emoji χαμόγελο. Ερωτηματικό.", "Χιονίζει 😊;"}, {"Γράφει «emoji γέλιο» κι έσβησε.", "Γράφει «😂» κι έσβησε."},
        {"Η καρδιά χτυπάει. Κλαίω.", NULL}, {"Το τετράδιο έχει emoji.", NULL}, {"Emoji χαμόγελου.", NULL}, {"Κοιτάω πάνω.", NULL}};
    for (size_t i = 0; i < sizeof both / sizeof *both; i++) {
        char *got = words_marks(strdup(both[i][0]), list);
        const char *want = both[i][1] ? both[i][1] : both[i][0];
        CHECK(!strcmp(got, want), "\"%s\" became \"%s\"", both[i][0], got);
        free(got);
    }
    free(list);
    ed_reset();
    ed_live("Σωστά. ❤️", 0);
    ed_freeze();
    CHECK(ed_prev(ed_len()) == strlen("Σωστά. ") && ed_next(strlen("Σωστά. ")) == ed_len(), "the heart is not one letter");
    ed_open_slot();
    ed_live("Βρέχει.", 0);
    CHECK(!strcmp(ed_text(), "Σωστά. ❤️ Βρέχει."), "\"%s\"", ed_text());
    ed_reset();
}

static void a_list_may_have_other_marks(void) {
    const char *list = "# σχόλιο = όχι\n? = question mark | a\n# = hashtag\n- = παύλα\n, = κόμμα\n¡ = apertura\nñ! = ÉXITO ÑANDÚ, ŻÓŁĆ\n"
                       "😢 = emoji κλαίω\n😂 = emoji κλαίω από τα γέλια\n| the";
    static const char *const both[][2] = {
        {"Are we done. Question mark.", "Are we done?"}, {"It is a question mark.", NULL}, {"The question mark.", NULL}, {"Ένα όχι.", NULL},
        {"Το hashtag εδώ.", "Το # εδώ."}, {"Αθήνα παύλα Πάτρα.", "Αθήνα - Πάτρα."}, {"Ναι κόμμα.", "Ναι,"},
        {"Un éxito ñandú.", "Un ñ!."}, {"To żółć.", "To ñ!."}, {"Emoji κλαίω από τα γέλια.", "😂"}, {"Emoji κλαίω από χαρά.", "😢 από χαρά."}};
    for (size_t i = 0; i < sizeof both / sizeof *both; i++) {
        char *got = words_marks(strdup(both[i][0]), list);
        const char *want = both[i][1] ? both[i][1] : both[i][0];
        CHECK(!strcmp(got, want), "\"%s\" became \"%s\"", both[i][0], got);
        free(got);
    }
    char *over = strdup("Are we done."), *text = words_marks(strdup("Question mark. Yes."), list);
    words_marks_after(&over, text);
    CHECK(!strcmp(over, "Are we done?") && !strcmp(text, "Yes."), "\"%s\" \"%s\"", over, text);
    free(over), free(text);
    CHECK(!words_mark_first(".NET") && !words_mark_first("- Ναι") && words_mark_first("…") == 3, "what a text begins with");
    char *same = words_marks(strdup("Ερωτηματικό."), "");
    CHECK(!strcmp(same, "Ερωτηματικό."), "without a list: %s", same);
    free(same);
}

static void unknown_words_are_put_right(void) {
    const char *list = "# όπως γράφεται = όπως ακούγεται\n"
                       "Zorbel = ζόρμπελ, sorbell\r\n"
                       "\n=nothing\nnothing\nEmpty = , ,\n"
                       "Velotrak = VeloTrack, velo  track, βέλοτρακ, velo\n"
                       "Μάης = μαισ";
    static const char *const both[][2] = {
        {"Το Ζόρμπελ, το SORBELL και το ΖΟΡΜΠΕΛ.", "Το Zorbel, το Zorbel και το Zorbel."},
        {"Στο velo track. Velo  Track! Velotrack", "Στο Velotrak. Velotrak! Velotrak"},
        {"Βέλοτρακ", "Velotrak"},
        {"οι ζόρμπελς, sorbells, xsorbell, βέλοτρακα", "οι ζόρμπελς, sorbells, xsorbell, βέλοτρακα"},
        {"sorbell sorbell", "Zorbel Zorbel"},
        {"Ο Μαΐς.", "Ο Μάης."},
        {"nothing Empty = 5", "nothing Empty = 5"},
        {"", ""},
        {"velo", "Velotrak"},
        {"κομμένο \xce", "κομμένο \xce"},
    };
    for (size_t i = 0; i < sizeof both / sizeof *both; i++) {
        char *in = strdup(both[i][0]), *got = words_right(in, list);
        CHECK(!strcmp(got, both[i][1]), "\"%s\" gave \"%s\"", in, got);
        free(in);
        free(got);
    }
    char *got = words_right("όπως", "");
    CHECK(!strcmp(got, "όπως"), "without a list: %s", got);
    free(got);
}

// told is a made hearing: a second of tone is a word, by how loud it is; a tone louder than all ends its sentence
static int told_n;
static size_t told_bytes;
static char *told(const char *pcm, size_t n, char **err) {
    (void)err;
    told_n++;
    told_bytes += n;
    buf out = {0};
    buf_add(&out, "", 0);
    for (size_t at = 0; at + BYTES_PER_SEC / 2 <= n; at += BYTES_PER_SEC / 2) {
        double db = peak_db(pcm + at + BYTES_PER_SEC / 8, BYTES_PER_SEC / 4);
        if (db < -40) continue;
        if (out.n && at % BYTES_PER_SEC == 0) buf_str(&out, " ");
        if (at % BYTES_PER_SEC == 0) buf_str(&out, db > -4 ? "end." : "word");
    }
    if (out.n && out.p[out.n - 1] != '.') buf_str(&out, "."); // a model ends whatever it is given
    return out.p;
}

static void a_long_dictation_is_not_heard_from_the_beginning(void) {
    buf pcm = {0};
    char *err = NULL;
    // ten sentences of four words, a second of quiet after each, and one without an end
    for (int s = 0; s < 10; s++) {
        for (int w = 0; w < 4; w++) tone(&pcm, 1, w == 3 ? 30000 : 12000);
        tone(&pcm, 1, 10);
    }
    tone(&pcm, 3, 12000);
    tone(&pcm, 1, 10); // a pause within a sentence
    tone(&pcm, 12, 12000);
    double most = 0;
    char *settled = NULL;
    for (size_t n = BYTES_PER_SEC; n <= pcm.n; n += BYTES_PER_SEC) {
        told_bytes = 0;
        char *over, *rest = grow_hear(pcm.p, n, told, &over, &err), *got = fmt("%s%s%s", over ? over : "", over && *rest ? " " : "", rest);
        CHECK(!over || !settled || !strncmp(over, settled, strlen(settled)), "\"%s\" was settled, and is \"%s\"", settled, over);
        if (over) free(settled), settled = over;
        free(rest);
        double now_heard = (double)told_bytes / BYTES_PER_SEC;
        if (n < 50 * BYTES_PER_SEC && now_heard > most) most = now_heard;
        char *want = told(pcm.p, n, &err);
        CHECK(!strcmp(got, want), "after %zu s: \"%s\" and not \"%s\"", n / BYTES_PER_SEC, got, want);
        free(got);
        free(want);
        grow_keep(told);
    }
    CHECK(settled && strlen(settled) > 100, "settled: %s", settled ? settled : "nothing");
    free(settled);
    CHECK(most <= 14, "%.0f s were heard at once", most);

    char *over, *other = grow_hear(pcm.p + 5 * BYTES_PER_SEC, 4 * BYTES_PER_SEC, told, &over, &err); // another dictation has nothing of it
    CHECK(!strcmp(other, "word word word end."), "%s", other);
    free(other);
    grow_forget();
    told_bytes = 0;
    free(grow_hear(pcm.p, 20 * BYTES_PER_SEC, told, &over, &err));
    CHECK(!over, "forgotten, and there is %s", over);
    CHECK(told_bytes == 20 * BYTES_PER_SEC, "forgotten, %zu bytes were heard", told_bytes);
    told_n = 0;
    for (int i = 0; i < 5; i++) grow_keep(told);
    CHECK(told_n <= 1, "asked %d times for the same", told_n);
    grow_forget();
    buf_free(&pcm);
}

static void the_languages_do_not_undo_each_other(void) {
    char dir[] = "/tmp/dictate-test-XXXXXX";
    const char *both[2];
    CHECK(mkdtemp(dir) && !setenv("XDG_CONFIG_HOME", dir, 1), "no folder");
    tongue_load();
    CHECK(!greek, "not English at first");
    CHECK(!tongue_choose(1) && !languages_choose("el", "en"), "not written");
    greek = 0;
    tongue_load();
    languages_chosen(both);
    CHECK(greek && !strcmp(both[0], "el") && both[1] && !strcmp(both[1], "en"), "one choice undid the other");
    CHECK(!shortcut_saved() && !shortcut_save("Ctrl+F9"), "not written");
    CHECK(!tongue_choose(0) && !languages_choose("el", "en"), "not written");
    CHECK(shortcut_saved() && !strcmp(shortcut_saved(), "Ctrl+F9"), "the shortcut was lost");
    tongue_load();
    languages_chosen(both);
    CHECK(!greek && !strcmp(both[0], "el") && both[1], "the messages' language changed the speech's");
    char *file = conf_path("settings"), *sub = fmt("%s/dictate", dir);
    remove(file), remove(sub), remove(dir);
    free(file), free(sub);
}

int main(void) {
    the_languages_do_not_undo_each_other();
    a_long_dictation_is_not_heard_from_the_beginning();
    unknown_words_are_put_right();
    a_phrase_may_be_left_as_it_is();
    a_question_is_asked_for();
    an_emoji_is_written_where_it_is_said();
    a_list_may_have_other_marks();
    a_request_comes_whole_or_not_at_all();
    a_wav_is_known_by_its_head();
    json_is_escaped();
    segments_keep_words_split_across_them();
    speech_tells_silence_and_a_click_from_speech();
    wav_header_is_right();
    a_selection_is_replaced_by_what_is_said();
    the_keyboard_edits_letters_not_bytes();
    what_is_settled_is_told_from_what_is_not();
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
