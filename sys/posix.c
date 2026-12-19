// What the POSIX backends (uring.c, kqueue.c) share beyond common.c: native errors as
// RATIO_E*, ratio_close and the blocking socket helpers.

#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __linux__
// The contract's errors are Linux's own numbers, so native errors pass through as they are,
// and so do those outside the table (CONTRACT.md, "Errors").
#define SAME_AS_LINUX(name, value) _Static_assert(RATIO_##name == name, "RATIO_" #name " is Linux's " #name);
RATIO_ERRORS(SAME_AS_LINUX)
#undef SAME_AS_LINUX

int error_of(int e) {
    return -e;
}
#else
// FreeBSD has no ETIME, and nothing native gives it: a negative number matches no errno.
#ifndef ETIME
#define ETIME (-1)
#endif
// native errno -> RATIO_E*, one row per RATIO_ERRORS row.
#define NATIVE_ROW(name, value) {name, RATIO_##name},
static const struct {
    int native, ratio;
} ERRORS[] = {RATIO_ERRORS(NATIVE_ROW)};
#undef NATIVE_ROW

int error_of(int e) {
    for (size_t i = 0; i < sizeof ERRORS / sizeof *ERRORS; i++) {
        if (ERRORS[i].native == e) return -ERRORS[i].ratio;
    }
    return -RATIO_EIO;
}
#endif

int ratio_close(int32_t fd) {
    pthread_mutex_lock(&table_lock);
    // Under the lock, so no driver opens or closes the number between check and close.
    int result = any_driver_fd(fd) ? -RATIO_EBADF : close(fd) < 0 ? error_of(errno) : 0;
    pthread_mutex_unlock(&table_lock);
    return result;
}

int ratio_tcp_socket(void) {
#ifdef SOCK_CLOEXEC
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    // macOS has no SOCK_CLOEXEC.
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int err = errno;
        close(fd);
        errno = err;
        fd = -1;
    }
#endif
    return fd < 0 ? error_of(errno) : fd;
}

int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog) {
    int fd = ratio_tcp_socket();
    if (fd < 0) return fd;
    int on = 1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip)};
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 || listen(fd, backlog) < 0) {
        int err = error_of(errno);
        close(fd);
        return err;
    }
    return fd;
}

int ratio_local_port(int32_t fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    return getsockname(fd, (struct sockaddr *)&addr, &len) < 0 ? error_of(errno) : ntohs(addr.sin_port);
}
