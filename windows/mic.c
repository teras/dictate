// The microphone that Windows has as the default one, by waveIn, which gives any of them as 16 kHz mono.
#include <windows.h>
#include <mmsystem.h>
#include <string.h>

#include "mic.h"

enum { PIECES = 40, PIECE = BYTES_PER_SEC / 20 }; // 50 ms each: two seconds while nobody looks
static HWAVEIN in;
static WAVEHDR head[PIECES];
static char data[PIECES][PIECE];
static int at; // the piece that is filled next

int mic_open(HWND tell) {
    WAVEFORMATEX f = {.wFormatTag = WAVE_FORMAT_PCM, .nChannels = 1, .nSamplesPerSec = SAMPLE_RATE, .nAvgBytesPerSec = BYTES_PER_SEC,
                      .nBlockAlign = 2, .wBitsPerSample = 16};
    if (waveInOpen(&in, WAVE_MAPPER, &f, (DWORD_PTR)tell, 0, CALLBACK_WINDOW)) return in = NULL, -1;
    at = 0;
    for (int i = 0; i < PIECES; i++) {
        head[i] = (WAVEHDR){.lpData = data[i], .dwBufferLength = PIECE};
        waveInPrepareHeader(in, &head[i], sizeof *head);
        waveInAddBuffer(in, &head[i], sizeof *head);
    }
    if (!waveInStart(in)) return 0;
    mic_close(&(buf){0});
    return -1;
}

size_t mic_read(buf *pcm) {
    size_t n = 0;
    for (int i = 0; in && i < PIECES && head[at].dwFlags & WHDR_DONE; i++, at = (at + 1) % PIECES) {
        buf_add(pcm, data[at], head[at].dwBytesRecorded);
        n += head[at].dwBytesRecorded;
        head[at].dwFlags &= ~WHDR_DONE;
        waveInAddBuffer(in, &head[at], sizeof *head);
    }
    return n;
}

void mic_close(buf *pcm) {
    if (!in) return;
    waveInReset(in); // the pieces come back, the last one as full as it is
    for (int i = 0; i < PIECES; i++, at = (at + 1) % PIECES) {
        if (head[at].dwFlags & WHDR_DONE) buf_add(pcm, data[at], head[at].dwBytesRecorded);
        waveInUnprepareHeader(in, &head[at], sizeof *head);
    }
    waveInClose(in);
    in = NULL;
}

char *mic_name(void) {
    WAVEINCAPSW c;
    char s[128] = "";
    if (!waveInGetNumDevs() || waveInGetDevCapsW(WAVE_MAPPER, &c, sizeof c)) return NULL;
    DWORD id = 0, how = 0;
    if (!waveInMessage((HWAVEIN)(UINT_PTR)WAVE_MAPPER, 0x2000 + 21 /* DRVM_MAPPER_PREFERRED_GET */, (DWORD_PTR)&id, (DWORD_PTR)&how) && id != (DWORD)-1)
        waveInGetDevCapsW(id, &c, sizeof c);
    WideCharToMultiByte(CP_UTF8, 0, c.szPname, -1, s, sizeof s, NULL, NULL);
    return fmt("%s", s);
}
