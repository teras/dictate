// dictate-server: what its files share.
#ifndef SERVER_H
#define SERVER_H

#include "dictate.h"

#define MAX_HEAD (16 << 10)
#define MAX_BODY (30 * 60 * BYTES_PER_SEC + (1 << 16)) // half an hour of audio

typedef struct {
    const char *p; // not ended by a 0; NULL: not there
    size_t n;
} span;
int span_is(span s, const char *t);

// ---- http.c ----
typedef struct {
    span method, path, host, body, boundary;
    int ours; // it has X-Dictate, which another site's page cannot send
    int waits; // for "100 Continue", before it sends the body
} request;
// request_read: 200 when the request came whole, 0 when more of it is to come (its head is in *r once
// r->method.p is), else the status it is refused with. The spans are places of in.
int request_read(const buf *in, request *r);
span form_field(const request *r, const char *name); // of a multipart form
void json_string(buf *b, const char *s);

// ---- settings.c ----
extern const char *const languages[]; // those that the model knows, the first the one where none was chosen
const char *language_known(const char *name); // the same of languages, or NULL
void languages_chosen(const char *both[2]); // the second is NULL when there is none
int languages_choose(const char *first, const char *second); // -1 and errno
const char *shortcut_saved(void); // as "Ctrl+Alt+Space"; NULL when none was chosen. Only Windows has it: elsewhere it is the desktop's
int shortcut_save(const char *name); // -1 and errno
int tongue_choose(int el); // the language of the messages; -1 and errno
int write_file(const char *path, const char *text, size_t n); // whole or not at all; -1 and errno

// ---- model.c and grow.c: used by one thread alone ----
typedef char *(*hearing)(const char *pcm, size_t n, char **err);
// model_hear writes down PCM: the text (malloc'd, "" for none), or NULL and *err. The model is loaded
// first, when it is not.
char *model_hear(const char *pcm, size_t n, char **err);
void model_free(void); // the memory it has on the graphics card goes back
int model_loaded(void);
// grow_hear is what hear would say, in two: the sentences that are over in *over (malloc'd, NULL: none yet),
// which will not change, and what may still change as more is said.
char *grow_hear(const char *pcm, size_t n, hearing hear, char **over, char **err);
void grow_keep(hearing hear); // sees whether a part of what was heard last is over, when nobody waits
void grow_forget(void);

// ---- words.c ----
char *words_right(const char *text, const char *list); // the text (malloc'd) with the words of the list put right
char *words_file(char *text); // the same by the user's words.txt, in the place of text
char *words_marks(char *text, const char *list); // the marks and emoji of the list (as marks.txt), where their names are said for it; in the place of text
void words_marks_after(char **over, char *text); // a text that begins with the mark gives it to what was over before it

#endif
