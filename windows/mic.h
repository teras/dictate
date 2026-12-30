#ifndef MIC_H
#define MIC_H
#include <windows.h>

#include "../dictate.h"

int mic_open(HWND tell);     // tell gets a message whenever there is more to read; -1: it does not open
size_t mic_read(buf *pcm);   // adds what has come, and tells how much
void mic_close(buf *pcm);    // adds the last of it
char *mic_name(void);        // malloc'd, NULL: there is none
#endif
