// Counts a server's syscalls, for PROFILE.md: an LD_PRELOAD library that wraps glibc's
// syscall (so io_uring_enter, with the SQEs it submits and whether it waits), read, write,
// send and recv, and epoll_wait and epoll_ctl (for the epoll servers: tokio, the C epoll echo). The counters live in the file named by $SHIM_OUT, so they can be read while
// the server runs, before and after a load: N little-endian u64s, in the enum's order.
//
//   cc -O2 -shared -fPIC -o syscount.so bench/syscount.c -ldl
//   SHIM_OUT=/tmp/counts LD_PRELOAD=$PWD/syscount.so taskset -c 2 ./ratio_echo 7100 &
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdlib.h>
enum { ENTER, ENTER_SUBMIT, ENTER_WAIT, SUBMITTED, WRITE, READ, SEND, RECV, OTHER_SYSCALL, WRITEV, EPOLL_WAIT, EPOLL_CTL, N };
static volatile uint64_t *c;
__attribute__((constructor)) static void init(void) {
    const char *p = getenv("SHIM_OUT");
    if (!p) return;
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ftruncate(fd, 4096);
    c = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
}
#define INC(i) do { if (c) __atomic_add_fetch(&c[i], 1, __ATOMIC_RELAXED); } while (0)
long syscall(long n, ...) {
    va_list ap; va_start(ap, n);
    long a[6]; for (int i = 0; i < 6; i++) a[i] = va_arg(ap, long);
    va_end(ap);
    if (n == __NR_io_uring_enter) {
        INC(ENTER);
        if (a[1]) { INC(ENTER_SUBMIT); if (c) __atomic_add_fetch(&c[SUBMITTED], a[1], __ATOMIC_RELAXED); }
        if (a[2]) INC(ENTER_WAIT);
    } else INC(OTHER_SYSCALL);
    static long (*real)(long, ...);
    if (!real) real = dlsym(RTLD_NEXT, "syscall");
    return real(n, a[0], a[1], a[2], a[3], a[4], a[5]);
}
#define WRAP(ret, name, idx, args, call, ...) ret name args { INC(idx); static ret (*r)(__VA_ARGS__); if (!r) r = dlsym(RTLD_NEXT, #name); return r call; }
WRAP(ssize_t, write, WRITE, (int fd, const void *b, size_t n), (fd, b, n), int, const void *, size_t)
WRAP(ssize_t, read, READ, (int fd, void *b, size_t n), (fd, b, n), int, void *, size_t)
WRAP(ssize_t, send, SEND, (int fd, const void *b, size_t n, int f), (fd, b, n, f), int, const void *, size_t, int)
WRAP(ssize_t, recv, RECV, (int fd, void *b, size_t n, int f), (fd, b, n, f), int, void *, size_t, int)
WRAP(int, epoll_wait, EPOLL_WAIT, (int fd, struct epoll_event *e, int n, int t), (fd, e, n, t), int, struct epoll_event *, int, int)
WRAP(int, epoll_ctl, EPOLL_CTL, (int fd, int op, int f, struct epoll_event *e), (fd, op, f, e), int, int, int, struct epoll_event *)
WRAP(ssize_t, writev, WRITEV, (int fd, const struct iovec *v, int n), (fd, v, n), int, const struct iovec *, int)
