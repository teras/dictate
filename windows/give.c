// The text given to the window you were in: whole, by its Ctrl+V, and the clipboard gets back what it had.
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#include "give.h"

typedef struct {
    UINT format;
    HGLOBAL data;
} kept;

static int clip_open(HWND own) {
    for (int i = 0; i < 25; i++, Sleep(20))
        if (OpenClipboard(own)) return 1;
    return 0;
}

static HGLOBAL block(const void *p, size_t n) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
    void *to = g ? GlobalLock(g) : NULL;
    if (!to) return NULL;
    memcpy(to, p, n);
    GlobalUnlock(g);
    return g;
}

// handles of pictures and the like are no memory: Windows makes them again from the other formats
static int memory(UINT f) {
    return f != CF_BITMAP && f != CF_PALETTE && f != CF_METAFILEPICT && f != CF_ENHMETAFILE && !(f >= CF_OWNERDISPLAY && f <= 0x8e) && !(f >= 0x200 && f <= 0x3ff);
}

static int clip_keep(HWND own, kept *k, int most) {
    int n = 0;
    if (!clip_open(own)) return 0;
    for (UINT f = 0; n < most && (f = EnumClipboardFormats(f));) {
        HGLOBAL g = memory(f) ? GetClipboardData(f) : NULL;
        size_t size = g ? GlobalSize(g) : 0;
        void *p = size ? GlobalLock(g) : NULL;
        if (!p) continue;
        if ((k[n].data = block(p, size))) k[n++].format = f;
        GlobalUnlock(g);
    }
    CloseClipboard();
    return n;
}

static void clip_back(HWND own, kept *k, int n) {
    int open = clip_open(own);
    if (open) EmptyClipboard();
    for (int i = 0; i < n; i++)
        if (!open || !SetClipboardData(k[i].format, k[i].data)) GlobalFree(k[i].data);
    if (open) CloseClipboard();
}

wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = calloc(n + 1, sizeof *w);
    if (!w) die("out of memory");
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

// passing: it is there only to be pasted, and is not for the clipboard's history
static int clip_put(HWND own, const char *text, int passing) {
    wchar_t *w = wide(text);
    HGLOBAL g = block(w, (wcslen(w) + 1) * sizeof *w);
    free(w);
    if (!g || !clip_open(own)) return GlobalFree(g), 0;
    EmptyClipboard();
    int ok = SetClipboardData(CF_UNICODETEXT, g) != NULL;
    if (passing) {
        DWORD no = 0;
        SetClipboardData(RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), block(&no, sizeof no));
    }
    CloseClipboard();
    return ok;
}
int copy_text(HWND own, const char *text) { return clip_put(own, text, 0); }

static void strike(WORD key, int up) {
    INPUT i = {.type = INPUT_KEYBOARD, .ki = {.wVk = key, .wScan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC), .dwFlags = up ? KEYEVENTF_KEYUP : 0}};
    SendInput(1, &i, sizeof i);
}

// The keys that ended the dictation may still be down: with them Ctrl+V would be another.
static void hands_off(WORD key) {
    const WORD keys[] = {VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU, VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN, VK_RETURN, key};
    for (double end = now() + 2;; Sleep(10)) {
        int down = 0;
        for (size_t i = 0; i < sizeof keys / sizeof *keys; i++)
            if (GetAsyncKeyState(keys[i]) & 0x8000) {
                down = 1;
                if (now() > end) strike(keys[i], 1);
            }
        if (!down || now() > end) return;
    }
}

int give_text(HWND own, HWND to, const char *text, int enter, WORD key) {
    if (!IsWindow(to)) return -1;
    SetForegroundWindow(to);
    for (double end = now() + 1; GetForegroundWindow() != to; Sleep(10))
        if (now() > end) return -1;
    hands_off(key);
    static kept k[64];
    int n = clip_keep(own, k, 64);
    if (!clip_put(own, text, 1)) {
        for (int i = 0; i < n; i++) GlobalFree(k[i].data);
        return -1;
    }
    Sleep(50);
    if (GetForegroundWindow() != to) return clip_back(own, k, n), -1;
    strike(VK_CONTROL, 0), strike('V', 0), strike('V', 1), strike(VK_CONTROL, 1);
    if (enter) {
        Sleep(150);
        if (GetForegroundWindow() == to) strike(VK_RETURN, 0), strike(VK_RETURN, 1);
    }
    Sleep(500); // it reads the clipboard in its own time
    clip_back(own, k, n);
    return 0;
}
