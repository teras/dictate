#include "compat.h"
#undef rename
#undef fcntl
#undef poll
#undef read
#undef write
#undef recv
#undef send
#undef setsockopt
#undef close
#undef pthread_cond_timedwait

int mono_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until) {
    struct timespec mono, wall;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    clock_gettime(CLOCK_REALTIME, &wall);
    wall.tv_sec += until->tv_sec - mono.tv_sec;
    wall.tv_nsec += until->tv_nsec - mono.tv_nsec;
    if (wall.tv_nsec < 0) wall.tv_nsec += 1000000000, wall.tv_sec--;
    if (wall.tv_nsec >= 1000000000) wall.tv_nsec -= 1000000000, wall.tv_sec++;
    return pthread_cond_timedwait(c, m, &wall);
}

void *memmem(const void *all, size_t n, const void *part, size_t m) {
    const char *a = all;
    if (!m) return (void *)a;
    for (; n >= m; a++, n--) {
        const char *b = memchr(a, *(const char *)part, n - m + 1);
        if (!b) return NULL;
        n -= b - a, a = b;
        if (!memcmp(a, part, m)) return (void *)a;
    }
    return NULL;
}

char *strcasestr(const char *all, const char *part) {
    size_t n = strlen(part);
    for (; *all; all++)
        if (!_strnicmp(all, part, n)) return (char *)all;
    return n ? NULL : (char *)all;
}

char *strndup(const char *s, size_t n) {
    size_t len = strnlen(s, n);
    char *t = malloc(len + 1);
    if (t) memcpy(t, s, len), t[len] = 0;
    return t;
}

int over_rename(const char *from, const char *to) {
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
    errno = EACCES;
    return -1;
}

static int failed(void) {
    int e = WSAGetLastError();
    errno = e == WSAEWOULDBLOCK ? EAGAIN : e == WSAEINTR ? EINTR : e == WSAEADDRINUSE || e == WSAEACCES ? EADDRINUSE : EIO;
    return -1;
}

int so_fcntl(int fd, int what, int flags) {
    u_long on = 1;
    if (what != F_SETFL || flags != O_NONBLOCK) return 0;
    return ioctlsocket(fd, FIONBIO, &on) ? failed() : 0;
}

// so_poll leaves out the negative ones, which WSAPoll would answer for at once.
int so_poll(struct pollfd *p, int n, int ms) {
    WSAPOLLFD q[64];
    int at[64], m = 0;
    for (int i = 0; i < n; i++) {
        p[i].revents = 0;
        if (p[i].fd == INVALID_SOCKET || m == 64) continue;
        at[m] = i, q[m++] = p[i];
    }
    int r = WSAPoll(q, m, ms);
    if (r < 0) return failed();
    for (int i = 0; i < m; i++) p[at[i]].revents = q[i].revents;
    return r;
}

int so_accept(int fd) {
    SOCKET s = accept(fd, NULL, NULL);
    if (s == INVALID_SOCKET) return failed();
    so_fcntl((int)s, F_SETFL, O_NONBLOCK);
    return (int)s;
}

// an eventfd is a socket that sends to itself
int so_eventfd(void) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int n = sizeof a;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET || bind(s, (void *)&a, sizeof a) || getsockname(s, (void *)&a, &n) || connect(s, (void *)&a, sizeof a)) return failed();
    so_fcntl((int)s, F_SETFL, O_NONBLOCK);
    return (int)s;
}
ssize_t so_drain(int fd, void *p, size_t n) {
    ssize_t r, last = -1;
    while ((r = so_recv(fd, p, n)) > 0) last = r;
    return last;
}

ssize_t so_recv(int fd, void *p, size_t n) {
    int r = recv(fd, p, (int)n, 0);
    return r < 0 ? failed() : r;
}
ssize_t so_send(int fd, const void *p, size_t n) {
    int r = send(fd, p, n > 1 << 30 ? 1 << 30 : (int)n, 0);
    return r < 0 ? failed() : r;
}

int so_option(int fd, int level, int name, const void *v, int n) {
    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        const struct timeval *t = v;
        DWORD ms = t->tv_sec * 1000 + t->tv_usec / 1000;
        return setsockopt(fd, level, name, (void *)&ms, sizeof ms) ? failed() : 0;
    }
    if (level == SOL_SOCKET && name == SO_REUSEADDR) name = SO_EXCLUSIVEADDRUSE; // here the other lets a second program take the address
    return setsockopt(fd, level, name, v, n) ? failed() : 0;
}
