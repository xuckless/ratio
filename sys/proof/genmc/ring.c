// Target 3: io_uring's ring indices (uring.c: free_sqes, next_sqe, submit, reap), the real
// uring.c and common.c over a kernel thread that plays the other side of the rings: it takes
// each SQE once the tail store that published it is visible (acquire), lets go of its slot
// with a release store of sq_head, and posts each completion into a CQE slot only once the
// driver's release store of cq_head freed it, then publishes it with a release store of
// cq_tail. Two SQEs and one CQE (the kernel's CQ is never smaller than its SQ; the protocol
// is the same), so both rings wrap while ops are in flight.
//
// The kernel runs beside the owner here, as with SQPOLL, not only inside io_uring_enter: the
// weakest the driver may assume. Checked under RC11: no SQE or CQE byte races, so the driver
// never fills an SQE the kernel may still read and never reads a CQE before its tail; the
// kernel reads each op as pushed, once, in order; and the owner reaps each completion once,
// with the kernel's result.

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

#define ENTRIES 2
#define CQES 1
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

static long fake___NR_io_uring_register(int fd, unsigned op, struct io_uring_probe *probe, unsigned n) {
    (void)fd, (void)n;
    assert(op == IORING_REGISTER_PROBE);
    probe->last_op = 255;
    for (int k = 0; k < 256; k++) probe->ops[k].flags = IO_URING_OP_SUPPORTED;
    return 0;
}

// Enter hands nothing over itself: the kernel thread takes what the tail publishes.
static long fake___NR_io_uring_enter(int fd, uint32_t submit, uint32_t min, uint32_t flags, void *arg, size_t size) {
    (void)fd, (void)submit, (void)min, (void)flags, (void)arg, (void)size;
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

#define OPS 3

static void *kernel(void *arg) {
    (void)arg;
    uint32_t head = 0, tail = 0;
    int seen[OPS + 1] = {0};
    // Each op once, and the notify read the first wait arms, which it holds.
    for (int k = 0; k < OPS + 1; k++) {
        while (__atomic_load_n(&ring.sq_tail, __ATOMIC_ACQUIRE) == head) {}
        struct io_uring_sqe *sqe = &sqes[ring.sq_array[head & (ENTRIES - 1)]];
        uint64_t user = sqe->user_data;
        uint8_t opcode = sqe->opcode;
        __atomic_store_n(&ring.sq_head, ++head, __ATOMIC_RELEASE);
        if (user == NOTIFY_USER) {
            assert(opcode == IORING_OP_READ && !seen[0]++);
            continue;
        }
        assert(opcode == IORING_OP_NOP && user >= 1 && user <= OPS && !seen[user]++);
        while (tail - __atomic_load_n(&ring.cq_head, __ATOMIC_ACQUIRE) == CQES) {}
        ring.cqes[tail & (CQES - 1)] = (struct io_uring_cqe){.user_data = user, .res = (int32_t)user * 10};
        __atomic_store_n(&ring.cq_tail, ++tail, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int64_t h;
static int taken[OPS + 1];

// Reaps until `want` completions in all, trying at most OPS times; an execution where the kernel
// is slower than that is dropped (GenMC's assume), not failed.
static void reap_to(int want) {
    int got = 0;
    for (int k = 1; k <= OPS; k++) got += taken[k];
    for (int tries = 0; tries < OPS && got < want; tries++) {
        struct ratio_done done[OPS];
        int n = ratio_driver_reap(h, done, OPS);
        assert(n >= 0);
        for (int i = 0; i < n; i++) {
            assert(done[i].user >= 1 && done[i].user <= OPS && !taken[done[i].user]++);
            assert(done[i].result == (int32_t)done[i].user * 10);
        }
        got += n;
    }
    __VERIFIER_assume(got == want);
}

static void push_nop(uint64_t user) {
    struct ratio_op nop = {.opcode = RATIO_NOP, .fd = -1, .user = user};
    __VERIFIER_assume(ratio_driver_push(h, &nop, NULL, 0) == 0);
}

int main(void) {
    h = ratio_driver_open(ENTRIES);
    assert(h >= 0);
    pthread_t thread;
    pthread_create(&thread, NULL, kernel, NULL);
    push_nop(1);
    push_nop(2);
    assert(ratio_driver_wait(h, 0) >= 0);
    reap_to(2);
    // The third reuses the first's SQE, and its CQE goes where the first's was.
    push_nop(3);
    assert(ratio_driver_wait(h, 0) >= 0);
    reap_to(3);
    pthread_join(thread, NULL);
    assert(ratio_driver_close(h) == 0);
    return 0;
}
