// The backend-independent half of the driver (common.h): handles, owner threads, the fd
// bitmap, held data, buffers, push's checks and take, the same on every backend.
//
// driver.h's promises are axioms of Rattle's proofs. The checks that keep them true at
// any arguments are marked "axiom:".

#include "common.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

const struct opcode OPCODES[RATIO_OPCODES] = {
    [RATIO_NOP] = {NO_DATA, 0},
    [RATIO_READ] = {OUT_LEN, 0},
    [RATIO_WRITE] = {IN_LEN, 0},
    [RATIO_ACCEPT] = {NO_DATA, 0},
    [RATIO_CONNECT] = {IN_PEER, 0},
    [RATIO_RECV] = {OUT_LEN, 0},
    [RATIO_SEND] = {IN_LEN, 0},
    [RATIO_CLOSE] = {NO_DATA, 1},
    [RATIO_TIMEOUT] = {IN_TIME, 0},
    [RATIO_CANCEL] = {KEY, 0},
    [RATIO_READABLE] = {NO_DATA, 0},
    [RATIO_SENDTO] = {IN_MSG, 0},
    [RATIO_RECVFROM] = {OUT_MSG, 0},
};

_Static_assert((size_t)1 << (MIN_SHIFT + CLASSES - 1) == RATIO_MAX_DATA, "the last class fits the largest op");

// The class whose buffers fit `len` bytes.
static unsigned class_of(size_t len) {
    return len <= (1u << MIN_SHIFT) ? 0 : 64 - __builtin_clzll(len - 1) - MIN_SHIFT;
}

// Handles: generation << 32 | slot. A slot's fields change only under `table_lock`,
// and `owner` is written last on open and first on close, so a thread that reads its
// own id there may use the driver without the lock: only it can close it.
#define DRIVERS 1024
static struct {
    struct shared *driver;
    uint32_t generation;
    uint64_t owner; // the owner thread's id; 0: none
} table[DRIVERS];
#ifdef _WIN32
// An SRW lock: winpthreads' mutex makes a handle the first time it is contended, which
// would look like a new driver's fd to the tests.
static SRWLOCK table_lock = SRWLOCK_INIT;
void lock_table(void) {
    AcquireSRWLockExclusive(&table_lock);
}
void unlock_table(void) {
    ReleaseSRWLockExclusive(&table_lock);
}
#else
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
void lock_table(void) {
    pthread_mutex_lock(&table_lock);
}
void unlock_table(void) {
    pthread_mutex_unlock(&table_lock);
}
#endif

// The fds of every live driver, one bit per fd number, set and cleared under `table_lock`
// together with the fds' opening and closing, so a check under the lock is never stale.
// The Linux kernel's default fd ceiling (nr_open); open refuses a driver whose fds land above.
#define DRIVER_FDS (1u << 20)
static uint64_t driver_fds[DRIVER_FDS / 64];

// Fds a backend keeps for the whole process, refused like a live driver's for good.
static int kept_fds[2] = {-1, -1};

int any_driver_fd(int fd) {
    return fd >= 0 && (((unsigned)fd < DRIVER_FDS && (driver_fds[fd / 64] >> (fd % 64) & 1)) || fd == kept_fds[0] || fd == kept_fds[1]);
}

void keep_driver_fd(int fd) {
    kept_fds[kept_fds[0] >= 0] = fd;
}

// Under `table_lock`: sets or clears the bits of a driver's fds, as it opens or closes.
static void mark_driver_fds(const struct shared *d, int on) {
    for (int i = 0; i < 2; i++) {
        uint64_t bit = UINT64_C(1) << (d->fds[i] % 64);
        driver_fds[d->fds[i] / 64] = on ? driver_fds[d->fds[i] / 64] | bit : driver_fds[d->fds[i] / 64] & ~bit;
    }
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

struct shared *owned(int64_t handle) {
    if (handle < 0) return NULL;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle >> 32);
    if (slot >= DRIVERS) return NULL;
    if (__atomic_load_n(&table[slot].owner, __ATOMIC_ACQUIRE) != self()) return NULL;
    if (table[slot].generation != generation) return NULL;
    return table[slot].driver;
}

// Whether `fd` is one the driver needs: an op or close on it would break wait or notify,
// or let notify write into whatever socket reuses the number.
static int driver_fd(const struct shared *d, int fd) {
    return fd == d->fds[0] || fd == d->fds[1];
}

// Frees the spare buffers and the held table, then the backend's part. Held buffers leak,
// though their list doesn't: the OS may still use them (CONTRACT.md §11).
static void destroy(struct shared *d) {
    for (unsigned k = 0; k < CLASSES; k++) {
        while (d->spare[k]) {
            void *next = *(void **)d->spare[k];
            free(d->spare[k]);
            d->spare[k] = next;
        }
    }
    free(d->held);
    backend_close(d);
}

// Open and close make and drop the fds under `table_lock`, so ratio_close and a pushed
// CLOSE never see a driver's fd unmarked while it is the driver's.
int64_t ratio_driver_open(uint32_t entries) {
    int err = 0;
    lock_table();
    struct shared *d = backend_open(entries, &err);
    if (d && (d->fds[0] >= (int)DRIVER_FDS || d->fds[1] >= (int)DRIVER_FDS)) {
        destroy(d);
        d = NULL;
        err = -RATIO_EMFILE;
    }
    int64_t handle = d ? -RATIO_EMFILE : err;
    for (uint32_t slot = 0; d && slot < DRIVERS; slot++) {
        if (table[slot].driver) continue;
        mark_driver_fds(d, 1);
        table[slot].driver = d;
        // 1 ..= INT32_MAX, so the handle stays non-negative.
        table[slot].generation = table[slot].generation % INT32_MAX + 1;
        __atomic_store_n(&table[slot].owner, self(), __ATOMIC_RELEASE);
        handle = (int64_t)((uint64_t)table[slot].generation << 32 | slot);
        break;
    }
    if (d && handle < 0) destroy(d);
    unlock_table();
    return handle;
}

int ratio_driver_close(int64_t handle) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    lock_table();
    uint32_t slot = (uint32_t)handle;
    __atomic_store_n(&table[slot].owner, 0, __ATOMIC_RELEASE);
    table[slot].driver = NULL;
    mark_driver_fds(d, 0);
    destroy(d);
    unlock_table();
    return 0;
}

int ratio_driver_notify(int64_t handle) {
    if (handle < 0) return -RATIO_EBADF;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle >> 32);
    if (slot >= DRIVERS) return -RATIO_EBADF;
    lock_table();
    struct shared *d = table[slot].driver;
    int result = d && table[slot].generation == generation ? backend_notify(d) : -RATIO_EBADF;
    unlock_table();
    return result;
}

// The held slot for `user`, grown to fit, or NULL if `user` is out of range or memory is out.
static struct held *held_slot(struct shared *d, uint64_t user) {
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
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    // axiom: no op touches the driver's own fds, and none closes any live driver's. An op
    // that only reads another driver's fd steals a wake at worst, so the cheap own check
    // does for those; closes, which are rare, take the lock for the full one.
    if (driver_fd(d, op->fd)) return -RATIO_EBADF;
    if (op->opcode >= RATIO_OPCODES) return -RATIO_EINVAL;
    if (OPCODES[op->opcode].closes) {
        lock_table();
        int theirs = any_driver_fd(op->fd);
        unlock_table();
        if (theirs) return -RATIO_EBADF;
    }
    enum data kind = OPCODES[op->opcode].data;
    int input = kind == IN_LEN || kind == IN_PEER || kind == IN_MSG || kind == IN_TIME;
    int output = kind == OUT_LEN || kind == OUT_MSG;
    int msg = kind == IN_MSG || kind == OUT_MSG;
    // The payload's length: a SENDTO's data less its address, which ends it.
    size_t len = !input ? (output ? op->len : 0) : kind == IN_MSG && data_len >= sizeof(struct ratio_addr) ? data_len - sizeof(struct ratio_addr) : data_len;
    if (len > (msg ? RATIO_MAX_DATAGRAM : RATIO_MAX_DATA) || (kind == IN_TIME && len != 2 * sizeof(int64_t))) return -RATIO_EINVAL;
    if ((kind == IN_PEER && len != sizeof(struct ratio_addr)) || (kind == IN_MSG && data_len < sizeof(struct ratio_addr))) return -RATIO_EINVAL;
    if (input && data_len && !data) return -RATIO_EINVAL;
    if (op->user == NOTIFY_USER || TAGGED(op->user)) return -RATIO_EINVAL;
    // An address becomes the OS's sockaddr here, so a bad one refuses the push.
    struct head head;
    head.addr_len = sizeof head.addr;
    if (kind == IN_PEER || kind == IN_MSG) {
        int bad = to_sockaddr(data + (kind == IN_MSG ? len : 0), sizeof(struct ratio_addr), head.addr, &head.addr_len);
        if (bad) return bad;
    }

    struct held *held = NULL;
    if (input || output) {
        if (op->user == 0) return -RATIO_EINVAL;
        held = held_slot(d, op->user);
        if (!held) return (uint32_t)op->user >= RATIO_MAX_HELD ? -RATIO_EINVAL : -RATIO_ENOMEM;
        if (held->bytes) return -RATIO_EEXIST;
    }
    int room = backend_room(d, op);
    if (room < 0) return room;
    if (held) {
        // CONNECT holds its sockaddr alone; a datagram op its head, then its payload.
        size_t size = kind == IN_PEER ? (size_t)head.addr_len : len + (msg ? sizeof head : 0);
        unsigned k = class_of(size);
        uint8_t *bytes = d->spare[k];
        if (bytes) {
            d->spare[k] = *(void **)bytes;
            d->spare_bytes -= (size_t)1 << (MIN_SHIFT + k);
        } else if (!(bytes = malloc((size_t)1 << (MIN_SHIFT + k)))) {
            return -RATIO_ENOMEM;
        }
        if (kind == IN_PEER) memcpy(bytes, head.addr, size);
        if (msg) {
            struct head *h = (struct head *)bytes;
            // A RECVFROM's sockaddr names no family until the OS writes one.
            if (kind == IN_MSG) memcpy(h->addr, head.addr, (size_t)head.addr_len);
            else memset(h->addr, 0, 2);
            h->addr_len = head.addr_len;
            h->flags = 0;
        }
        if (input && kind != IN_PEER && len) memcpy(bytes + (msg ? sizeof head : 0), data, len);
        *held = (struct held){.user = op->user, .bytes = bytes, .len = kind == IN_PEER ? size : len, .output = output, .msg = msg};
    }
    backend_queue(d, op, held);
    return 0;
}

struct held *reaped(struct shared *d, uint64_t user, int32_t result) {
    uint32_t index = (uint32_t)user;
    if (index >= d->held_cap || !d->held[index].bytes || d->held[index].user != user) return NULL;
    d->held[index].reaped = 1;
    d->held[index].result = result;
    return &d->held[index];
}

int ratio_driver_take(int64_t handle, uint64_t user, uint8_t *out, size_t out_len) {
    return ratio_driver_take_msg(handle, user, out, out_len, NULL, 0);
}

int ratio_driver_take_msg(int64_t handle, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    uint32_t index = (uint32_t)user;
    if (index >= d->held_cap || !d->held[index].bytes || d->held[index].user != user) return -RATIO_ENOENT;
    struct held *held = &d->held[index];
    if (!held->reaped) return -RATIO_EBUSY;
    // Only the bytes the OS wrote: the rest of a reused buffer holds an earlier op's.
    size_t arrived = held->output && held->result > 0 ? (size_t)held->result : 0;
    if (arrived > held->len) arrived = held->len;
    size_t n = out_len < arrived ? out_len : arrived;
    struct head *head = held->msg ? (struct head *)held->bytes : NULL;
    if (n && out) memcpy(out, held->bytes + (head ? sizeof *head : 0), n);
    if (msg && msg_len >= sizeof(struct ratio_msg) && head && held->output) {
        // The sender only of a RECVFROM that succeeded: its head holds no other op's.
        struct ratio_msg m = {0};
        if (held->result >= 0) {
            from_sockaddr(head->addr, head->addr_len, &m.from);
            m.flags = head->flags & RATIO_MSG_TRUNC;
        }
        memcpy(msg, &m, sizeof m);
    }
    unsigned k = class_of(held->len + (head ? sizeof *head : 0));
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
