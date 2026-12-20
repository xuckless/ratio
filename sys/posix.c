// What the POSIX backends (uring.c, epoll.c, kqueue.c) share beyond common.c: native errors as
// RATIO_E*, ratio_close, the clock and the file ops. The socket helpers are socket.c's.

#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// macOS declares no fdatasync: FSYNC_DATA is fsync there, which, as macOS's fsync always does,
// flushes to the drive but not out of its cache (F_FULLFSYNC would).
#ifdef __APPLE__
#define fdatasync fsync
#endif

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
    lock_table();
    // Under the lock, so no driver opens or closes the number between check and close.
    int result = any_driver_fd(fd) ? -RATIO_EBADF : close(fd) < 0 ? error_of(errno) : 0;
    unlock_table();
    return result;
}

// CLOCK_MONOTONIC, which io_uring's and kqueue's timers count on too.
uint64_t ratio_clock_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

// RATIO_O_* -> open(2)'s: the access mode by [reads][writes], then a row per other flag.
static const int ACCESS[2][2] = {{O_RDONLY, O_WRONLY}, {O_RDONLY, O_RDWR}};
static const struct {
    uint32_t ratio;
    int native;
} OPEN_FLAGS[] = {{RATIO_O_APPEND, O_APPEND}, {RATIO_O_CREATE, O_CREAT}, {RATIO_O_TRUNCATE, O_TRUNC}, {RATIO_O_EXCL, O_CREAT | O_EXCL}};

int open_flags(uint64_t flags) {
    int native = O_CLOEXEC | ACCESS[(flags & RATIO_O_READ) != 0][(flags & (RATIO_O_WRITE | RATIO_O_APPEND)) != 0];
    for (size_t i = 0; i < sizeof OPEN_FLAGS / sizeof *OPEN_FLAGS; i++) native |= flags & OPEN_FLAGS[i].ratio ? OPEN_FLAGS[i].native : 0;
    return native;
}

int32_t file_op(uint32_t opcode, int fd, uint8_t *bytes, uint64_t flags, uint64_t offset) {
    struct stat st;
    int r = -1;
    errno = EINVAL;
    switch (opcode) {
    case RATIO_OPENAT: r = open((const char *)bytes, open_flags(flags), (mode_t)(offset & 07777)); break;
    case RATIO_FSYNC: r = flags & RATIO_FSYNC_DATA ? fdatasync(fd) : fsync(fd); break;
    case RATIO_STATX:
        r = fstat(fd, &st);
        if (r == 0) {
            memcpy(bytes, &(struct ratio_stat){(uint64_t)st.st_size}, sizeof(struct ratio_stat));
            r = sizeof(struct ratio_stat);
        }
        break;
    // A length past off_t's: -EINVAL, as io_uring's.
    case RATIO_FTRUNCATE: r = offset > INT64_MAX ? -1 : ftruncate(fd, (off_t)offset); break;
    }
    return r < 0 ? error_of(errno) : r;
}
