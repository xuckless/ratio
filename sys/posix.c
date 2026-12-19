// What the POSIX backends (uring.c, kqueue.c) share beyond common.c: native errors as
// RATIO_E*, ratio_close and the clock. The socket helpers are socket.c's.

#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <time.h>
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
