// The kernel's side of one io_uring for the GenMC harnesses that run the real uring.c and
// common.c (ring.c, wake.c): fakes of its syscalls over a ring in memory. The harness defines
// ENTRIES and CQES, and ENTERED(min_complete), what an enter that may block must find, first.
// A MSG_RING notify (IORING_REGISTER_SEND_MSG_RING) posts its CQE at once, from the notifier's
// thread, by the CQ's protocol: into a slot cq_head freed (acquire), published by a release
// store of cq_tail. Only that thread or a harness's kernel thread posts, never both.
#define _GNU_SOURCE
#include "harness.h"

// glibc's pthread types clash with GenMC's pthread.h, already in: skip them.
#define _BITS_PTHREADTYPES_COMMON_H 1
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <stddef.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static struct {
    uint32_t sq_head, sq_tail, sq_mask, sq_array[ENTRIES];
    uint32_t cq_head, cq_tail, cq_mask;
    struct io_uring_cqe cqes[CQES];
} ring;
static struct io_uring_sqe sqes[ENTRIES];

// The setup, mmap and probe syscalls: a ring the kernel thread serves, with every opcode.
static long fake___NR_io_uring_setup(uint32_t entries, struct io_uring_params *p) {
    assert(entries == ENTRIES);
    p->sq_entries = ENTRIES;
    p->cq_entries = CQES;
    p->features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_RECVSEND_BUNDLE;
    p->sq_off.head = offsetof(__typeof__(ring), sq_head);
    p->sq_off.tail = offsetof(__typeof__(ring), sq_tail);
    p->sq_off.ring_mask = offsetof(__typeof__(ring), sq_mask);
    p->sq_off.array = offsetof(__typeof__(ring), sq_array);
    p->cq_off.head = offsetof(__typeof__(ring), cq_head);
    p->cq_off.tail = offsetof(__typeof__(ring), cq_tail);
    p->cq_off.ring_mask = offsetof(__typeof__(ring), cq_mask);
    p->cq_off.cqes = offsetof(__typeof__(ring), cqes);
    ring.sq_mask = ENTRIES - 1;
    ring.cq_mask = CQES - 1;
    return 20;
}

static long fake___NR_io_uring_register(int fd, unsigned op, void *arg, unsigned n) {
    (void)fd, (void)n;
    if (op == IORING_REGISTER_SEND_MSG_RING) {
        const struct io_uring_sqe *msg = arg;
        uint32_t tail = __atomic_load_n(&ring.cq_tail, __ATOMIC_RELAXED);
        // The CQ has room: notifies coalesce, so they never fill it (the kernel would queue past it).
        assert(tail - __atomic_load_n(&ring.cq_head, __ATOMIC_ACQUIRE) < CQES);
        ring.cqes[tail & (CQES - 1)] = (struct io_uring_cqe){.user_data = msg->off, .res = (int32_t)msg->len};
        __atomic_store_n(&ring.cq_tail, tail + 1, __ATOMIC_RELEASE);
        return 0;
    }
    assert(op == IORING_REGISTER_PROBE);
    struct io_uring_probe *probe = arg;
    probe->last_op = 255;
    for (int k = 0; k < 256; k++) probe->ops[k].flags = IO_URING_OP_SUPPORTED;
    return 0;
}

// Enter hands nothing over itself: a kernel thread takes what the tail publishes.
static long fake___NR_io_uring_enter(int fd, uint32_t submit, uint32_t min, uint32_t flags, void *arg, size_t size) {
    (void)fd, (void)submit, (void)flags, (void)arg, (void)size;
    ENTERED(min);
    return 0;
}

static void *fake_mmap(void *at, size_t len, int prot, int flags, int fd, off_t offset) {
    (void)at, (void)len, (void)prot, (void)flags, (void)fd;
    return offset == IORING_OFF_SQES ? (void *)sqes : (void *)&ring;
}

#define syscall(n, ...) fake_##n(__VA_ARGS__)
#define mmap fake_mmap
#define munmap(p, n) 0
#define eventfd(n, flags) 21
#define close(fd) 0
// RATIO_URING_OFF unset: every feature the fakes allow.
#define getenv(name) NULL
// GenMC's libc has no calloc: uring.c's one is its driver, zeroed field by field.
static void *new_driver(void);
#define calloc(n, size) new_driver()

// driver.h came in (harness.h) before uring.c renames its wait: declare the renamed one.
int uring_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);
#include "uring.c"
#include "common.c"

static void *new_driver(void) {
    struct ratio_driver *d = malloc(sizeof *d);
    *d = (struct ratio_driver){0};
    return d;
}

