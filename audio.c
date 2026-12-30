#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dictate.h"

#ifndef _WIN32 // windows/dictate.c records by itself
// rec_start runs pw-record on the default source, its audio coming to r->fd, after what r has already.
int rec_start(recorder *r) {
    int p[2];
    r->pid = 0, r->fd = -1;
    r->pcm.n = rec_len(r);
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    r->pid = fork();
    if (r->pid < 0) return -1;
    if (r->pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        setpgid(0, 0); // Ctrl+C in the terminal is for dictate, which then stops this
        dup2(p[1], 1);
        int dn = open("/dev/null", O_RDWR);
        dup2(dn, 0);
        dup2(dn, 2);
        execlp("pw-record", "pw-record", "-a", "--rate", "16000", "--channels", "1", "--format", "s16", "-", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    r->fd = p[0];
    fcntl(r->fd, F_SETFL, O_NONBLOCK);
    fcntl(r->fd, F_SETPIPE_SZ, 1 << 20); // half a minute of audio while the server keeps us waiting
    return 0;
}

ssize_t rec_read(recorder *r) {
    if (r->fd < 0) return 0;
    char tmp[16384];
    ssize_t n = read(r->fd, tmp, sizeof tmp);
    if (n > 0) {
        buf_add(&r->pcm, tmp, n);
        return n;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return -1;
    close(r->fd);
    r->fd = -1;
    return 0;
}

void rec_stop(recorder *r) {
    if (r->pid > 0) kill(r->pid, SIGINT);
    if (r->fd >= 0) {
        fcntl(r->fd, F_SETFL, 0); // what is still in the pipe, up to its end
        while (rec_read(r) != 0) {}
    }
    if (r->pid > 0) {
        while (waitpid(r->pid, NULL, 0) < 0 && errno == EINTR) {}
        r->pid = 0;
    }
}

#endif

size_t rec_len(recorder *r) { return r->pcm.n & ~(size_t)1; }

static void le32(unsigned char *p, uint32_t v) {
    p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24;
}

void wav_header(unsigned char h[44], size_t n) {
    memcpy(h, "RIFF", 4);
    le32(h + 4, 36 + n);
    memcpy(h + 8, "WAVEfmt ", 8);
    le32(h + 16, 16);
    h[20] = 1, h[21] = 0;     // PCM
    h[22] = 1, h[23] = 0;     // mono
    le32(h + 24, SAMPLE_RATE);
    le32(h + 28, BYTES_PER_SEC);
    h[32] = 2, h[33] = 0;     // block align
    h[34] = 16, h[35] = 0;    // bits
    memcpy(h + 36, "data", 4);
    le32(h + 40, n);
}

const char *wav_pcm(const char *wav, size_t n, size_t *len) {
    const unsigned char *p = (const unsigned char *)wav, *end = p + n;
    static const unsigned char ours[16] = {1, 0, 1, 0, SAMPLE_RATE & 255, SAMPLE_RATE >> 8, 0, 0, BYTES_PER_SEC & 255, BYTES_PER_SEC >> 8, 0, 0, 2, 0, 16, 0};
    if (n < 12 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4)) return NULL;
    int known = 0;
    for (p += 12; end - p >= 8;) {
        size_t size = p[4] | p[5] << 8 | p[6] << 16 | (size_t)p[7] << 24, there = end - p - 8;
        if (!memcmp(p, "data", 4)) {
            *len = (size < there ? size : there) & ~(size_t)1; // (ffmpeg into a pipe does not know the size)
            return known ? (const char *)p + 8 : NULL;
        }
        if (size > there) return NULL;
        if (!memcmp(p, "fmt ", 4)) {
            if (size < 16 || memcmp(p + 8, ours, 16)) return NULL;
            known = 1;
        }
        size += size & 1;
        p += 8 + (size < there ? size : there);
    }
    return NULL;
}

#ifndef _WIN32
int decode_file(const char *path, buf *pcm, char **err) {
    char *argv[] = {"ffmpeg", "-loglevel", "error", "-i", (char *)path, "-f", "s16le", "-ar", "16000", "-ac", "1", "-", NULL};
    int st = run(argv, NULL, 0, pcm);
    if (st != 0) {
        *err = st < 0 ? fmt(T("ffmpeg: not found", "ffmpeg: δεν βρέθηκε")) : fmt(T("ffmpeg: cannot read %s", "ffmpeg: δεν διαβάζει το %s"), path);
        return -1;
    }
    pcm->n &= ~(size_t)1;
    return 0;
}
#endif

static int sample(const char *pcm, size_t i) {
    const unsigned char *p = (const unsigned char *)pcm + 2 * i;
    return (int16_t)(p[0] | p[1] << 8);
}

double peak_db(const char *pcm, size_t n) {
    int peak = 0;
    for (size_t i = 0; i < n / 2; i++) {
        int v = abs(sample(pcm, i));
        if (v > peak) peak = v;
    }
    return peak ? 20 * log10(peak / 32768.0) : -INFINITY;
}

char *why_empty(const char *pcm, size_t n, const char *mic) {
    if (n == 0) return fmt(T("No sound came from the microphone (%s).", "Δεν ήρθε καθόλου ήχος από το μικρόφωνο (%s)."), mic);
    double p = peak_db(pcm, n);
    if (p <= MUTED)
        return fmt(T("The microphone (%s) gives only silence (peak level %.1f dB): is it muted, or the wrong device?", "Το μικρόφωνο (%s) δίνει μόνο σιωπή (μέγιστη στάθμη %.1f dB): μήπως είναι σε σίγαση ή λάθος συσκευή;"), mic, p);
    return fmt(T("No speech was recognised (peak level %.1f dB).", "Δεν αναγνωρίστηκε ομιλία (μέγιστη στάθμη %.1f dB)."), p);
}

// rms of each 20 ms frame; returns how many
enum { FRAME = SAMPLE_RATE / 50 };
static size_t frames(const char *pcm, size_t n, double **out) {
    size_t nf = n / 2 / FRAME;
    *out = malloc((nf ? nf : 1) * sizeof(double));
    for (size_t f = 0; f < nf; f++) {
        double e = 0;
        for (size_t k = f * FRAME; k < (f + 1) * FRAME; k++) {
            double v = sample(pcm, k);
            e += v * v;
        }
        (*out)[f] = sqrt(e / FRAME);
    }
    return nf;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// speech_in is how many seconds of part are as loud as speech in all: 20 ms frames within 20 dB
// of all's loud frames (its 98th percentile: most of a dictation may be quiet).
double speech_in(const char *part, size_t pn, const char *all, size_t an) {
    double *ref, *pr;
    size_t nr = frames(all, an, &ref);
    if (nr == 0) {
        free(ref);
        return 0;
    }
    qsort(ref, nr, sizeof *ref, cmp_double);
    double loud = ref[nr * 98 / 100] * 0.1;
    size_t np = frames(part, pn, &pr), c = 0;
    for (size_t i = 0; i < np; i++) c += pr[i] >= loud;
    free(ref);
    free(pr);
    return c / 50.0;
}

size_t pause_in(const char *pcm, size_t n, double seconds) {
    double *f, *sorted;
    size_t nf = frames(pcm, n, &f), need = seconds * 50, at = 0, quiet = 0;
    frames(pcm, n, &sorted);
    if (nf) qsort(sorted, nf, sizeof *sorted, cmp_double);
    double loud = nf ? sorted[nf * 9 / 10] * 0.1 : 0;
    for (size_t i = 0; i < nf; i++) {
        if (f[i] < loud) {
            quiet++;
            continue;
        }
        if (quiet >= need && quiet < i) at = i - quiet / 2; // speech before it and after it
        quiet = 0;
    }
    free(f);
    free(sorted);
    return at * FRAME * 2;
}
