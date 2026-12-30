// dictate: local dictation.
#ifndef DICTATE_H
#define DICTATE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// Audio is 16 kHz, mono, signed 16-bit little-endian PCM throughout.
#define SAMPLE_RATE 16000
#define BYTES_PER_SEC (SAMPLE_RATE * 2)
#define MIN_SPEECH 0.15 // seconds of loud audio that count as something said (a key's click is shorter)

// ---- util.c ----
typedef struct {
    char *p;
    size_t n, cap;
} buf;
void buf_add(buf *b, const void *data, size_t n);
void buf_str(buf *b, const char *s); // adds s and keeps the buffer a C string
void buf_free(buf *b);
double now(void); // monotonic seconds
void die(const char *fmt, ...);
char *fmt(const char *f, ...); // malloc'd
// run starts argv (signals unblocked), gives it in, collects its stdout into out (NULL: /dev/null)
// and returns its exit status (-1 if it could not start).
int run(char *const argv[], const char *in, size_t inlen, buf *out);
void trim(char *s);
char *conf_path(const char *name); // of a file in ~/.config/dictate
char *read_file(const char *path); // malloc'd, NULL when it cannot be read
extern int greek; // the messages are in Greek, not in English
#define T(en, el) (greek ? el : en)
void tongue_load(void); // as the user has chosen it in the admin page (settings.c)

// ---- audio.c ----
typedef struct {
    pid_t pid;
    int fd; // pw-record's stdout, non-blocking; -1 once it ended
    buf pcm;
} recorder;
int rec_start(recorder *r);
ssize_t rec_read(recorder *r); // > 0 bytes read, 0 at the end, -1 nothing now
void rec_stop(recorder *r);    // ends the recording, keeping everything it gave
size_t rec_len(recorder *r);   // whole samples recorded so far
void wav_header(unsigned char h[44], size_t pcm_len);
const char *wav_pcm(const char *wav, size_t n, size_t *pcm_len); // where a file's PCM is; NULL: it is no WAV of ours
int decode_file(const char *path, buf *pcm, char **err);
#define MUTED -60 // dB: a microphone that is on is never so silent
double peak_db(const char *pcm, size_t n);
size_t pause_in(const char *pcm, size_t n, double seconds); // the middle of the last quiet so long, 0: none
double speech_in(const char *part, size_t pn, const char *all, size_t an);
char *why_empty(const char *pcm, size_t n, const char *mic);

// ---- client.c ----
// transcribe sends PCM to dictate-server; the text (malloc'd, "" for none) or NULL and *err. An answer that
// is late means a stuck server (*stuck). The first *over bytes of it are sentences that will not change.
char *transcribe(const char *base, const char *pcm, size_t n, size_t *over, int *stuck, char **err);
int server_up(const char *base);
char *segments_text(const char *json, size_t *over); // the segments' texts joined, and how much is before the last

// ---- views: where a dictation shows ----
// KEY_FREEZE: the user is editing; the voice's slot must freeze first (then commit applies it).
// KEY_ENTER sends the text and then Enter (what is usually wanted), KEY_SEND_ONLY the text alone,
// KEY_COPY puts it in the clipboard and types nothing. KEY_PAUSE closes the microphone, or opens it again.
enum { KEY_NONE, KEY_ENTER, KEY_SEND_ONLY, KEY_COPY, KEY_ESC, KEY_GONE, KEY_FREEZE, KEY_PAUSE };
typedef struct {
    int (*open)(char **err);
    void (*status)(const char *s);  // the line above the text
    void (*listening)(int on);      // the dot before it: grey, or green once audio arrives
    void (*text)(const char *s, size_t over, int error); // the voice's text so far in the current slot (over: so much
                                    // of it is settled), or an error
    int (*fd)(void);                // to poll
    void (*before_poll)(void);
    int (*after_poll)(short revents); // a KEY_*
    void (*commit)(void);           // the slot's text is final: apply the waiting edits, open a new slot
    char *(*result)(void);          // the whole text (malloc'd)
    void (*close)(void);
    int (*done)(const char *text, int enter); // the window types it (and Enter), the terminal prints it
    void (*paused)(int on);         // the microphone is closed for now; NULL in a view that gives no KEY_PAUSE
} view;
extern const view popup_view, term_view;

// ---- dictate.c, for the views ----
void copy_clipboard(const char *text);
int paste(const char *text, int enter);

// ---- window.c ----
char *window_now(void);            // the window in front (malloc'd); NULL where the desktop does not tell
int window_back(const char *uuid); // brings it to the front again; 0 if it is gone or does not come

// ---- type.c ----
// type_text gives text (and then Enter, if enter) to the focused window through the
// RemoteDesktop portal; token_path keeps the portal's permission between runs.
// 0, or less and *err (malloc'd).
int type_text(const char *text, int enter, const char *token_path, char **err);
void notice(const char *title, const char *text);
int typist(const char *sock_path, const char *token_path); // the service, dictate --typist
int type_by_typist(const char *sock_path, const char *text, int enter, char **err); // -2: not running

// ---- edit.c: the text being dictated, frozen text with one slot for the voice ----
void ed_reset(void);
void ed_live(const char *s, size_t over); // the voice's text in the slot; its first bytes, so many, are settled
size_t ed_over(void);              // where what may still change begins, in the whole text
const char *ed_text(void);         // the whole text as shown
size_t ed_len(void);
void ed_slot(size_t *s, size_t *e); // where the slot is in it
int ed_frozen(void);               // there is text besides the voice's
int ed_hearing(void);              // the slot has the voice's text (not what was selected there)
void ed_sel(size_t *anchor, size_t *caret);
void ed_freeze(void);              // the slot's text becomes plain text, to edit
void ed_open_slot(void);           // a new slot at the caret or the selection
size_t words_marks_before(const char *start, const char *p); // the marks and spaces before p, in bytes (words.c)
size_t words_mark_first(const char *text); // how long the marks are that a text begins with (0: none)
int ed_is_upper(const char *s);   // a capital letter is at s
int ed_word_char(uint32_t c);
int ed_emoji(uint32_t c);
uint32_t ed_lower(uint32_t c);
size_t ed_prev(size_t o);
size_t ed_next(size_t o);
void ed_word_at(size_t o, size_t *s, size_t *e);
size_t ed_word_left(size_t o);
size_t ed_word_right(size_t o);
void ed_set_sel(size_t anchor, size_t caret);
void ed_replace(const char *s);
void ed_delete(size_t o);

#endif
