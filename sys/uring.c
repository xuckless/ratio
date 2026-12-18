// io_uring backend of the ratio driver ABI (driver.h), on raw syscalls.

#define _GNU_SOURCE
#include "driver.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

// The user value of the driver's own read on its eventfd. reap never returns it.
#define NOTIFY_USER UINT64_MAX

// ratio opcode -> io_uring opcode, its per-op flags, and its ioprio flags. Every
// other field passes through, so a new opcode is one row here and one in driver.h.
static const struct {
    uint8_t op;
    uint32_t op_flags;
    uint16_t ioprio;
} OP_TABLE[RATIO_OPCODES] = {
    [RATIO_NOP] = {IORING_OP_NOP, 0, 0},
    [RATIO_READ] = {IORING_OP_READ, 0, 0},
    [RATIO_WRITE] = {IORING_OP_WRITE, 0, 0},
    [RATIO_ACCEPT] = {IORING_OP_ACCEPT, SOCK_CLOEXEC, IORING_ACCEPT_DONTWAIT},
    [RATIO_CONNECT] = {IORING_OP_CONNECT, 0, 0},
    [RATIO_RECV] = {IORING_OP_RECV, 0, 0},
    [RATIO_SEND] = {IORING_OP_SEND, MSG_NOSIGNAL, 0},
    [RATIO_CLOSE] = {IORING_OP_CLOSE, 0, 0},
    [RATIO_TIMEOUT] = {IORING_OP_TIMEOUT, 0, 0},
    [RATIO_CANCEL] = {IORING_OP_ASYNC_CANCEL, 0, 0},
    // ACCEPT never waits; READABLE waits instead. ACCEPT's own wait is exclusive, and a
    // connection that lands while one is being cancelled wakes only that one (ISSUES.md, kernel 1).
    [RATIO_READABLE] = {IORING_OP_POLL_ADD, POLLIN, 0},
};

// Setup flags to try, best first. The first that the kernel takes wins;
// the last (none) works on any kernel with IORING_FEAT_SINGLE_MMAP.
static const uint32_t SETUP_FLAGS[] = {
    IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
    IORING_SETUP_SUBMIT_ALL,
    0,
};

struct ratio_driver {
    int ring_fd;
    int event_fd;
    // Whether a read on event_fd is in flight; re-armed by wait after reap sees it.
    int notify_armed;
    uint64_t notify_count;

    void *ring;
    size_t ring_size;
    struct io_uring_sqe *sqes;
    size_t sqes_size;

    uint32_t sq_entries;
    uint32_t sq_mask;
    uint32_t *sq_head;
    uint32_t *sq_tail;
    // Our tail; published to *sq_tail by wait. Ahead of it are pushed, unsubmitted ops.
    uint32_t sq_local_tail;

    uint32_t cq_mask;
    uint32_t *cq_head;
    uint32_t *cq_tail;
    struct io_uring_cqe *cqes;
};

static int sys_setup(uint32_t entries, struct io_uring_params *params) {
    long fd = syscall(__NR_io_uring_setup, entries, params);
    return fd < 0 ? -errno : (int)fd;
}

static int sys_enter(int fd, uint32_t submit, uint32_t min_complete, uint32_t flags) {
    long n = syscall(__NR_io_uring_enter, fd, submit, min_complete, flags, NULL, 0);
    return n < 0 ? -errno : (int)n;
}

int ratio_driver_open(struct ratio_driver **out, uint32_t entries) {
    struct io_uring_params params;
    int fd = -EINVAL;
    for (size_t i = 0; i < sizeof SETUP_FLAGS / sizeof *SETUP_FLAGS && fd == -EINVAL; i++) {
        memset(&params, 0, sizeof params);
        params.flags = SETUP_FLAGS[i];
        fd = sys_setup(entries, &params);
    }
    if (fd < 0) return fd;
    if (!(params.features & IORING_FEAT_SINGLE_MMAP)) {
        close(fd);
        return -ENOSYS;
    }

    struct ratio_driver *d = calloc(1, sizeof *d);
    if (!d) {
        close(fd);
        return -ENOMEM;
    }
    d->ring_fd = fd;
    size_t sq_size = params.sq_off.array + params.sq_entries * sizeof(uint32_t);
    size_t cq_size = params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    d->ring_size = sq_size > cq_size ? sq_size : cq_size;
    d->sqes_size = params.sq_entries * sizeof(struct io_uring_sqe);
    d->ring = mmap(NULL, d->ring_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
    d->sqes = mmap(NULL, d->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    d->event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (d->ring == MAP_FAILED || d->sqes == MAP_FAILED || d->event_fd < 0) {
        int err = -errno;
        ratio_driver_close(d);
        return err;
    }

    char *ring = d->ring;
    d->sq_entries = params.sq_entries;
    d->sq_mask = *(uint32_t *)(ring + params.sq_off.ring_mask);
    d->sq_head = (uint32_t *)(ring + params.sq_off.head);
    d->sq_tail = (uint32_t *)(ring + params.sq_off.tail);
    d->sq_local_tail = *d->sq_tail;
    // Slot i of the SQ array always names SQE i, so pushing only moves the tail.
    uint32_t *array = (uint32_t *)(ring + params.sq_off.array);
    for (uint32_t i = 0; i < params.sq_entries; i++) array[i] = i;

    d->cq_mask = *(uint32_t *)(ring + params.cq_off.ring_mask);
    d->cq_head = (uint32_t *)(ring + params.cq_off.head);
    d->cq_tail = (uint32_t *)(ring + params.cq_off.tail);
    d->cqes = (struct io_uring_cqe *)(ring + params.cq_off.cqes);
    *out = d;
    return 0;
}

void ratio_driver_close(struct ratio_driver *d) {
    // Closing the ring fd cancels everything in flight.
    if (d->sqes && d->sqes != MAP_FAILED) munmap(d->sqes, d->sqes_size);
    if (d->ring && d->ring != MAP_FAILED) munmap(d->ring, d->ring_size);
    if (d->event_fd >= 0) close(d->event_fd);
    close(d->ring_fd);
    free(d);
}

int ratio_driver_push(struct ratio_driver *d, const struct ratio_op *op) {
    if (op->opcode >= RATIO_OPCODES) return -EINVAL;
    uint32_t head = __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE);
    if (d->sq_local_tail - head >= d->sq_entries) return -EBUSY;

    struct io_uring_sqe *sqe = &d->sqes[d->sq_local_tail & d->sq_mask];
    memset(sqe, 0, sizeof *sqe);
    sqe->opcode = OP_TABLE[op->opcode].op;
    sqe->rw_flags = (__kernel_rwf_t)OP_TABLE[op->opcode].op_flags;
    sqe->ioprio = OP_TABLE[op->opcode].ioprio;
    sqe->fd = op->fd;
    sqe->addr = op->addr;
    sqe->len = (uint32_t)op->len;
    sqe->off = op->offset;
    sqe->user_data = op->user;
    d->sq_local_tail++;
    return 0;
}

int ratio_driver_wait(struct ratio_driver *d, uint32_t min_complete) {
    if (!d->notify_armed) {
        struct ratio_op arm = {
            .user = NOTIFY_USER,
            .addr = (uint64_t)(uintptr_t)&d->notify_count,
            .len = sizeof d->notify_count,
            .offset = (uint64_t)-1,
            .fd = d->event_fd,
            .opcode = RATIO_READ,
        };
        // A full queue just leaves it unarmed until the next wait.
        d->notify_armed = ratio_driver_push(d, &arm) == 0;
    }
    uint32_t pending = d->sq_local_tail - *d->sq_tail;
    __atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELEASE);
    // GETEVENTS also runs deferred task work, which posts completions.
    return sys_enter(d->ring_fd, pending, min_complete, IORING_ENTER_GETEVENTS);
}

uint32_t ratio_driver_reap(struct ratio_driver *d, struct ratio_done *out, uint32_t cap) {
    uint32_t head = *d->cq_head;
    uint32_t tail = __atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE);
    uint32_t n = 0;
    for (; head != tail && n < cap; head++) {
        struct io_uring_cqe *cqe = &d->cqes[head & d->cq_mask];
        if (cqe->user_data == NOTIFY_USER) {
            d->notify_armed = 0;
            continue;
        }
        out[n++] = (struct ratio_done){.user = cqe->user_data, .result = cqe->res, .flags = cqe->flags};
    }
    __atomic_store_n(d->cq_head, head, __ATOMIC_RELEASE);
    return n;
}

int ratio_driver_notify(struct ratio_driver *d) {
    uint64_t one = 1;
    // EAGAIN means the counter is already non-zero: a wake is pending anyway.
    return write(d->event_fd, &one, sizeof one) < 0 && errno != EAGAIN ? -errno : 0;
}

uint32_t ratio_sockaddr_v4(uint8_t *out, uint32_t ip, uint16_t port) {
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip)};
    memcpy(out, &addr, sizeof addr);
    return sizeof addr;
}

int ratio_tcp_socket(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    return fd < 0 ? -errno : fd;
}

int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog) {
    int fd = ratio_tcp_socket();
    if (fd < 0) return fd;
    int on = 1;
    struct sockaddr_in addr;
    ratio_sockaddr_v4((uint8_t *)&addr, ip, port);
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 || listen(fd, backlog) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    return fd;
}

int ratio_local_port(int32_t fd) {
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    return getsockname(fd, (struct sockaddr *)&addr, &len) < 0 ? -errno : ntohs(addr.sin_port);
}
