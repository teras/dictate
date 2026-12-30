// What the shared files ask of Linux, as Windows has it. The Makefile puts it before each of them; the headers of
// compat/, which Windows does not have, only lead here.
#ifndef COMPAT_H
#define COMPAT_H

#define _GNU_SOURCE

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define tell tell_server // io.h has another
#define PATIENCE 90 // seconds for the server's answer: the first one after an installation makes the card's programs too

// MinGW's threads wait until a time of the clock on the wall alone; this waits until one of CLOCK_MONOTONIC.
int mono_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until);
#define pthread_condattr_setclock(attr, clock) ((void)(attr))
#define pthread_cond_timedwait mono_timedwait

// ---- the shortcut that starts a dictation (dictate.c) ----
enum { SHORTCUT_OK, SHORTCUT_BAD, SHORTCUT_TAKEN };
const char *shortcut_now(void);
int shortcut_take(const char *name); // has the window take it, in the place of the one that it has

// ---- strings ----
void *memmem(const void *all, size_t n, const void *part, size_t m);
char *strcasestr(const char *all, const char *part);
char *strndup(const char *s, size_t n);

// ---- files: their names are UTF-8 (dictate.manifest) ----
#define mkdir(path, mode) _mkdir(path)
#define fsync(fd) _commit(fd)
int over_rename(const char *from, const char *to); // that of Windows does not go over a file that is there
#define rename over_rename

// ---- sockets ----
#define MSG_NOSIGNAL 0
#define SHUT_WR SD_SEND
#define SOCK_CLOEXEC 0
#define SOCK_NONBLOCK 0
#define SIGPIPE SIGTERM // there is none: this is asked for only to be ignored
#define F_SETFD 1
#define F_SETFL 2
#define FD_CLOEXEC 0
#define O_NONBLOCK 1
#define EFD_CLOEXEC 0
#define EFD_NONBLOCK 0
int so_fcntl(int fd, int what, int flags);
int so_poll(struct pollfd *p, int n, int ms);
int so_accept(int fd);
int so_eventfd(void);
ssize_t so_drain(int fd, void *p, size_t n);
ssize_t so_recv(int fd, void *p, size_t n);
ssize_t so_send(int fd, const void *p, size_t n);
int so_option(int fd, int level, int name, const void *v, int n);
#define fcntl so_fcntl
#define poll so_poll
#define accept4(fd, a, n, flags) so_accept(fd)
#define eventfd(n, flags) so_eventfd()
#define read so_drain
#define write so_send
#define recv(fd, p, n, flags) so_recv(fd, p, n)
#define send(fd, p, n, flags) so_send(fd, p, n)
#define setsockopt so_option
#define close closesocket

#endif
