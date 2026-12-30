// The model that writes down what is said: Cohere Transcribe, by transcribe.cpp, loaded when it is first wanted.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <transcribe.h>

#include "server.h"

#define SURE (4 * BYTES_PER_SEC) // of so much audio the model finds the language by itself

static struct transcribe_session *model;

static void quiet(transcribe_log_level level, const char *text, void *data) { (void)level, (void)text, (void)data; }

static int load(char **err) {
    const char *home = getenv("HOME"), *own = getenv("DICTATE_MODEL");
    char *path = own && *own ? strdup(own) : fmt("%s/.local/share/dictate/cohere-transcribe-2.0-Q8_0.gguf", home ? home : "");
    double t0 = now();
    static int once;
    if (!once++) transcribe_log_set(quiet, NULL);
    transcribe_status st = transcribe_open(path, NULL, NULL, &model);
    if (st == TRANSCRIBE_OK) fprintf(stderr, "the model was loaded in %.1fs\n", now() - t0);
    else {
        model = NULL;
        *err = fmt("%s: %s", path, transcribe_status_string(st));
    }
    free(path);
    return model ? 0 : -1;
}

int model_loaded(void) { return model != NULL; }

void model_free(void) {
    if (model) transcribe_close(model);
    model = NULL;
}

// The model is given at least so much audio, quiet after what there is: of less it makes up words (of 0.3 seconds with
// a key's sound it hears "Ευχαριστώ").
#define LEAST (SAMPLE_RATE * 3 / 2)

char *model_hear(const char *pcm, size_t n, char **err) {
    if (!model && load(err)) return NULL;
    if (n < 2) return strdup("");
    size_t all = n / 2 < LEAST ? LEAST : n / 2;
    float *f = calloc(all, sizeof *f);
    if (!f) die("out of memory");
    for (size_t i = 0; i < n / 2; i++) f[i] = (int16_t)((unsigned char)pcm[2 * i] | (unsigned char)pcm[2 * i + 1] << 8) / 32768.f;
    const char *both[2];
    languages_chosen(both);
    struct transcribe_run_params p;
    transcribe_run_params_init(&p);
    p.language = both[1] && n >= SURE ? NULL : both[0]; // told one, it writes even another's first letter with its alphabet
    transcribe_status st = transcribe_run(model, f, all, &p);
    free(f);
    if (st == TRANSCRIBE_OK) return strdup(transcribe_full_text(model));
    *err = fmt("%s", transcribe_status_string(st));
    return NULL;
}
