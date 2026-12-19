// io_uring backend of the ratio driver ABI (driver.h), on raw syscalls.
//
// driver.h's promises are axioms of Rattle's proofs. The checks that keep
// them true at any arguments are marked "axiom:".

#define _GNU_SOURCE
#include "driver.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

// The contract's errors are Linux's own numbers, so kernel results pass through as they are.
#define SAME_AS_LINUX(name, value) _Static_assert(RATIO_##name == name, "RATIO_" #name " is Linux's " #name);
RATIO_ERRORS(SAME_AS_LINUX)
#undef SAME_AS_LINUX

// The user value of the driver's own read on its eventfd. reap never returns it, and
// push refuses it.
#define NOTIFY_USER UINT64_MAX
// An op with data goes to the kernel with this bit set in its user value, so its own
// completion is told apart from another op's that has the same user: only that one
// lets take free the bytes. Users whose low 32 bits are a tagged slot are refused.
// Nor may an op with data have user 0, which callers give ops whose completion nobody
// waits for (ratio's UNWATCHED): it would hold slot 0, and refuse every keyed op there.
#define DATA_TAG (UINT64_C(1) << 31)
#define TAGGED(user) (((user) & DATA_TAG) && ((uint32_t)(user) & ~(uint32_t)DATA_TAG) < RATIO_MAX_HELD)

// Where an op's bytes go, by opcode.
enum data {
    NO_DATA,   // addr and len are 0
    IN_LEN,    // input bytes; addr = copy, len = their count
    IN_OFF,    // input bytes; addr = copy, off = their count (CONNECT's sockaddr length)
    IN_TIME,   // 16 input bytes; addr = copy, len = 1 (TIMEOUT's count of timespecs)
    OUT_LEN,   // output; addr = buffer of op->len bytes, len = op->len
    KEY,       // addr = op->addr, a user value (CANCEL's target)
};

// ratio opcode -> io_uring opcode, its per-op flags, its ioprio flags, where its
// bytes go, whether op->offset is a file position, and whether the op closes op->fd. Every other SQE field is
// 0 or the driver's own: axiom: no integer from the caller becomes an address,
// so `off` (ACCEPT's and SEND's addr2) passes only for READ and WRITE.
// A new opcode is one row here and one in driver.h.
static const struct {
    uint8_t op;
    uint32_t op_flags;
    uint16_t ioprio;
    enum data data;
    int position;
    int closes;
} OPS[RATIO_OPCODES] = {
    [RATIO_NOP] = {IORING_OP_NOP, 0, 0, NO_DATA, 0, 0},
    [RATIO_READ] = {IORING_OP_READ, 0, 0, OUT_LEN, 1, 0},
    [RATIO_WRITE] = {IORING_OP_WRITE, 0, 0, IN_LEN, 1, 0},
    [RATIO_ACCEPT] = {IORING_OP_ACCEPT, SOCK_CLOEXEC, IORING_ACCEPT_DONTWAIT, NO_DATA, 0, 0},
    [RATIO_CONNECT] = {IORING_OP_CONNECT, 0, 0, IN_OFF, 0, 0},
    [RATIO_RECV] = {IORING_OP_RECV, 0, 0, OUT_LEN, 0, 0},
    [RATIO_SEND] = {IORING_OP_SEND, MSG_NOSIGNAL, 0, IN_LEN, 0, 0},
    [RATIO_CLOSE] = {IORING_OP_CLOSE, 0, 0, NO_DATA, 0, 1},
    [RATIO_TIMEOUT] = {IORING_OP_TIMEOUT, 0, 0, IN_TIME, 0, 0},
    [RATIO_CANCEL] = {IORING_OP_ASYNC_CANCEL, 0, 0, KEY, 0, 0},
    // ACCEPT never waits; READABLE waits instead. ACCEPT's own wait is exclusive, and a
    // connection that lands while one is being cancelled wakes only that one (ISSUES.md, kernel 1).
    [RATIO_READABLE] = {IORING_OP_POLL_ADD, POLLIN, 0, NO_DATA, 0, 0},
};

// Setup flags to try, best first. The first that the kernel takes wins;
// the last (none) works on any kernel with IORING_FEAT_SINGLE_MMAP.
static const uint32_t SETUP_FLAGS[] = {
    IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
    IORING_SETUP_SUBMIT_ALL,
    0,
};

// Op buffers come in size classes: class k holds 2^(MIN_SHIFT + k) bytes, up to
// RATIO_MAX_DATA. take keeps up to SPARE_BYTES of them per driver for push to reuse,
// which saves a malloc and a free per op. Only ops already reaped give theirs back.
#define MIN_SHIFT 6
#define CLASSES 21
#define SPARE_BYTES (4u << 20)
_Static_assert((size_t)1 << (MIN_SHIFT + CLASSES - 1) == RATIO_MAX_DATA, "the last class fits the largest op");

// The class whose buffers fit `len` bytes.
static unsigned class_of(size_t len) {
    return len <= (1u << MIN_SHIFT) ? 0 : 64 - __builtin_clzll(len - 1) - MIN_SHIFT;
}

// The bytes of one op with data, until take frees them. Indexed by the low
// 32 bits of the op's user value.
struct held {
    uint64_t user;
    uint8_t *bytes; // NULL: the slot is free
    size_t len;
    int output;     // take copies bytes out
    int reaped;     // axiom: take frees only after the kernel is done
    int32_t result; // the op's result, once reaped: an output op's count of arrived bytes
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

    struct held *held;
    size_t held_cap;

    // Freed buffers by size class, linked through their first bytes, for push to reuse.
    void *spare[CLASSES];
    size_t spare_bytes;
};

// Handles: generation << 32 | slot. A slot's fields change only under `table_lock`,
// and `owner` is written last on open and first on close, so a thread that reads its
// own id there may use the driver without the lock: only it can close it.
#define DRIVERS 1024
static struct {
    struct ratio_driver *driver;
    uint32_t generation;
    uint64_t owner; // the owner thread's id; 0: none
} table[DRIVERS];
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;

// The fds of every live driver, one bit per fd number, set and cleared under `table_lock`
// together with the fds' opening and closing, so a check under the lock is never stale.
// The kernel's default fd ceiling (nr_open); open refuses a driver whose fds land above.
#define DRIVER_FDS (1u << 20)
static uint64_t driver_fds[DRIVER_FDS / 64];

// Under `table_lock`: whether `fd` belongs to a live driver.
static int any_driver_fd(int fd) {
    return fd >= 0 && (unsigned)fd < DRIVER_FDS && (driver_fds[fd / 64] >> (fd % 64) & 1);
}

// Under `table_lock`: flips the bits of a driver's fds, as it opens or closes.
static void flip_driver_fds(const struct ratio_driver *d) {
    driver_fds[d->ring_fd / 64] ^= UINT64_C(1) << (d->ring_fd % 64);
    driver_fds[d->event_fd / 64] ^= UINT64_C(1) << (d->event_fd % 64);
}

// Thread ids: 1, 2, ... from a process-wide counter, each given once, so a thread that
// starts after another exits never inherits its drivers. 64 bits never wrap.
static uint64_t last_thread_id;
static _Thread_local uint64_t thread_id;

// The calling thread's id, given on its first call.
static uint64_t self(void) {
    if (!thread_id) thread_id = __atomic_add_fetch(&last_thread_id, 1, __ATOMIC_RELAXED);
    return thread_id;
}

// axiom: a driver for this handle owned by the calling thread, or NULL.
static struct ratio_driver *owned(int64_t handle) {
    if (handle < 0) return NULL;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle >> 32);
    if (slot >= DRIVERS) return NULL;
    if (__atomic_load_n(&table[slot].owner, __ATOMIC_ACQUIRE) != self()) return NULL;
    if (table[slot].generation != generation) return NULL;
    return table[slot].driver;
}

// Whether `fd` is one the driver needs: an op or close on it would break wait or notify,
// or let notify write into whatever socket reuses the number.
static int driver_fd(const struct ratio_driver *d, int fd) {
    return fd == d->ring_fd || fd == d->event_fd;
}

static int sys_setup(uint32_t entries, struct io_uring_params *params) {
    long fd = syscall(__NR_io_uring_setup, entries, params);
    return fd < 0 ? -errno : (int)fd;
}

static int sys_enter(int fd, uint32_t submit, uint32_t min_complete, uint32_t flags) {
    long n = syscall(__NR_io_uring_enter, fd, submit, min_complete, flags, NULL, 0);
    return n < 0 ? -errno : (int)n;
}

// Unmaps and closes what open made, and frees the spare buffers. Held buffers leak,
// though their list doesn't: the kernel may still use them after the ring is closed.
static void destroy(struct ratio_driver *d) {
    for (unsigned k = 0; k < CLASSES; k++) {
        while (d->spare[k]) {
            void *next = *(void **)d->spare[k];
            free(d->spare[k]);
            d->spare[k] = next;
        }
    }
    free(d->held);
    if (d->sqes && d->sqes != MAP_FAILED) munmap(d->sqes, d->sqes_size);
    if (d->ring && d->ring != MAP_FAILED) munmap(d->ring, d->ring_size);
    if (d->event_fd >= 0) close(d->event_fd);
    close(d->ring_fd);
    free(d);
}

static struct ratio_driver *create(uint32_t entries, int *err) {
    struct io_uring_params params;
    int fd = -RATIO_EINVAL;
    for (size_t i = 0; i < sizeof SETUP_FLAGS / sizeof *SETUP_FLAGS && fd == -RATIO_EINVAL; i++) {
        memset(&params, 0, sizeof params);
        params.flags = SETUP_FLAGS[i];
        fd = sys_setup(entries, &params);
    }
    if (fd < 0) {
        *err = fd;
        return NULL;
    }
    if (!(params.features & IORING_FEAT_SINGLE_MMAP)) {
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
    d->ring_fd = fd;
    size_t sq_size = params.sq_off.array + params.sq_entries * sizeof(uint32_t);
    size_t cq_size = params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    d->ring_size = sq_size > cq_size ? sq_size : cq_size;
    d->sqes_size = params.sq_entries * sizeof(struct io_uring_sqe);
    d->ring = mmap(NULL, d->ring_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
    d->sqes = mmap(NULL, d->sqes_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    d->event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int too_high = d->ring_fd >= (int)DRIVER_FDS || d->event_fd >= (int)DRIVER_FDS;
    if (d->ring == MAP_FAILED || d->sqes == MAP_FAILED || d->event_fd < 0 || too_high) {
        *err = too_high ? -RATIO_EMFILE : -errno;
        destroy(d);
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
    return d;
}

// Open and close make and drop the fds under `table_lock`, so ratio_close and a pushed
// CLOSE never see a driver's fd unmarked while it is the driver's.
int64_t ratio_driver_open(uint32_t entries) {
    int err = 0;
    pthread_mutex_lock(&table_lock);
    struct ratio_driver *d = create(entries, &err);
    int64_t handle = d ? -RATIO_EMFILE : err;
    for (uint32_t slot = 0; d && slot < DRIVERS; slot++) {
        if (table[slot].driver) continue;
        flip_driver_fds(d);
        table[slot].driver = d;
        // 1 ..= INT32_MAX, so the handle stays non-negative.
        table[slot].generation = table[slot].generation % INT32_MAX + 1;
        __atomic_store_n(&table[slot].owner, self(), __ATOMIC_RELEASE);
        handle = (int64_t)((uint64_t)table[slot].generation << 32 | slot);
        break;
    }
    if (d && handle < 0) destroy(d);
    pthread_mutex_unlock(&table_lock);
    return handle;
}

int ratio_driver_close(int64_t handle) {
    struct ratio_driver *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    pthread_mutex_lock(&table_lock);
    uint32_t slot = (uint32_t)handle;
    __atomic_store_n(&table[slot].owner, 0, __ATOMIC_RELEASE);
    table[slot].driver = NULL;
    flip_driver_fds(d);
    destroy(d);
    pthread_mutex_unlock(&table_lock);
    return 0;
}

int ratio_driver_notify(int64_t handle) {
    if (handle < 0) return -RATIO_EBADF;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle >> 32);
    if (slot >= DRIVERS) return -RATIO_EBADF;
    pthread_mutex_lock(&table_lock);
    int result = -RATIO_EBADF;
    struct ratio_driver *d = table[slot].driver;
    if (d && table[slot].generation == generation) {
        uint64_t one = 1;
        // EAGAIN means the counter is already non-zero: a wake is pending anyway.
        result = write(d->event_fd, &one, sizeof one) < 0 && errno != EAGAIN ? -errno : 0;
    }
    pthread_mutex_unlock(&table_lock);
    return result;
}

// Takes the next SQE, or NULL if the queue is full.
static struct io_uring_sqe *next_sqe(struct ratio_driver *d) {
    uint32_t head = __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE);
    if (d->sq_local_tail - head >= d->sq_entries) return NULL;
    struct io_uring_sqe *sqe = &d->sqes[d->sq_local_tail & d->sq_mask];
    memset(sqe, 0, sizeof *sqe);
    return sqe;
}

// The held slot for `user`, grown to fit, or NULL if `user` is out of range or memory is out.
static struct held *held_slot(struct ratio_driver *d, uint64_t user) {
    uint32_t index = (uint32_t)user;
    if (index >= RATIO_MAX_HELD) return NULL;
    if (index >= d->held_cap) {
        size_t cap = d->held_cap ? d->held_cap : 64;
        while (cap <= index) cap *= 2;
        struct held *grown = realloc(d->held, cap * sizeof *grown);
        if (!grown) return NULL;
        memset(grown + d->held_cap, 0, (cap - d->held_cap) * sizeof *grown);
        d->held = grown;
        d->held_cap = cap;
    }
    return &d->held[index];
}

int ratio_driver_push(int64_t handle, const struct ratio_op *op, const uint8_t *data, size_t data_len) {
    struct ratio_driver *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    // axiom: no op touches the driver's own fds, and none closes any live driver's. An op
    // that only reads another driver's eventfd steals a wake at worst, so the cheap own
    // check does for those; closes, which are rare, take the lock for the full one.
    if (driver_fd(d, op->fd)) return -RATIO_EBADF;
    if (op->opcode >= RATIO_OPCODES) return -RATIO_EINVAL;
    if (OPS[op->opcode].closes) {
        pthread_mutex_lock(&table_lock);
        int theirs = any_driver_fd(op->fd);
        pthread_mutex_unlock(&table_lock);
        if (theirs) return -RATIO_EBADF;
    }
    enum data kind = OPS[op->opcode].data;
    int input = kind == IN_LEN || kind == IN_OFF || kind == IN_TIME;
    size_t len = input ? data_len : kind == OUT_LEN ? op->len : 0;
    if (len > RATIO_MAX_DATA || (kind == IN_TIME && len != 2 * sizeof(int64_t))) return -RATIO_EINVAL;
    if (input && len && !data) return -RATIO_EINVAL;
    if (op->user == NOTIFY_USER || TAGGED(op->user)) return -RATIO_EINVAL;

    struct held *held = NULL;
    if (input || kind == OUT_LEN) {
        if (op->user == 0) return -RATIO_EINVAL;
        held = held_slot(d, op->user);
        if (!held) return (uint32_t)op->user >= RATIO_MAX_HELD ? -RATIO_EINVAL : -RATIO_ENOMEM;
        if (held->bytes) return -RATIO_EEXIST;
    }
    struct io_uring_sqe *sqe = next_sqe(d);
    if (!sqe) return -RATIO_EBUSY;
    if (held) {
        unsigned k = class_of(len);
        uint8_t *bytes = d->spare[k];
        if (bytes) {
            d->spare[k] = *(void **)bytes;
            d->spare_bytes -= (size_t)1 << (MIN_SHIFT + k);
        } else if (!(bytes = malloc((size_t)1 << (MIN_SHIFT + k)))) {
            return -RATIO_ENOMEM;
        }
        if (input && len) memcpy(bytes, data, len);
        *held = (struct held){.user = op->user, .bytes = bytes, .len = len, .output = kind == OUT_LEN};
        sqe->addr = (uint64_t)(uintptr_t)bytes;
    }
    sqe->opcode = OPS[op->opcode].op;
    sqe->rw_flags = (__kernel_rwf_t)OPS[op->opcode].op_flags;
    sqe->ioprio = OPS[op->opcode].ioprio;
    sqe->fd = op->fd;
    sqe->off = OPS[op->opcode].position ? op->offset : 0;
    sqe->user_data = held ? op->user | DATA_TAG : op->user;
    uint32_t target = (uint32_t)op->addr;
    switch (kind) {
    case NO_DATA: break;
    case IN_LEN: case OUT_LEN: sqe->len = (uint32_t)len; break;
    case IN_OFF: sqe->off = len; break;
    case IN_TIME: sqe->len = 1; sqe->off = 0; break;
    // A target that holds data is known to the kernel by its tagged user.
    case KEY:
        sqe->addr = op->addr;
        if (target < d->held_cap && d->held[target].bytes && d->held[target].user == op->addr) sqe->addr |= DATA_TAG;
        break;
    }
    d->sq_local_tail++;
    return 0;
}

// Hands the kernel everything it hasn't consumed, so ops left by an enter that failed go
// too, and waits for `min_complete` completions.
static int submit(struct ratio_driver *d, uint32_t min_complete) {
    uint32_t pending = d->sq_local_tail - __atomic_load_n(d->sq_head, __ATOMIC_ACQUIRE);
    __atomic_store_n(d->sq_tail, d->sq_local_tail, __ATOMIC_RELEASE);
    // GETEVENTS also runs deferred task work, which posts completions.
    return sys_enter(d->ring_fd, pending, min_complete, IORING_ENTER_GETEVENTS);
}

int ratio_driver_wait(int64_t handle, uint32_t min_complete) {
    struct ratio_driver *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    // A wait without the notify read armed can't be woken: a full queue goes in first
    // to make room for it.
    int first = !d->notify_armed && !next_sqe(d) ? submit(d, 0) : 0;
    if (first < 0) return first;
    struct io_uring_sqe *sqe = d->notify_armed ? NULL : next_sqe(d);
    // A queue the kernel didn't take leaves it unarmed until the next wait.
    if (sqe) {
        sqe->opcode = IORING_OP_READ;
        sqe->fd = d->event_fd;
        sqe->addr = (uint64_t)(uintptr_t)&d->notify_count;
        sqe->len = sizeof d->notify_count;
        sqe->off = (uint64_t)-1;
        sqe->user_data = NOTIFY_USER;
        d->sq_local_tail++;
        d->notify_armed = 1;
    }
    int rest = submit(d, min_complete);
    return rest < 0 ? rest : first + rest;
}

int ratio_driver_reap(int64_t handle, struct ratio_done *out, size_t cap) {
    struct ratio_driver *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t head = *d->cq_head;
    uint32_t tail = __atomic_load_n(d->cq_tail, __ATOMIC_ACQUIRE);
    size_t n = 0;
    for (; head != tail && n < cap && n < INT32_MAX; head++) {
        struct io_uring_cqe *cqe = &d->cqes[head & d->cq_mask];
        if (cqe->user_data == NOTIFY_USER) {
            d->notify_armed = 0;
            continue;
        }
        uint64_t user = TAGGED(cqe->user_data) ? cqe->user_data & ~DATA_TAG : cqe->user_data;
        uint32_t index = (uint32_t)user;
        if (TAGGED(cqe->user_data) && index < d->held_cap && d->held[index].bytes && d->held[index].user == user) {
            d->held[index].reaped = 1;
            d->held[index].result = cqe->res;
        }
        out[n++] = (struct ratio_done){.user = user, .result = cqe->res, .flags = cqe->flags};
    }
    __atomic_store_n(d->cq_head, head, __ATOMIC_RELEASE);
    return (int)n;
}

int ratio_driver_take(int64_t handle, uint64_t user, uint8_t *out, size_t out_len) {
    struct ratio_driver *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t index = (uint32_t)user;
    if (index >= d->held_cap || !d->held[index].bytes || d->held[index].user != user) return -RATIO_ENOENT;
    struct held *held = &d->held[index];
    if (!held->reaped) return -RATIO_EBUSY;
    // Only the bytes the kernel wrote: the rest of a reused buffer holds an earlier op's.
    size_t arrived = held->output && held->result > 0 ? (size_t)held->result : 0;
    if (arrived > held->len) arrived = held->len;
    size_t n = out_len < arrived ? out_len : arrived;
    if (n && out) memcpy(out, held->bytes, n);
    unsigned k = class_of(held->len);
    size_t size = (size_t)1 << (MIN_SHIFT + k);
    if (d->spare_bytes + size <= SPARE_BYTES) {
        *(void **)held->bytes = d->spare[k];
        d->spare[k] = held->bytes;
        d->spare_bytes += size;
    } else {
        free(held->bytes);
    }
    *held = (struct held){0};
    return out ? (int)n : 0;
}

int ratio_close(int32_t fd) {
    pthread_mutex_lock(&table_lock);
    // Under the lock, so no driver opens or closes the number between check and close.
    int result = any_driver_fd(fd) ? -RATIO_EBADF : close(fd) < 0 ? -errno : 0;
    pthread_mutex_unlock(&table_lock);
    return result;
}

int ratio_tcp_socket(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    return fd < 0 ? -errno : fd;
}

int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog) {
    int fd = ratio_tcp_socket();
    if (fd < 0) return fd;
    int on = 1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip)};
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
