#ifndef GIVE_H
#define GIVE_H
#include <windows.h>

#include "../dictate.h"

wchar_t *wide(const char *s); // malloc'd
int copy_text(HWND own, const char *text); // to the clipboard; 0: it could not
int give_text(HWND own, HWND to, const char *text, int enter, WORD key); // key: that of the shortcut, which may still be down. -1: that window is gone, or does not come to the front
#endif
