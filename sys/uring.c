// io_uring backend of the ratio driver ABI (driver.h), on raw syscalls. common.c keeps
// the handles, held data and push's checks; this file is the ring.

#define _GNU_SOURCE
// Linux has two backends behind one ABI: epoll.c picks one at the first open, and calls
// this file's hooks, its wait and its reap by these names (common.h's and driver.h's
// declarations of them included).
#define backend_open uring_open
#define backend_close uring_close
#define backend_notify uring_notify
#define backend_room uring_room
#define backend_queue uring_queue
#define ratio_driver_wait uring_wait
#define ratio_driver_wait_min uring_wait_min
#define ratio_driver_reap uring_reap
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

// ratio opcode -> io_uring opcode, its per-op flags, its ioprio flags, and whether
// op->offset is a file position; where its bytes go is common.c's OPCODES. Every other SQE
// field is 0 or the driver's own: axiom: no integer from the caller becomes an address,
// so `off` (ACCEPT's and SEND's addr2) passes only for READ, WRITE and FTRUNCATE (its length).
// A new opcode is one row here, one in common.c and one in driver.h.
static const struct {
    uint8_t op;
    uint32_t op_flags;
    uint16_t ioprio;
    int position;
} OPS[RATIO_OPCODES] = {
    [RATIO_NOP] = {IORING_OP_NOP, 0, 0, 0},
    [RATIO_READ] = {IORING_OP_READ, 0, 0, 1},
    [RATIO_WRITE] = {IORING_OP_WRITE, 0, 0, 1},
    [RATIO_ACCEPT] = {IORING_OP_ACCEPT, SOCK_CLOEXEC, IORING_ACCEPT_DONTWAIT, 0},
    [RATIO_CONNECT] = {IORING_OP_CONNECT, 0, 0, 0},
    [RATIO_RECV] = {IORING_OP_RECV, 0, 0, 0},
    [RATIO_SEND] = {IORING_OP_SEND, MSG_NOSIGNAL, 0, 0},
    [RATIO_CLOSE] = {IORING_OP_CLOSE, 0, 0, 0},
    [RATIO_TIMEOUT] = {IORING_OP_TIMEOUT, 0, 0, 0},
    [RATIO_CANCEL] = {IORING_OP_ASYNC_CANCEL, 0, 0, 0},
    // ACCEPT never waits; READABLE waits instead. ACCEPT's own wait is exclusive, and a
    // connection that lands while one is being cancelled wakes only that one (ISSUES.md, kernel 1).
    [RATIO_READABLE] = {IORING_OP_POLL_ADD, POLLIN, 0, 0},
    [RATIO_SENDTO] = {IORING_OP_SENDMSG, MSG_NOSIGNAL, 0, 0},
    [RATIO_RECVFROM] = {IORING_OP_RECVMSG, 0, 0, 0},
    // Two CQEs: the result (IORING_CQE_F_MORE if a notification follows), then the
    // notification (IORING_CQE_F_NOTIF) once the kernel is done with the buffer.
    [RATIO_SEND_ZC] = {IORING_OP_SEND_ZC, MSG_NOSIGNAL, 0, 0},
    // MSG_TRUNC: the result is the datagram's whole length, which reap cuts and flags. On a
    // TCP socket it would drop the bytes it counts (tcp(7)), so RECV_DGRAM is for datagrams.
    [RATIO_RECV_DGRAM] = {IORING_OP_RECV, MSG_TRUNC, 0, 0},
    // A msghdr with control messages: UDP_SEGMENT, IP_TOS, IP_PKTINFO out; UDP_GRO, the TOS and
    // the packet info back in.
    [RATIO_SENDMSG] = {IORING_OP_SENDMSG, MSG_NOSIGNAL, 0, 0},
    [RATIO_RECVMSG] = {IORING_OP_RECVMSG, 0, 0, 0},
    // Files (2.5): the kernel runs the blocking ones in its own workers. STATX of the fd itself:
    // an empty path, and the room as its buffer, which reap turns into a ratio_stat.
    [RATIO_OPENAT] = {IORING_OP_OPENAT, 0, 0, 0},
    [RATIO_FSYNC] = {IORING_OP_FSYNC, 0, 0, 0},
    [RATIO_STATX] = {IORING_OP_STATX, AT_EMPTY_PATH, 0, 0},
    [RATIO_FTRUNCATE] = {IORING_OP_FTRUNCATE, 0, 0, 1}, // 6.9
};
_Static_assert(sizeof(struct statx) <= STAT_ROOM, "STATX's room holds a statx");

// A datagram op's msghdr and iovec, in its head's `os`, where they stay while the kernel
// has the op: the kernel writes a RECVFROM's sender's length and its flags back into it.
struct msg {
    struct msghdr hdr;
    struct iovec iov;
};
_Static_assert(sizeof(struct msg) <= sizeof(((struct head *)0)->os), "a head holds the msghdr");

// Setup flags to try, best first. The first that the kernel takes wins;
// the last (none) works on any kernel with IORING_FEAT_SINGLE_MMAP.
static const uint32_t SETUP_FLAGS[] = {
    IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
    IORING_SETUP_SUBMIT_ALL,
    0,
};

// The io_uring features the driver takes where the kernel has them, each with its own fallback
// and none visible through the ABI. RATIO_URING_OFF, a comma-separated list of their names,
// turns any off, to measure it (docs/IO_URING.md has each one's numbers, and the features
// measured and left out). A new feature is a row here and a bit in `features`.
enum feature { MSG_RING, FEATURES };
static const char *const FEATURE_NAMES[FEATURES] = {
    // notify posts a CQE (IORING_REGISTER_SEND_MSG_RING, 6.13) instead of writing the eventfd,
    // whose READ the next wait then arms again: −27% CPU per cross-thread wake
    [MSG_RING] = "msg_ring",
};
#define HAS(d, f) ((d)->features & (1u << (f)))

// A MSG_RING notify's state: none posted; one posted and not yet reaped; and that, with a
// later notify skipped, which the reap owes a wake. notify moves it under `table_lock`, reap
// back to NONE; NEXT_WAKE is notify's move. Coalesced, so notifies can't pile CQEs up.
enum wake { WAKE_NONE, WAKE_POSTED, WAKE_OWED };
static const uint8_t NEXT_WAKE[] = {[WAKE_NONE] = WAKE_POSTED, [WAKE_POSTED] = WAKE_OWED, [WAKE_OWED] = WAKE_OWED};

const int ZC_COPIES = 0;

// The driver's own fds, in shared.fds: the ring and the notify eventfd.
enum { RING, EVENT };

struct ratio_driver {
    struct shared shared;
    uint32_t features; // 1 << enum feature, for each in use
    uint8_t wake;   // enum wake, atomic
    int rewake;     // the owner's: a skipped notify's wake is owed to the next wait
    // Whether the kernel has min_wait_usec (IORING_FEAT_MIN_TIMEOUT, 6.12): else wait_min ends
    // at the first completion, which its contract allows.
    int min_wait;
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

static int sys_enter(int fd, uint32_t submit, uint32_t min_complete, uint32_t flags, struct io_uring_getevents_arg *arg) {
    long n = syscall(__NR_io_uring_enter, fd, submit, min_complete, flags, arg, arg ? sizeof *arg : 0);
    return n < 0 ? -errno : (int)n;
}

#ifdef RATIO_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): 1 makes drivers opened after it act as on a
// kernel without min_wait_usec.
int ratio_test_no_min_wait = 0;
#define NO_MIN_WAIT() __atomic_load_n(&ratio_test_no_min_wait, __ATOMIC_RELAXED)
// And 1 makes the opcode probe at open find one missing, as on a kernel older than 6.10.
int ratio_test_probe_fails = 0;
#define PROBE_FAILS() __atomic_load_n(&ratio_test_probe_fails, __ATOMIC_RELAXED)
#else
#define NO_MIN_WAIT() 0
#define PROBE_FAILS() 0
#endif
// The features a driver of the calling thread's took (1 << enum feature each), or -EBADF.
#ifdef RATIO_TEST_HOOKS
int64_t ratio_test_uring_features(int64_t handle);
#endif
// Unmaps and closes what open made.
void backend_close(struct shared *shared) {
    struct ratio_driver *d = (struct ratio_driver *)shared;
    if (d->sqes && d->sqes != MAP_FAILED) munmap(d->sqes, d->sqes_size);
    if (d->ring && d->ring != MAP_FAILED) munmap(d->ring, d->ring_size);
    if (d->shared.fds[EVENT] >= 0) close(d->shared.fds[EVENT]);
    close(d->shared.fds[RING]);
    free(d);
}

struct shared *backend_open(uint32_t entries, int *err) {
    const char *off = getenv("RATIO_URING_OFF");
    uint32_t on = (1u << FEATURES) - 1;
    for (uint32_t f = 0; off && f < FEATURES; f++) {
        size_t n = strlen(FEATURE_NAMES[f]);
        for (const char *at = off; (at = strstr(at, FEATURE_NAMES[f])); at += n)
            if ((at == off || at[-1] == ',') && (at[n] == ',' || !at[n])) on &= ~(1u << f);
    }
    struct io_uring_params params;
    int fd = -RATIO_EINVAL;
    for (size_t i = 0; i < sizeof SETUP_FLAGS / sizeof *SETUP_FLAGS && fd == -RATIO_EINVAL; i++) {
        memset(&params, 0, sizeof params);
        params.flags = SETUP_FLAGS[i];
        // Two at least, so a CLOSE (two SQEs) fits; 0 stays 0, which the kernel refuses.
        fd = sys_setup(entries == 1 ? 2 : entries, &params);
    }
    if (fd < 0) {
        *err = fd;
        return NULL;
    }
    // Every opcode of OPS, and ACCEPT's IORING_ACCEPT_DONTWAIT, which came in 6.10 with
    // IORING_FEAT_RECVSEND_BUNDLE: a kernel short of any gives -ENOSYS, so Linux falls back to
    // epoll (CONTRACT.md §9) instead of failing those ops later.
    _Alignas(8) uint8_t probed[sizeof(struct io_uring_probe) + 256 * sizeof(struct io_uring_probe_op)] = {0};
    struct io_uring_probe *probe = (struct io_uring_probe *)probed;
    int has = !PROBE_FAILS() && syscall(__NR_io_uring_register, fd, IORING_REGISTER_PROBE, probe, 256) >= 0 && (params.features & IORING_FEAT_RECVSEND_BUNDLE);
    for (size_t k = 0; k < RATIO_OPCODES && has; k++) has = OPS[k].op <= probe->last_op && (probe->ops[OPS[k].op].flags & IO_URING_OP_SUPPORTED);
    if (!has || !(params.features & IORING_FEAT_SINGLE_MMAP)) {
        close(fd);
        *err = -RATIO_ENOSYS;
        return NULL;
    }
    struct ratio_driver *d = calloc(1, sizeof *d);
    if (!d) {
        close(fd);
        *err = -RATIO_ENOMEM;
        return NULL;
    }
    d->shared.fds[RING] = fd;
    d->features = on;
    d->min_wait = (params.features & IORING_FEAT_MIN_TIMEOUT) && !NO_MIN_WAIT();
    size_t sq_size = params.sq_off.array + params.sq_entries * sizeof(uint32_t);
    size_t cq_size = params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    d->ring_size = sq_size > cq_size ? sq_size : cq_size;
    d->sqes_size = params.sq_entries * sizeof(struct io_uring_sqe);
    d->ring = mmap(NULL, d->ring_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
    d->sqes = mmap(NULL, d->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    d->shared.fds[EVENT] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (d->ring == MAP_FAILED || d->sqes == MAP_FAILED || d->shared.fds[EVENT] < 0) {
        *err = -errno;
        backend_close(&d->shared);
        return NULL;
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
    return &d->shared;
}

#ifdef RATIO_TEST_HOOKS
int64_t ratio_test_uring_features(int64_t handle) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    return d ? (int64_t)d->features : -RATIO_EBADF;
}
#endif

int backend_notify(struct shared *shared) {
    struct ratio_driver *d = (struct ratio_driver *)shared;
    // MSG_RING: a CQE of user NOTIFY_USER and result 0, which the eventfd's READ never gives,
    // unless one is posted and not reaped yet. A kernel that refuses it gets the eventfd from
    // then on, whose READ every wait keeps armed.
    if (HAS(d, MSG_RING)) {
        uint8_t was = __atomic_load_n(&d->wake, __ATOMIC_ACQUIRE);
        while (!__atomic_compare_exchange_n(&d->wake, &was, NEXT_WAKE[was], 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
        if (was != WAKE_NONE) return 0;
        struct io_uring_sqe msg = {.opcode = IORING_OP_MSG_RING, .fd = d->shared.fds[RING], .addr = IORING_MSG_DATA, .off = NOTIFY_USER};
        if (syscall(__NR_io_uring_register, -1, IORING_REGISTER_SEND_MSG_RING, &msg, 1) >= 0) return 0;
        // No CQE was posted, so nothing reaps one: notifies under `table_lock` are the only movers.
        __atomic_store_n(&d->wake, WAKE_NONE, __ATOMIC_RELEASE);
        d->features &= ~(1u << MSG_RING);
    }
    uint64_t one = 1;
    // EAGAIN means the counter is already non-zero: a wake is pending anyway.
    return write(d->shared.fds[EVENT], &one, sizeof one) < 0 && errno != EAGAIN ? -errno : 0;
}

// How many SQEs are free.
static uint32_t free_sqes(struct ratio_driver *d) {
    return d->sq_entries - (d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE));
}

// Takes the next SQE, or NULL if the queue is full.
static struct io_uring_sqe *next_sqe(struct ratio_driver *d) {
    if (!free_sqes(d)) return NULL;
    struct io_uring_sqe *sqe = &d->sqes[d->sq_local_tail & d->sq_mask];
    memset(sqe, 0, sizeof *sqe);
    return sqe;
}

// A CLOSE takes two SQEs: the cancel that cuts its fd's ops off, then the close.
int backend_room(struct shared *d, const struct ratio_op *op) {
    return free_sqes((struct ratio_driver *)d) > (uint32_t)OPCODES[op->opcode].closes ? 0 : -RATIO_EBUSY;
}

void backend_queue(struct shared *shared, const struct ratio_op *op, struct held *held) {
    struct ratio_driver *d = (struct ratio_driver *)shared;
    struct io_uring_sqe *sqe = next_sqe(d);
    // A CLOSE first cancels every op of this ring on its fd's file, as kqueue and IOCP cut
    // them off (CONTRACT.md §10). Hard-linked, so the close runs after it whatever it finds
    // (-ENOENT: nothing; -EBADF: no such fd, and the close gives -EBADF too); reap drops its
    // completion. CUT_USER holds no data, so no held slot is touched.
    if (OPCODES[op->opcode].closes) {
        sqe->opcode = IORING_OP_ASYNC_CANCEL;
        sqe->flags = IOSQE_IO_HARDLINK;
        sqe->fd = op->fd;
        sqe->cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
        sqe->user_data = CUT_USER;
        d->sq_local_tail++;
        sqe = next_sqe(d);
    }
    sqe->opcode = OPS[op->opcode].op;
    sqe->rw_flags = (__kernel_rwf_t)OPS[op->opcode].op_flags;
    sqe->ioprio = OPS[op->opcode].ioprio;
    sqe->fd = op->fd;
    sqe->off = OPS[op->opcode].position ? op->offset : 0;
    sqe->user_data = held ? op->user | DATA_TAG : op->user;
    if (held) sqe->addr = (uint64_t)(uintptr_t)held->bytes;
    // The fd, for a SEND_ZC that reap may send again as a SEND.
    if (held) held->op = (uint32_t)op->fd;
    uint32_t len = held ? (uint32_t)held->len : 0, target = (uint32_t)op->addr;
    switch (OPCODES[op->opcode].data) {
    case NO_DATA:
        if (op->opcode == RATIO_FSYNC && (op->len & RATIO_FSYNC_DATA)) sqe->fsync_flags = IORING_FSYNC_DATASYNC;
        break;
    case IN_PATH:
        sqe->fd = AT_FDCWD;
        sqe->open_flags = (uint32_t)open_flags(op->len);
        sqe->len = (uint32_t)(op->offset & 07777);
        break;
    case OUT_STAT:
        sqe->addr = (uint64_t)(uintptr_t)"";
        sqe->len = STATX_SIZE;
        sqe->off = (uint64_t)(uintptr_t)held->bytes;
        break;
    case IN_LEN: case OUT_LEN: sqe->len = len; break;
    case IN_PEER: sqe->off = len; break;
    // The head's msghdr names its sockaddr and the payload after it.
    // SENDMSG's and RECVMSG's name their control messages too.
    case IN_MSG: case OUT_MSG: case IN_META: case OUT_META: {
        struct head *head = (struct head *)held->bytes;
        struct msg *m = (struct msg *)head->os;
        struct mhead *mh = held->msg == sizeof *mh ? (struct mhead *)held->bytes : NULL;
        m->iov = (struct iovec){held->bytes + held->msg, held->len};
        m->hdr = (struct msghdr){.msg_name = head->addr_len ? head->addr : NULL, .msg_namelen = (socklen_t)head->addr_len, .msg_iov = &m->iov, .msg_iovlen = 1,
                                 .msg_control = mh && mh->control_len ? mh->control : NULL, .msg_controllen = mh ? mh->control_len : 0};
        sqe->addr = (uint64_t)(uintptr_t)&m->hdr;
        sqe->len = 1;
        break;
    }
    case IN_TIME: sqe->len = 1; sqe->off = 0; break;
    // A target that holds data is known to the kernel by its tagged user.
    case KEY:
        sqe->addr = op->addr;
        if (target < shared->held_cap && shared->held[target].bytes && shared->held[target].user == op->addr) sqe->addr |= DATA_TAG;
        break;
    }
    d->sq_local_tail++;
}

// Hands the kernel everything it hasn't consumed, so ops left by an enter that failed go
// too, and waits for `min_complete` completions, or for one past `min_usec`, or for `max_ns`.
// Without the kernel's min_wait_usec, one completion ends it. With neither time, a plain enter.
static int submit(struct ratio_driver *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    uint32_t pending = d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE);
    __atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELEASE);
    if (min_usec && !d->min_wait && min_complete > 1) min_complete = 1;
    // The kernel applies max_ns only once min_usec has passed.
    if (max_ns >= 0 && min_usec > (uint64_t)max_ns / 1000) min_usec = (uint32_t)(max_ns / 1000);
    struct __kernel_timespec max = {max_ns / 1000000000, max_ns % 1000000000};
    struct io_uring_getevents_arg arg = {
        .min_wait_usec = d->min_wait ? min_usec : 0,
        .ts = max_ns >= 0 ? (uint64_t)(uintptr_t)&max : 0,
    };
    int ext = min_complete && (arg.min_wait_usec || arg.ts);
    // GETEVENTS also runs deferred task work, which posts completions.
    int n = sys_enter(d->shared.fds[RING], pending, min_complete, IORING_ENTER_GETEVENTS | (ext ? IORING_ENTER_EXT_ARG : 0), ext ? &arg : NULL);
    // The time bound passing is no error.
    return n == -ETIME ? 0 : n;
}

int ratio_driver_wait(int64_t handle, uint32_t min_complete) {
    return ratio_driver_wait_min(handle, min_complete, 0, -1);
}

int ratio_driver_wait_min(int64_t handle, uint32_t min_complete, uint32_t min_usec, int64_t max_ns) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    // A wait without the notify read armed can't be woken: a full queue goes in first
    // to make room for it.
    int first = !d->notify_armed && !next_sqe(d) ? submit(d, 0, 0, -1) : 0;
    if (first < 0) return first;
    struct io_uring_sqe *sqe = d->notify_armed ? NULL : next_sqe(d);
    // A queue the kernel didn't take leaves it unarmed until the next wait.
    if (sqe) {
        sqe->opcode = IORING_OP_READ;
        sqe->fd = d->shared.fds[EVENT];
        sqe->addr = (uint64_t)(uintptr_t)&d->notify_count;
        sqe->len = sizeof d->notify_count;
        sqe->off = (uint64_t)-1;
        sqe->user_data = NOTIFY_USER;
        d->sq_local_tail++;
        d->notify_armed = 1;
    }
    // A notify the last reap owed (WAKE_OWED) ends this wait at once.
    int rest = submit(d, d->rewake ? 0 : min_complete, min_usec, max_ns);
    d->rewake = 0;
    return rest < 0 ? rest : first + rest;
}

// Queues SEND_ZC `held` of `user` again as a plain SEND, making room by submitting if the
// queue is full. Whether it went: if not, its -ENOMEM is the completion.
static int resend(struct ratio_driver *d, uint64_t user, struct held *held) {
    if (!free_sqes(d)) submit(d, 0, 0, -1);
    struct io_uring_sqe *sqe = next_sqe(d);
    if (!sqe) return 0;
    sqe->opcode = IORING_OP_SEND;
    sqe->rw_flags = MSG_NOSIGNAL;
    sqe->fd = (int32_t)held->op;
    sqe->addr = (uint64_t)(uintptr_t)held->bytes;
    sqe->len = (uint32_t)held->len;
    sqe->user_data = user | DATA_TAG;
    d->sq_local_tail++;
    held->flags |= RATIO_MSG_COPIED;
    return 1;
}

int ratio_driver_reap(int64_t handle, struct ratio_done *out, size_t cap) {
    struct ratio_driver *d = (struct ratio_driver *)owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t head = *d->cq_head;
    uint32_t tail = __atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE);
    size_t n = 0;
    for (; head != tail && n < cap && n < INT32_MAX; head++) {
        struct io_uring_cqe *cqe = &d->cqes[head & d->cq_mask];
        // The eventfd's READ (8 bytes, or an error), or a MSG_RING notify (0).
        if (cqe->user_data == NOTIFY_USER && cqe->res != 0) {
            d->notify_armed = 0;
            continue;
        }
        if (cqe->user_data == NOTIFY_USER) {
            d->rewake |= __atomic_exchange_n(&d->wake, WAKE_NONE, __ATOMIC_ACQ_REL) == WAKE_OWED;
            continue;
        }
        if (cqe->user_data == CUT_USER) continue;
        uint64_t user = TAGGED(cqe->user_data) ? cqe->user_data & ~DATA_TAG : cqe->user_data;
        // A SEND_ZC's notification: the kernel let go of its buffer. No completion of its own;
        // the held slot is still the op's, since take refused it until now. It may come
        // before the CQE that announces it: the count goes below 0 until that one comes.
        if (TAGGED(cqe->user_data) && (cqe->flags & IORING_CQE_F_NOTIF)) {
            struct held *zc = held_of(&d->shared, user);
            if (zc && --zc->notifs == 0 && zc->phase == NOTIFYING) zc->phase = FREED;
            continue;
        }
        struct held *held = TAGGED(cqe->user_data) ? held_of(&d->shared, user) : NULL;
        int32_t result = cqe->res;
        uint32_t flags = 0;
        if (held && (cqe->flags & IORING_CQE_F_MORE)) held->notifs++;
        // A SEND_ZC that couldn't pin its pages (RLIMIT_MEMLOCK) goes again as a SEND from the
        // same bytes, once: its completion is that SEND's, flagged as copied.
        if (held && held->opcode == RATIO_SEND_ZC && result == -RATIO_ENOMEM && !(held->flags & RATIO_MSG_COPIED) && resend(d, user, held)) continue;
        if (held && held->opcode == RATIO_SEND_ZC) flags = held->flags & RATIO_MSG_COPIED;
        // A RECVFROM's or RECVMSG's sender and truncation, and a RECVMSG's control messages, from
        // the msghdr the kernel wrote back.
        if (held && (held->opcode == RATIO_RECVFROM || held->opcode == RATIO_RECVMSG)) {
            struct head *h = (struct head *)held->bytes;
            struct msg *m = (struct msg *)h->os;
            h->addr_len = (int32_t)m->hdr.msg_namelen;
            flags = m->hdr.msg_flags & MSG_TRUNC ? RATIO_MSG_TRUNC : 0;
            if (held->opcode == RATIO_RECVMSG) ((struct mhead *)held->bytes)->control_len = (uint32_t)m->hdr.msg_controllen;
        }
        // MSG_TRUNC made a RECV_DGRAM's result the datagram's whole length: cut to the buffer,
        // and flagged.
        if (held && held->opcode == RATIO_RECV_DGRAM && result > (int64_t)held->len) {
            flags = RATIO_MSG_TRUNC;
            result = (int32_t)held->len;
        }
        // A STATX's statx, as the ratio_stat that take copies out.
        if (held && held->opcode == RATIO_STATX && result >= 0) {
            struct statx sx;
            memcpy(&sx, held->bytes, sizeof sx);
            memcpy(held->bytes, &(struct ratio_stat){sx.stx_size}, sizeof(struct ratio_stat));
            result = sizeof(struct ratio_stat);
        }
        if (held) reaped(&d->shared, user, result, flags);
        if (held && held->notifs > 0) held->phase = NOTIFYING;
        out[n++] = (struct ratio_done){.user = user, .result = result, .flags = cqe->flags};
    }
    __atomic_store_n(d->cq_head, head, __ATOMIC_RELEASE);
    return (int)n;
}
