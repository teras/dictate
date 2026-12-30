// What the user has chosen, in ~/.config/dictate: the languages, that of the messages too (settings), and the words that are put right (words.txt).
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

static char *shortcut; // as saved, NULL: none was chosen

static int choose(const char *first, const char *second, int el) {
    char *path = conf_path("settings"), *s = fmt("language=%s\nsecond=%s\ninterface=%s\n%s%s%s", first, second ? second : "", el ? "el" : "en",
                                                 shortcut ? "shortcut=" : "", shortcut ? shortcut : "", shortcut ? "\n" : "");
    int st = write_file(path, s, strlen(s));
    free(s);
    free(path);
    return st;
}

int languages_choose(const char *first, const char *second) {
    tongue_load();
    shortcut_saved();
    return choose(first, second, greek);
}

void tongue_load(void) {
    char *path = conf_path("settings"), *s = read_file(path);
    greek = s && (!strncmp(s, "interface=el", 12) || strstr(s, "\ninterface=el"));
    free(s);
    free(path);
}

int tongue_choose(int el) {
    const char *both[2];
    languages_chosen(both);
    shortcut_saved();
    if (choose(both[0], both[1], el)) return -1;
    greek = el;
    return 0;
}

const char *shortcut_saved(void) {
    char *path = conf_path("settings"), *s = read_file(path), *line = s ? strstr(s, "\nshortcut=") : NULL;
    free(shortcut);
    shortcut = NULL;
    if (line) {
        line += 10;
        line[strcspn(line, "\r\n")] = 0;
        if (*line) shortcut = strdup(line);
    }
    free(s);
    free(path);
    return shortcut;
}

int shortcut_save(const char *name) {
    const char *both[2];
    languages_chosen(both);
    tongue_load();
    free(shortcut);
    shortcut = strdup(name);
    return choose(both[0], both[1], greek);
}
