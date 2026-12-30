// What the user has chosen, in ~/.config/dictate: the languages (settings), and the words that are put right (words.txt).
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "server.h"

const char *const languages[] = {"en", "el", "ar", "de", "es", "fr", "it", "ja", "ko", "nl", "pl", "pt", "vi", "zh", NULL};

int write_file(const char *path, const char *text, size_t n) {
    char *dir = strdup(path), *slash = strrchr(dir, '/'), *part = fmt("%s.part", path);
    if (slash) *slash = 0, mkdir(dir, 0755);
    FILE *f = fopen(part, "w");
    int bad = !f || fwrite(text, 1, n, f) != n || fflush(f) || fsync(fileno(f));
    int why = errno;
    if (f && fclose(f) && !bad) bad = 1, why = errno;
    if (!bad && rename(part, path)) bad = 1, why = errno;
    if (bad) unlink(part);
    free(part);
    free(dir);
    errno = why;
    return bad ? -1 : 0;
}

const char *language_known(const char *name) {
    for (int i = 0; languages[i]; i++)
        if (!strcmp(languages[i], name)) return languages[i];
    return NULL;
}

void languages_chosen(const char *both[2]) {
    char *path = conf_path("settings"), *s = read_file(path), *save;
    both[0] = both[1] = NULL;
    for (char *line = s ? strtok_r(s, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        int i = !strncmp(line, "language=", 9) ? 0 : !strncmp(line, "second=", 7) ? 1 : -1;
        if (i < 0) continue;
        char *v = strchr(line, '=') + 1;
        trim(v);
        both[i] = language_known(v);
    }
    if (!both[0]) both[0] = languages[0];
    if (both[1] == both[0]) both[1] = NULL;
    free(s);
    free(path);
}

int languages_choose(const char *first, const char *second) {
    char *path = conf_path("settings"), *s = fmt("language=%s\nsecond=%s\n", first, second ? second : "");
    int st = write_file(path, s, strlen(s));
    free(s);
    free(path);
    return st;
}
