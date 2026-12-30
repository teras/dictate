// dictate for Windows: one program, dictate.exe, that waits beside the clock for a shortcut (Ctrl+Alt+Space, until another is chosen), and then shows the window of
// popup.c: the text while you speak, which can be edited, and which goes to the window you were in. It starts itself once more,
// with --server, as dictate-server (server.c), which has the model: that one can get stuck on the card, and is then started again.
//
// The text's rules are the shared files' (edit.c, words.c); here are the window (Direct2D, DirectWrite) and the dictation,
// which is that of dictate.c, with Windows' messages in the place of poll.
#define _GNU_SOURCE
#define COBJMACROS
#include <initguid.h>
#include <winsock2.h>
#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <d2d1_1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <io.h>
#include <fcntl.h>
#include <math.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../server.h"
#include "give.h"
#include "mic.h"

#define URL "http://127.0.0.1:8611"
#define MODEL "cohere-transcribe-2.0-Q8_0.gguf"
#define REFRESH_MS 1000
#define MIN_FIRST (BYTES_PER_SEC * 3 / 2) // with less audio a model tends to invent text
#define START_TIMEOUT 3.0                 // seconds to wait for the microphone's audio

enum { W = 640, H = 240, PAD = 18, TITLE_H = 32, STATUS_PX = 14, TEXT_PX = 20, TEXT_TOP = 48, X_SIZE = 26, X_TOP = 10, X_RIGHT = 10,
       SEND_H = 30, SEND_PAD = 14, SEND_GAP = 8, BOTTOM = H - 12 - SEND_H };
enum { BG = 0x1f2023, BORDER = 0x3c3f44, FG = 0xffffff, DIM = 0x9a9da3, ERR = 0xff7070, LIVE = 0xc2c6cd, SELECTION = 0x2f4a73, GREEN = 0x3ecf5e,
       BTN = 0x2e3035, BTN_HOVER = 0x3d4046 };
enum { WM_TRAY = WM_APP + 1, WM_HEARD, WM_AGAIN, WM_SHORTCUT };
enum { T_REFRESH = 1, T_LOOK, T_TIP };

static HINSTANCE self;
static HWND win;
static char *data_dir;
static int no_history, serving;

void die(const char *f, ...) {
    va_list a;
    va_start(a, f);
    char *s;
    if (vasprintf(&s, f, a) < 0) s = NULL;
    va_end(a);
    fprintf(stderr, "%s\n", s ? s : "");
    if (!serving) MessageBoxW(NULL, wide(s ? s : ""), T(L"Dictation", L"Υπαγόρευση"), MB_ICONERROR);
    exit(1);
}

// ---- the shortcut ----

enum { SHORTCUT_OK, SHORTCUT_BAD, SHORTCUT_TAKEN };
#define SHORTCUT "Ctrl+Alt+Space" // until another is chosen
static const struct {
    const char *name;
    WORD key;
} named[] = {{"Space", VK_SPACE}, {"Insert", VK_INSERT}, {"Delete", VK_DELETE}, {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
             {"Left", VK_LEFT}, {"Right", VK_RIGHT}, {"Up", VK_UP}, {"Down", VK_DOWN}, {"Pause", VK_PAUSE}, {"ScrollLock", VK_SCROLL}};
static struct {
    WORD key, mods;
    int id; // of its registration, 0: it has none
} hot;

// shortcut_read understands "Ctrl+Alt+Space"; 0 when it is none. A letter needs Ctrl, Alt or Win, or it could not be written any more.
static int shortcut_read(const char *s, WORD *key, WORD *mods) {
    static const struct {
        const char *name;
        WORD mod;
    } all[] = {{"Ctrl+", MOD_CONTROL}, {"Alt+", MOD_ALT}, {"Shift+", MOD_SHIFT}, {"Win+", MOD_WIN}};
    *key = *mods = 0;
    for (size_t i = 0; i < 4; i++)
        if (!strncmp(s, all[i].name, strlen(all[i].name))) *mods |= all[i].mod, s += strlen(all[i].name);
    int f = 0, end = 0;
    if (((*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9')) && !s[1]) *key = *s;
    else if (sscanf(s, "F%d%n", &f, &end) == 1 && !s[end] && f >= 1 && f <= 24) *key = VK_F1 + f - 1;
    for (size_t i = 0; i < sizeof named / sizeof *named; i++)
        if (!strcmp(s, named[i].name)) *key = named[i].key;
    return *key && (f || *mods & (MOD_CONTROL | MOD_ALT | MOD_WIN));
}

const char *shortcut_now(void) {
    const char *s = shortcut_saved();
    WORD key, mods;
    return s && shortcut_read(s, &key, &mods) ? s : SHORTCUT;
}

// shortcut_take is the server's, which asks the window: Windows gives a shortcut to a window's thread.
int shortcut_take(const char *name) {
    WORD key, mods;
    DWORD_PTR ok = 0;
    if (!shortcut_read(name, &key, &mods)) return SHORTCUT_BAD;
    HWND there = FindWindowW(L"dictate", NULL);
    if (there && (!SendMessageTimeoutW(there, WM_SHORTCUT, mods, key, SMTO_NORMAL, 4000, &ok) || !ok)) return SHORTCUT_TAKEN;
    return SHORTCUT_OK;
}

// shortcut_set takes the new one before it lets the old one go; 0 when another program has it.
static int shortcut_set(WORD key, WORD mods) {
    if (hot.id && key == hot.key && mods == hot.mods) return 1;
    int id = hot.id == 1 ? 2 : 1;
    if (!RegisterHotKey(win, id, mods | MOD_NOREPEAT, key)) return 0;
    if (hot.id) UnregisterHotKey(win, hot.id);
    hot.key = key, hot.mods = mods, hot.id = id;
    return 1;
}

// ---- the server: this program once more ----

static CRITICAL_SECTION server_lock;
static HANDLE server, server_job;

static void server_start(int again) {
    EnterCriticalSection(&server_lock);
    if (server && again) TerminateProcess(server, 1), WaitForSingleObject(server, 3000);
    if (!server || WaitForSingleObject(server, 0) == WAIT_OBJECT_0) {
        if (server) CloseHandle(server);
        server = NULL;
        wchar_t exe[MAX_PATH * 4], line[MAX_PATH * 4 + 16];
        GetModuleFileNameW(NULL, exe, sizeof exe / sizeof *exe);
        _snwprintf(line, sizeof line / sizeof *line, L"\"%ls\" --server", exe);
        STARTUPINFOW si = {.cb = sizeof si};
        PROCESS_INFORMATION pi;
        if (CreateProcessW(exe, line, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
            AssignProcessToJobObject(server_job, pi.hProcess); // it ends with us, however we end
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);
            server = pi.hProcess;
        }
    }
    LeaveCriticalSection(&server_lock);
}

int server_main(void);
static int serve(void) {
    char *log = fmt("%s/server.log", data_dir);
    if (freopen(log, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
    return server_main();
}

// ---- the text's layout ----

static ID2D1Factory *d2d;
static IDWriteFactory *dw;
static IDWriteTextFormat *text_format, *small_format;
static ID2D1HwndRenderTarget *rt;
static ID2D1SolidColorBrush *ink, *live_ink;
static IDWriteTextLayout *lay;
static float scroll, text_h;
static int follow = 1; // keep the caret in view (off after the wheel, until the next change)

static char status[1024], errtext[4096];
static int text_error, listening, paused;

// DirectWrite counts in UTF-16, edit.c in bytes
static UINT32 to16(const char *s, size_t o) {
    UINT32 n = 0;
    for (size_t i = 0; i < o && s[i]; i++) n += ((unsigned char)s[i] & 0xc0) != 0x80 ? 1 + ((unsigned char)s[i] >= 0xf0) : 0;
    return n;
}
static size_t to8(const char *s, UINT32 at) {
    size_t i = 0;
    for (UINT32 n = 0; s[i]; i++) {
        if (((unsigned char)s[i] & 0xc0) == 0x80) continue;
        if (n >= at) break;
        n += 1 + ((unsigned char)s[i] >= 0xf0);
    }
    return i;
}

static IDWriteTextLayout *laid(const char *s, IDWriteTextFormat *f, float width) {
    wchar_t *w = wide(s);
    IDWriteTextLayout *l = NULL;
    if (FAILED(IDWriteFactory_CreateTextLayout(dw, w, wcslen(w), f, width, 100000.f, &l))) die("DirectWrite");
    free(w);
    return l;
}

static void layout(void) {
    if (lay) IDWriteTextLayout_Release(lay);
    const char *t = text_error ? errtext : ed_text();
    lay = laid(t, text_format, W - 2 * PAD);
    DWRITE_TEXT_METRICS m;
    IDWriteTextLayout_GetMetrics(lay, &m);
    text_h = m.height;
    if (!text_error && listening && ed_hearing() && live_ink) { // from ed_over on it may still change
        size_t s, e;
        ed_slot(&s, &e);
        UINT32 a = to16(t, ed_over()), b = to16(t, e);
        if (b > a) IDWriteTextLayout_SetDrawingEffect(lay, (IUnknown *)live_ink, ((DWRITE_TEXT_RANGE){a, b - a}));
    }
}

static void place_of(size_t o, float *x, float *y, float *h) {
    DWRITE_HIT_TEST_METRICS m;
    IDWriteTextLayout_HitTestTextPosition(lay, to16(ed_text(), o), FALSE, x, y, &m);
    *h = m.height;
}

// offset_at is the place nearest to a point of the text
static size_t offset_at(float x, float y) {
    if (y < 0) return 0;
    if (y >= text_h) return ed_len();
    BOOL after, in;
    DWRITE_HIT_TEST_METRICS m;
    IDWriteTextLayout_HitTestPoint(lay, x, y, &after, &in, &m);
    return to8(ed_text(), m.textPosition + (after ? m.length : 0));
}

// ---- drawing ----

enum { NONE, CLOSE, SENDB, SENDO, COPYB, PAUSEB, TEXT, TITLE };
static struct {
    int what;
    float x0, x1;
} buttons[4];
static int hover;

static void colour(UINT32 c) {
    D2D1_COLOR_F f = {(c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, 1};
    ID2D1SolidColorBrush_SetColor(ink, &f);
}
#define INK ((ID2D1Brush *)ink)

static void rounded(float x0, float y0, float x1, float y1, float r) {
    D2D1_ROUNDED_RECT b = {{x0, y0, x1, y1}, r, r};
    ID2D1HwndRenderTarget_FillRoundedRectangle(rt, &b, INK);
}

// button draws one from x on, or ending there (from_right); it gives where the next goes
static float button(int i, int what, const char *label, float x, int from_right) {
    IDWriteTextLayout *l = laid(label, small_format, 1000);
    DWRITE_TEXT_METRICS m;
    IDWriteTextLayout_GetMetrics(l, &m);
    float w = ceilf(m.width) + 2 * SEND_PAD, x0 = from_right ? x - w : x;
    colour(hover == what ? BTN_HOVER : BTN);
    rounded(x0, BOTTOM, x0 + w, BOTTOM + SEND_H, 7);
    colour(FG);
    ID2D1HwndRenderTarget_DrawTextLayout(rt, ((D2D1_POINT_2F){x0 + SEND_PAD, BOTTOM + (SEND_H - m.height) / 2}), l, INK, 0);
    IDWriteTextLayout_Release(l);
    buttons[i].what = what, buttons[i].x0 = x0, buttons[i].x1 = x0 + w;
    return x0 - SEND_GAP;
}

static void target_gone(void) {
    if (live_ink) ID2D1SolidColorBrush_Release(live_ink);
    if (ink) ID2D1SolidColorBrush_Release(ink);
    if (rt) ID2D1HwndRenderTarget_Release(rt);
    live_ink = ink = NULL, rt = NULL;
}

static int target(void) {
    if (rt) return 1;
    RECT r;
    GetClientRect(win, &r);
    float dpi = GetDpiForWindow(win);
    D2D1_RENDER_TARGET_PROPERTIES p = {.dpiX = dpi, .dpiY = dpi};
    D2D1_HWND_RENDER_TARGET_PROPERTIES h = {.hwnd = win, .pixelSize = {r.right, r.bottom}};
    if (FAILED(ID2D1Factory_CreateHwndRenderTarget(d2d, &p, &h, &rt))) return rt = NULL, 0;
    D2D1_COLOR_F c = {(LIVE >> 16) / 255.f, (LIVE >> 8 & 255) / 255.f, (LIVE & 255) / 255.f, 1};
    ID2D1HwndRenderTarget_CreateSolidColorBrush(rt, &c, NULL, &ink);
    ID2D1HwndRenderTarget_CreateSolidColorBrush(rt, &c, NULL, &live_ink);
    return 1;
}

static void draw_text(float top, float bottom) {
    size_t a, c;
    ed_sel(&a, &c);
    float x = 0, y = 0, h = 0, room = bottom - top;
    place_of(c, &x, &y, &h);
    if (h > 0 && room > h) room = floorf(room / h) * h, bottom = top + room; // whole lines
    if (follow && !text_error) {
        if (y < scroll) scroll = y;
        if (y + h > scroll + room) scroll = y + h - room;
    }
    if (scroll > text_h - room) scroll = text_h - room;
    if (scroll < 0) scroll = 0;
    float up = top - scroll;
    D2D1_RECT_F clip = {0, top, W, bottom};
    ID2D1HwndRenderTarget_PushAxisAlignedClip(rt, &clip, D2D1_ANTIALIAS_MODE_ALIASED);
    if (!text_error && listening && a != c) {
        UINT32 s = to16(ed_text(), a < c ? a : c), e = to16(ed_text(), a < c ? c : a), n = 0;
        IDWriteTextLayout_HitTestTextRange(lay, s, e - s, PAD, up, NULL, 0, &n);
        DWRITE_HIT_TEST_METRICS *m = calloc(n ? n : 1, sizeof *m);
        colour(SELECTION);
        if (m && SUCCEEDED(IDWriteTextLayout_HitTestTextRange(lay, s, e - s, PAD, up, m, n, &n)))
            for (UINT32 i = 0; i < n; i++) {
                D2D1_RECT_F r = {m[i].left, m[i].top, m[i].left + m[i].width, m[i].top + m[i].height};
                ID2D1HwndRenderTarget_FillRectangle(rt, &r, INK);
            }
        free(m);
    }
    colour(text_error ? ERR : FG);
    ID2D1HwndRenderTarget_DrawTextLayout(rt, ((D2D1_POINT_2F){PAD, up}), lay, INK, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    if (!text_error && listening && a == c) {
        D2D1_RECT_F r = {PAD + x, up + y + 2, PAD + x + 1.2f, up + y + h - 2};
        colour(FG);
        ID2D1HwndRenderTarget_FillRectangle(rt, &r, INK);
    }
    ID2D1HwndRenderTarget_PopAxisAlignedClip(rt);
}

static void paint(void) {
    if (!target()) return;
    layout();
    ID2D1HwndRenderTarget_BeginDraw(rt);
    D2D1_COLOR_F bg = {(BG >> 16) / 255.f, (BG >> 8 & 255) / 255.f, (BG & 255) / 255.f, 1};
    ID2D1HwndRenderTarget_Clear(rt, &bg);

    colour(listening && !paused ? GREEN : DIM);
    D2D1_ELLIPSE dot = {{PAD + 5, PAD + 9}, 5, 5};
    ID2D1HwndRenderTarget_FillEllipse(rt, &dot, INK);
    IDWriteTextLayout *l = laid(status, small_format, 10000);
    D2D1_RECT_F clip = {PAD + 18, 0, W - X_SIZE - X_RIGHT - 8, TEXT_TOP};
    ID2D1HwndRenderTarget_PushAxisAlignedClip(rt, &clip, D2D1_ANTIALIAS_MODE_ALIASED);
    colour(DIM);
    ID2D1HwndRenderTarget_DrawTextLayout(rt, ((D2D1_POINT_2F){PAD + 18, PAD - 1}), l, INK, 0);
    ID2D1HwndRenderTarget_PopAxisAlignedClip(rt);
    IDWriteTextLayout_Release(l);

    float x = W - X_RIGHT - X_SIZE, y = X_TOP, k = X_SIZE * 0.32f, cx = x + X_SIZE / 2.f, cy = y + X_SIZE / 2.f;
    if (hover == CLOSE) colour(BTN_HOVER), rounded(x, y, x + X_SIZE, y + X_SIZE, 6);
    colour(hover == CLOSE ? FG : DIM);
    ID2D1HwndRenderTarget_DrawLine(rt, ((D2D1_POINT_2F){cx - k, cy - k}), ((D2D1_POINT_2F){cx + k, cy + k}), INK, 1.6f, NULL);
    ID2D1HwndRenderTarget_DrawLine(rt, ((D2D1_POINT_2F){cx - k, cy + k}), ((D2D1_POINT_2F){cx + k, cy - k}), INK, 1.6f, NULL);

    memset(buttons, 0, sizeof buttons);
    if (listening) {
        x = button(0, SENDB, T("Send+Enter", "Αποστολή+Enter"), W - PAD, 1);
        x = button(1, SENDO, T("Send", "Αποστολή"), x, 1);
        button(2, COPYB, T("Copy", "Αντιγραφή"), x, 1);
        button(3, PAUSEB, paused ? T("Resume", "Συνέχεια") : T("Pause", "Παύση"), PAD, 0);
    }
    draw_text(TEXT_TOP, listening ? BOTTOM - 6 : H - PAD);
    if (ID2D1HwndRenderTarget_EndDraw(rt, NULL, NULL) == (HRESULT)D2DERR_RECREATE_TARGET) {
        target_gone();
        InvalidateRect(win, NULL, FALSE);
    }
}

static void show(void) { InvalidateRect(win, NULL, FALSE); }

// ---- what the user did, waiting for the slot to freeze (see popup.c) ----

enum { EV_PRESS, EV_DRAG, EV_KEY, EV_TEXT, EV_ALL, EV_COPY, EV_CUT };
typedef struct {
    int type, shift, ctrl;
    size_t off;
    DWORD time;
    WPARAM key;
    float x, y;
    char utf8[8];
} event;
static event queue[512];
static int qn;

static void push(event e) {
    if (e.type == EV_DRAG && qn && queue[qn - 1].type == EV_DRAG) queue[qn - 1] = e;
    else if (qn < (int)(sizeof queue / sizeof *queue)) queue[qn++] = e;
}

static int copy_selection(void) {
    size_t a, c;
    ed_sel(&a, &c);
    if (a == c) return 0;
    size_t s = a < c ? a : c, n = (a < c ? c : a) - s;
    char *t = malloc(n + 1);
    if (!t) return 0;
    memcpy(t, ed_text() + s, n);
    t[n] = 0;
    int ok = copy_text(win, t);
    free(t);
    return ok;
}

static struct {
    DWORD time;
    float x, y;
    int count;             // 1 a click, 2 a double click (words), 3 a triple (all)
    size_t base_s, base_e; // the word a double click started on
} clicks;

static void apply(const event *e) {
    size_t a, c, len = ed_len();
    ed_sel(&a, &c);
    size_t lo = a < c ? a : c, hi = a < c ? c : a, n = c;
    switch (e->type) {
    case EV_PRESS:
        if (clicks.count && e->time - clicks.time < 400 && fabsf(e->x - clicks.x) < 4 && fabsf(e->y - clicks.y) < 4) clicks.count = clicks.count % 3 + 1;
        else clicks.count = 1;
        clicks.time = e->time, clicks.x = e->x, clicks.y = e->y;
        if (clicks.count == 1) ed_set_sel(e->shift ? a : e->off, e->off);
        else if (clicks.count == 2) {
            ed_word_at(e->off, &clicks.base_s, &clicks.base_e);
            ed_set_sel(clicks.base_s, clicks.base_e);
        } else ed_set_sel(0, len);
        break;
    case EV_DRAG:
        if (clicks.count == 1) ed_set_sel(a, e->off);
        else if (clicks.count == 2) {
            size_t s, en;
            ed_word_at(e->off, &s, &en);
            if (s < clicks.base_s) ed_set_sel(clicks.base_e, s);
            else ed_set_sel(clicks.base_s, en > clicks.base_e ? en : clicks.base_e);
        }
        break;
    case EV_ALL: ed_set_sel(0, len); break;
    case EV_COPY: copy_selection(); break;
    case EV_CUT:
        if (copy_selection()) ed_replace("");
        break;
    case EV_TEXT: ed_replace(e->utf8); break;
    case EV_KEY:
        switch (e->key) {
        case VK_BACK: ed_delete(e->ctrl ? ed_word_left(c) : ed_prev(c)); return;
        case VK_DELETE: ed_delete(e->ctrl ? ed_word_right(c) : ed_next(c)); return;
        case VK_LEFT: n = !e->shift && a != c ? lo : e->ctrl ? ed_word_left(c) : ed_prev(c); break;
        case VK_RIGHT: n = !e->shift && a != c ? hi : e->ctrl ? ed_word_right(c) : ed_next(c); break;
        case VK_HOME: case VK_END: case VK_UP: case VK_DOWN: {
            int end = e->key == VK_END;
            float x, y, h;
            layout();
            place_of(c, &x, &y, &h);
            if (e->key == VK_UP) n = offset_at(x, y - h / 2);
            else if (e->key == VK_DOWN) n = offset_at(x, y + h * 1.5f);
            else n = e->ctrl ? (end ? len : 0) : y + h / 2 >= text_h ? (end ? len : c) : offset_at(end ? W : -1, y + h / 2);
            if (end && !e->ctrl && n > c && n < len && ed_text()[n - 1] == ' ') n--; // the space where the line was broken
        }
        }
        ed_set_sel(e->shift ? a : n, n);
    }
}

// voice sets the slot's text. A waiting press or drag keeps pointing at the same text when the slot grows or shrinks before it.
static void voice(const char *s, size_t over) {
    size_t s0, e0, s1, e1;
    ed_slot(&s0, &e0);
    ed_live(s, over);
    ed_slot(&s1, &e1);
    for (int i = 0; i < qn; i++) {
        if (queue[i].type != EV_PRESS && queue[i].type != EV_DRAG) continue;
        size_t *o = &queue[i].off;
        if (*o >= e0) *o = *o - e0 + e1;
        else if (*o > e1) *o = e1;
    }
    follow = 1;
    show();
}

static void commit(void) {
    ed_freeze();
    for (int i = 0; i < qn; i++) apply(&queue[i]);
    qn = 0;
    ed_open_slot();
    follow = 1;
    show();
}

static void say_status(const char *s) {
    snprintf(status, sizeof status, "%s", s);
    show();
}

// ---- the dictation (see dictate.c) ----

typedef struct {
    char *pcm, *text, *err;
    size_t over, cs, n;
    int turn; // of which dictation
} refresh;

static struct {
    int on, turn;       // there is one; its number
    HWND to;            // the window you were in
    buf pcm;
    size_t cs;          // where the current piece starts in the recording
    char *shown;        // the piece's text on view, and up to where in the recording it goes
    size_t shown_n, sent;
    int busy, settling;
    refresh *answer;    // what came while settling
    int started, resume; // resume: paused, but the microphone is opening
    double last_audio, secs;
    char *line;
} S;
static int key; // a KEY_*
static int asked, again; // the shortcut: with no dictation, and with one

#define PAUSED T("Paused, not listening. Enter sends and presses Enter, Esc cancels.", "Σε παύση, δεν ακούω. Enter αποστολή και Enter, Esc ακύρωση.")
#define NO_MIC T("Paused: no sound comes from the microphone.", "Σε παύση: δεν έρχεται ήχος από το μικρόφωνο.")
#define OPENING T("Getting ready...", "Ετοιμασία...")

static void say(int k) {
    if (!key || k == KEY_ESC) key = k;
}

static size_t recorded(void) { return S.pcm.n & ~(size_t)1; }

static DWORD WINAPI hear_run(void *arg) {
    refresh *r = arg;
    int stuck = 0;
    server_start(0);
    for (double end = now() + 5; !server_up(URL) && now() < end;) Sleep(50);
    r->text = transcribe(URL, r->pcm, r->n, &r->over, &stuck, &r->err);
    if (stuck) server_start(1);
    free(r->pcm);
    r->pcm = NULL;
    PostMessageW(win, WM_HEARD, 0, (LPARAM)r);
    return 0;
}

static void hear(size_t n) {
    refresh *r = calloc(1, sizeof *r);
    size_t len = n - S.cs;
    if (!r || !(r->pcm = malloc(len + 1))) die("out of memory");
    memcpy(r->pcm, S.pcm.p + S.cs, len);
    r->cs = S.cs, r->n = len, r->turn = S.turn;
    HANDLE t = CreateThread(NULL, 0, hear_run, r, 0, NULL);
    if (!t) die("CreateThread");
    CloseHandle(t);
    S.busy = 1, S.sent = n;
}

static void drop(refresh *r) {
    free(r->text);
    free(r->err);
    free(r);
}

static void take(refresh *r) {
    if (r->cs == S.cs && r->text && *r->text) {
        free(S.shown);
        S.shown = r->text, S.shown_n = r->cs + r->n;
        r->text = NULL;
        voice(S.shown, r->over);
    }
    drop(r);
}

static void refresh_start(void) {
    size_t n = recorded(), len = n - S.cs;
    if (S.busy || S.settling || n == S.sent || len < MIN_FIRST || speech_in(S.pcm.p + S.cs, len, S.pcm.p, n) < MIN_SPEECH) return;
    hear(n);
}

static void hush(const char *why) {
    mic_close(&S.pcm);
    paused = 1, S.resume = 0;
    say_status(why);
}

static void go_on(void) {
    S.resume = 1, S.last_audio = now();
    say_status(OPENING);
    if (mic_open(win)) hush(NO_MIC);
}

static void audio_came(void) {
    if (!S.on || !mic_read(&S.pcm)) return;
    S.last_audio = now();
    if (S.started && !S.resume) return;
    S.started = 1, S.resume = 0;
    paused = 0, listening = 1;
    say_status(S.line);
}

// one message; 0 when the program is to end
static int message(void) {
    MSG m;
    if (GetMessageW(&m, NULL, 0, 0) <= 0) return PostQuitMessage(0), 0;
    TranslateMessage(&m);
    DispatchMessageW(&m);
    return 1;
}

static refresh *answered(void) {
    while (!S.answer)
        if (!message() || key == KEY_ESC) return NULL;
    refresh *r = S.answer;
    S.answer = NULL, S.busy = 0;
    return r;
}

// settle gives the current piece its final text: what is shown, unless something was said after it. NULL when it fails (*err) or Esc is pressed.
static char *settle(char **err) {
    char *text = NULL;
    S.settling = 1;
    for (int once = 0;; once = 1) {
        if (S.busy) {
            refresh *r = answered();
            if (!r) goto out;
            if (!r->text) {
                *err = r->err ? r->err : fmt("dictate-server");
                r->err = NULL;
                drop(r);
                goto out;
            }
            take(r);
        }
        size_t n = recorded(), from = S.shown ? S.shown_n : S.cs;
        if (once || speech_in(S.pcm.p + from, n - from, S.pcm.p, n) < MIN_SPEECH) break;
        say_status(T("Transcribing...", "Μεταγραφή..."));
        double t0 = now();
        hear(n);
        while (!S.answer && key != KEY_ESC)
            if (!message()) break;
        S.secs = now() - t0;
    }
    text = S.shown ? S.shown : fmt("%s", "");
    S.shown = NULL;
out:
    free(S.shown);
    S.shown = NULL;
    S.settling = 0;
    return text;
}

static void freeze(void) {
    char *err = NULL, *text = settle(&err);
    if (key == KEY_ESC) return free(text), free(err);
    if (text) voice(text, strlen(text));
    commit();
    S.cs = S.shown_n = recorded();
    say_status(err ? err : !paused ? S.line : S.resume ? OPENING : PAUSED);
    free(text);
    free(err);
}

static void save_history(const char *text) {
    if (no_history) return;
    time_t t = time(NULL);
    char when[32], *p = fmt("%s/history.log", data_dir);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&t));
    FILE *f = fopen(p, "a");
    if (f) {
        fprintf(f, "%s (%.2fs)\n%s\n\n", when, S.secs, text);
        fclose(f);
    }
    free(p);
}

static void tray(DWORD what, const wchar_t *note);

static void window_open(void) {
    MONITORINFO mi = {.cbSize = sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(S.to, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT r = mi.rcWork;
    SetWindowPos(win, HWND_TOPMOST, r.left, r.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE); // on that screen, for its DPI
    int dpi = GetDpiForWindow(win), w = MulDiv(W, dpi, 96), h = MulDiv(H, dpi, 96);
    SetWindowPos(win, HWND_TOPMOST, (r.left + r.right - w) / 2, (r.top + r.bottom - h) / 2, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(win);
    SetFocus(win);
}

// fail shows an error until a key
static void fail(char *msg) {
    snprintf(errtext, sizeof errtext, "%s", msg);
    free(msg);
    text_error = 1, listening = 0, key = 0, scroll = 0;
    say_status(T("Esc closes", "Esc κλείσιμο"));
    while (!key && message()) {}
}

static void dictate(void) {
    S.on = 1, S.turn++, S.busy = S.settling = S.started = S.resume = 0;
    S.cs = S.shown_n = S.sent = 0, S.pcm.n = 0, S.secs = 0;
    S.to = GetForegroundWindow();
    tongue_load();
    ed_reset();
    qn = key = hover = text_error = listening = paused = again = 0, clicks.count = 0, scroll = 0;
    say_status(OPENING);
    window_open();

    char *mic = mic_name(), *text = NULL;
    int enter = 0, copy = 0, done = 0;
    S.line = fmt(T("Listening. Enter sends and presses Enter, Ctrl+Enter only sends, Esc cancels. (%s)", "Ακούω. Enter αποστολή και Enter, Ctrl+Enter χωρίς Enter, Esc ακύρωση. (%s)"), mic ? mic : "");
    S.last_audio = now();
    if (!mic) {
        fail(fmt(T("No microphone was found (the system has no audio source).", "Δεν βρέθηκε μικρόφωνο (καμία πηγή ήχου στο σύστημα).")));
        goto out;
    }
    if (mic_open(win)) {
        fail(fmt(T("The microphone (%s) does not open. See in the Settings of Windows whether apps are allowed to use it.", "Το μικρόφωνο (%s) δεν ανοίγει. Δες στις Ρυθμίσεις των Windows αν επιτρέπεται στις εφαρμογές."), mic));
        goto out;
    }
    SetTimer(win, T_REFRESH, REFRESH_MS, NULL);
    SetTimer(win, T_LOOK, 100, NULL);
    while (!done) {
        if (!message()) goto out;
        int k = key;
        key = 0;
        if (k == KEY_ESC || k == KEY_GONE || (k && !S.started)) goto out;
        if (k == KEY_PAUSE) {
            if (paused && !S.resume) go_on();
            else hush(PAUSED);
        } else if (k) done = 1, enter = k == KEY_ENTER, copy = k == KEY_COPY;
        else if (qn && listening) freeze();
        if (!done && now() - S.last_audio > START_TIMEOUT) {
            if (!S.started) {
                fail(fmt(T("No sound comes from the microphone (it was unplugged or does not respond).", "Δεν έρχεται ήχος από το μικρόφωνο (αποσυνδέθηκε ή δεν αποκρίνεται).")));
                goto out;
            }
            if (!paused || S.resume) hush(NO_MIC);
        }
    }
    mic_close(&S.pcm);
    listening = 0;
    show();
    char *err = NULL, *last = settle(&err);
    if (key == KEY_ESC) {
        free(last), free(err);
        goto out;
    }
    if (!last) {
        fail(err ? err : fmt("dictate-server"));
        goto out;
    }
    voice(last, strlen(last));
    free(last);
    commit();
    text = fmt("%s", ed_text());
    trim(text);
    if (!*text) {
        if (!(again && peak_db(S.pcm.p, recorded()) > MUTED)) fail(why_empty(S.pcm.p, recorded(), mic));
        goto out;
    }
    save_history(text);
    ShowWindow(win, SW_HIDE);
    if (copy) copy_text(win, text);
    else if (give_text(win, S.to, text, enter, hot.key)) {
        copy_text(win, text);
        tray(NIM_MODIFY, T(L"The text is in the clipboard: the window you were in is gone, or did not come to the front.", L"Το κείμενο είναι στο πρόχειρο: το παράθυρο όπου ήσουν δεν υπάρχει πια, ή δεν ήρθε μπροστά."));
    }
out:
    S.on = 0;
    KillTimer(win, T_REFRESH);
    KillTimer(win, T_LOOK);
    if (IsWindowVisible(win)) {
        ShowWindow(win, SW_HIDE);
        if (IsWindow(S.to)) SetForegroundWindow(S.to);
    }
    mic_close(&S.pcm);
    buf_free(&S.pcm); // nothing of what was said stays here
    if (S.answer) drop(S.answer), S.answer = NULL;
    free(S.shown), S.shown = NULL;
    free(S.line), S.line = NULL;
    free(text);
    free(mic);
    ed_reset();
}

// ---- the window's messages ----

static int hit(float x, float y) {
    if (x >= W - X_RIGHT - X_SIZE && x < W - X_RIGHT && y >= X_TOP && y < X_TOP + X_SIZE) return CLOSE;
    if (y < TITLE_H) return TITLE;
    if (!listening) return NONE;
    if (y >= BOTTOM && y < BOTTOM + SEND_H)
        for (int i = 0; i < 4; i++)
            if (x >= buttons[i].x0 && x < buttons[i].x1) return buttons[i].what;
    return y < BOTTOM ? TEXT : NONE;
}

static void set_hover(int h) {
    if (h == TEXT || h == TITLE) h = NONE; // only the buttons light up
    if (h != hover) hover = h, show();
}

static size_t text_at(float x, float y) {
    layout();
    return offset_at(x - PAD, y - TEXT_TOP + scroll);
}

static int held(int vk) { return GetKeyState(vk) < 0; }

static void typed(wchar_t c) {
    static wchar_t high;
    wchar_t w[2] = {c};
    int n = 1;
    if (c >= 0xd800 && c < 0xdc00) {
        high = c;
        return;
    }
    if (c >= 0xdc00 && c < 0xe000) w[0] = high, w[1] = c, n = 2;
    if (!listening || c < 0x20 || c == 0x7f) return;
    event e = {.type = EV_TEXT};
    WideCharToMultiByte(CP_UTF8, 0, w, n, e.utf8, sizeof e.utf8 - 1, NULL, NULL);
    push(e);
}

static void pressed(WPARAM k) {
    int ctrl = held(VK_CONTROL) && !held(VK_MENU);
    if (k == VK_ESCAPE) say(KEY_ESC);
    else if (k == VK_RETURN) say(ctrl ? KEY_SEND_ONLY : KEY_ENTER);
    if (!listening) return;
    switch (k) {
    case VK_BACK: case VK_DELETE: case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_HOME: case VK_END:
        push((event){.type = EV_KEY, .key = k, .ctrl = ctrl, .shift = held(VK_SHIFT)});
        return;
    }
    if (!ctrl) return;
    size_t a, c;
    ed_sel(&a, &c);
    if (k == 'A') push((event){.type = EV_ALL});
    else if (k == 'C' && qn) push((event){.type = EV_COPY});
    else if (k == 'C') copy_selection();
    else if (k == 'X' && (qn || a != c)) push((event){.type = EV_CUT});
}

static void menu(void) {
    tongue_load();
    HMENU m = CreatePopupMenu();
    POINT p;
    AppendMenuW(m, MF_STRING, 1, T(L"Languages, words and marks", L"Γλώσσες, λέξεις και σύμβολα"));
    AppendMenuW(m, MF_STRING, 2, T(L"Exit", L"Έξοδος"));
    GetCursorPos(&p);
    SetForegroundWindow(win);
    int c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, win, NULL);
    DestroyMenu(m);
    if (c == 1) {
        server_start(0);
        for (double end = now() + 5; !server_up(URL) && now() < end;) Sleep(50);
        ShellExecuteW(NULL, L"open", L"" URL "/admin", NULL, NULL, SW_SHOWNORMAL);
    } else if (c == 2) {
        tray(NIM_DELETE, NULL);
        PostQuitMessage(0);
    }
}

static UINT taskbar_made;

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    float k = 96.f / GetDpiForWindow(h), x = GET_X_LPARAM(lp) * k, y = GET_Y_LPARAM(lp) * k;
    static int dragging;
    switch (msg) {
    case WM_HOTKEY: case WM_AGAIN:
        if (S.on) again = 1, say(KEY_ENTER);
        else asked = 1;
        return 0;
    case MM_WIM_DATA:
        audio_came();
        return 0;
    case WM_TIMER:
        if (wp == T_REFRESH && S.on) refresh_start();
        if (wp == T_TIP) KillTimer(h, T_TIP), tray(NIM_MODIFY, NULL);
        return 0;
    case WM_HEARD: {
        refresh *r = (refresh *)lp;
        if (!S.on || r->turn != S.turn) drop(r);
        else {
            S.busy = 0;
            if (S.settling) S.answer = r, S.busy = 1; // settle takes it, and clears busy
            else take(r);
        }
        return 0;
    }
    case WM_SHORTCUT: {
        if (!shortcut_set((WORD)lp, (WORD)wp)) return 0;
        SetTimer(h, T_TIP, 500, NULL); // when it is saved too, the icon tells the new one
        return 1;
    }
    case WM_TRAY:
        if ((LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP) && !S.on) menu();
        return 0;
    case WM_PAINT:
        paint();
        ValidateRect(h, NULL);
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (rt) {
            D2D1_SIZE_U s = {LOWORD(lp), HIWORD(lp)};
            ID2D1HwndRenderTarget_Resize(rt, &s);
        }
        return 0;
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)lp;
        target_gone();
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        show();
        return 0;
    }
    case WM_NCHITTEST: {
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &p);
        return hit(p.x * k, p.y * k) == TITLE ? HTCAPTION : HTCLIENT; // Windows drags it by that
    }
    case WM_SETCURSOR: {
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(h, &p);
        int over = hit(p.x * k, p.y * k);
        SetCursor(LoadCursorW(NULL, over == TITLE ? IDC_SIZEALL : over == TEXT ? IDC_IBEAM : over ? IDC_HAND : IDC_ARROW));
        return TRUE;
    }
    case WM_LBUTTONDOWN:
        if (hit(x, y) == TEXT) {
            dragging = 1;
            SetCapture(h);
            push((event){.type = EV_PRESS, .off = text_at(x, y), .time = GetMessageTime(), .x = x, .y = y, .shift = held(VK_SHIFT)});
        }
        return 0;
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        if (dragging && listening) push((event){.type = EV_DRAG, .off = text_at(x, y)});
        set_hover(hit(x, y));
        return 0;
    }
    case WM_MOUSELEAVE: case WM_NCMOUSEMOVE:
        set_hover(NONE);
        break;
    case WM_CAPTURECHANGED:
        dragging = 0;
        return 0;
    case WM_LBUTTONUP:
        if (dragging) {
            ReleaseCapture();
            return 0;
        }
        switch (hit(x, y)) {
        case CLOSE: say(KEY_ESC); break;
        case SENDB: say(KEY_ENTER); break;
        case SENDO: say(KEY_SEND_ONLY); break;
        case COPYB: say(KEY_COPY); break;
        case PAUSEB: say(KEY_PAUSE); break;
        }
        return 0;
    case WM_MOUSEWHEEL:
        scroll -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 27;
        follow = 0;
        show();
        return 0;
    case WM_KEYDOWN:
        pressed(wp);
        return 0;
    case WM_CHAR:
        typed((wchar_t)wp);
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) return 0; // Alt, let go after the shortcut, would open a menu that is not there
        break;
    case WM_CLOSE:
        say(KEY_ESC);
        return 0;
    }
    if (msg == taskbar_made && msg) tray(NIM_ADD, NULL);
    return DefWindowProcW(h, msg, wp, lp);
}

// ---- beside the clock ----

static HICON dot_icon(void) {
    enum { N = 32 };
    BITMAPINFO b = {.bmiHeader = {.biSize = sizeof b.bmiHeader, .biWidth = N, .biHeight = -N, .biPlanes = 1, .biBitCount = 32}};
    UINT32 *p;
    ICONINFO i = {.fIcon = TRUE, .hbmColor = CreateDIBSection(NULL, &b, DIB_RGB_COLORS, (void **)&p, NULL, 0), .hbmMask = CreateBitmap(N, N, 1, 1, NULL)};
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            double a = fmin(fmax(12.5 - hypot(x + 0.5 - N / 2, y + 0.5 - N / 2), 0), 1);
            p[y * N + x] = (UINT32)(a * 255) << 24 | (UINT32)(a * (GREEN >> 16)) << 16 | (UINT32)(a * (GREEN >> 8 & 255)) << 8 | (UINT32)(a * (GREEN & 255));
        }
    HICON icon = CreateIconIndirect(&i);
    DeleteObject(i.hbmColor);
    DeleteObject(i.hbmMask);
    return icon;
}

static void tray(DWORD what, const wchar_t *note) {
    static HICON icon;
    if (!icon) icon = dot_icon();
    NOTIFYICONDATAW n = {.cbSize = sizeof n, .hWnd = win, .uID = 1, .uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | (note ? NIF_INFO : 0),
                         .uCallbackMessage = WM_TRAY, .hIcon = icon};
    _snwprintf(n.szTip, sizeof n.szTip / sizeof *n.szTip - 1, L"%ls: %hs", T(L"Dictation", L"Υπαγόρευση"), shortcut_now());
    if (note) wcsncpy(n.szInfo, note, sizeof n.szInfo / sizeof *n.szInfo - 1), wcscpy(n.szInfoTitle, T(L"Dictation", L"Υπαγόρευση"));
    Shell_NotifyIconW(what, &n);
}

static char *folder(const wchar_t *name) {
    wchar_t w[MAX_PATH * 4];
    char s[MAX_PATH * 4];
    if (!GetEnvironmentVariableW(name, w, sizeof w / sizeof *w)) die("%ls", name);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, sizeof s, NULL, NULL);
    return fmt("%s", s);
}

int WINAPI wWinMain(HINSTANCE me, HINSTANCE none, PWSTR line, int how) {
    (void)none, (void)line, (void)how;
    self = me;
    _set_fmode(_O_BINARY);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    char *local = folder(L"LOCALAPPDATA"), *roaming = folder(L"APPDATA");
    data_dir = fmt("%s/dictate", local);
    CreateDirectoryW(wide(data_dir), NULL);
    _putenv_s("XDG_CONFIG_HOME", roaming); // conf_path: %APPDATA%\dictate
    for (int i = 1; i < __argc; i++) {
        if (!wcscmp(__wargv[i], L"--server")) serving = 1;
        else if (!wcscmp(__wargv[i], L"--no-history")) no_history = 1;
    }
    wchar_t exe[MAX_PATH * 4];
    GetModuleFileNameW(NULL, exe, sizeof exe / sizeof *exe);
    wcscpy(wcsrchr(exe, '\\') + 1, L"" MODEL); // the model is beside the program
    if (!getenv("DICTATE_MODEL")) {
        char path[MAX_PATH * 4];
        WideCharToMultiByte(CP_UTF8, 0, exe, -1, path, sizeof path, NULL, NULL);
        _putenv_s("DICTATE_MODEL", path);
    }
    if (serving) return serve();
    tongue_load();

    CreateMutexW(NULL, FALSE, L"Local\\dictate");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { // started once more: as the shortcut
        HWND there = FindWindowW(L"dictate", NULL);
        if (there) AllowSetForegroundWindow(ASFW_ANY), PostMessageW(there, WM_AGAIN, 0, 0);
        return 0;
    }
    InitializeCriticalSection(&server_lock);
    server_job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = {.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
    SetInformationJobObject(server_job, JobObjectExtendedLimitInformation, &lim, sizeof lim);

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &IID_ID2D1Factory, NULL, (void **)&d2d)) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, &IID_IDWriteFactory, (IUnknown **)&dw)) ||
        FAILED(IDWriteFactory_CreateTextFormat(dw, L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, TEXT_PX, L"el", &text_format)) ||
        FAILED(IDWriteFactory_CreateTextFormat(dw, L"Segoe UI", NULL, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, STATUS_PX, L"el", &small_format)))
        die("DirectWrite");

    taskbar_made = RegisterWindowMessageW(L"TaskbarCreated"); // Explorer started again: the icon goes back
    WNDCLASSW c = {.lpfnWndProc = proc, .hInstance = self, .lpszClassName = L"dictate"};
    RegisterClassW(&c);
    ed_reset();
    win = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"dictate", L"dictate", WS_POPUP, 0, 0, W, H, NULL, NULL, self, NULL);
    if (!win) die("CreateWindow");
    DWORD round = 2 /* DWMWCP_ROUND */, edge = (BORDER & 255) << 16 | (BORDER & 0xff00) | BORDER >> 16;
    DwmSetWindowAttribute(win, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof round);
    DwmSetWindowAttribute(win, 34 /* DWMWA_BORDER_COLOR */, &edge, sizeof edge);
    tray(NIM_ADD, NULL);
    WORD key, mods;
    shortcut_read(shortcut_now(), &key, &mods);
    if (!shortcut_set(key, mods)) {
        char *note = fmt(T("Another program has %s: click the dot and choose another shortcut.", "Το %s το έχει άλλο πρόγραμμα: κάνε κλικ στην τελεία και διάλεξε άλλη συντόμευση."), shortcut_now());
        tray(NIM_MODIFY, wide(note));
        free(note);
    }
    server_start(0);
    while (message())
        while (asked) asked = 0, dictate();
    tray(NIM_DELETE, NULL);
    return 0;
}
