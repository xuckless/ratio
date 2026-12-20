// The backend-independent half of the driver (common.h): handles, owner threads, the fd
// bitmap, held data, buffers, push's checks and take, the same on every backend.
//
// driver.h's promises are axioms of Rattle's proofs. The checks that keep them true at
// any arguments are marked "axiom:".

#include "common.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

const struct opcode OPCODES[RATIO_OPCODES] = {
    [RATIO_NOP] = {NO_DATA, 0, 0, 0},
    [RATIO_READ] = {OUT_LEN, 0, 0, 0},
    [RATIO_WRITE] = {IN_LEN, 0, 0, 0},
    [RATIO_ACCEPT] = {NO_DATA, 0, 0, 0},
    [RATIO_CONNECT] = {IN_PEER, 0, 0, 0},
    [RATIO_RECV] = {OUT_LEN, 0, 0, 0},
    [RATIO_SEND] = {IN_LEN, 0, 0, 0},
    [RATIO_CLOSE] = {NO_DATA, 1, 0, 0},
    [RATIO_TIMEOUT] = {IN_TIME, 0, 0, 0},
    [RATIO_CANCEL] = {KEY, 0, 0, 0},
    [RATIO_READABLE] = {NO_DATA, 0, 0, 0},
    [RATIO_SENDTO] = {IN_MSG, 0, 0, sizeof(struct head)},
    [RATIO_RECVFROM] = {OUT_MSG, 0, sizeof(struct ratio_msg), sizeof(struct head)},
    [RATIO_SEND_ZC] = {IN_LEN, 0, sizeof(struct ratio_msg), 0},
    [RATIO_RECV_DGRAM] = {OUT_LEN, 0, sizeof(struct ratio_msg), 0},
    [RATIO_SENDMSG] = {IN_META, 0, 0, sizeof(struct mhead)},
    [RATIO_RECVMSG] = {OUT_META, 0, sizeof(struct ratio_dgram), sizeof(struct mhead)},
    [RATIO_OPENAT] = {IN_PATH, 0, 0, 0},
    [RATIO_FSYNC] = {NO_DATA, 0, 0, 0},
    [RATIO_STATX] = {OUT_STAT, 0, 0, 0},
    [RATIO_FTRUNCATE] = {NO_DATA, 0, 0, 0},
};
_Static_assert(sizeof(struct ratio_stat) <= STAT_ROOM, "STATX's room holds a ratio_stat");

_Static_assert((size_t)1 << (MIN_SHIFT + CLASSES - 1) == RATIO_MAX_DATA, "the last class fits the largest op");
// take_msg writes a RECVMSG's ratio_dgram as it writes a ratio_msg, in its first 128 bytes.
_Static_assert(offsetof(struct ratio_dgram, flags) == offsetof(struct ratio_msg, flags) && sizeof(struct ratio_dgram) == 256,
               "a ratio_dgram begins as a ratio_msg");

// The class whose buffers fit `len` bytes.
static unsigned class_of(size_t len) {
    return len <= (1u << MIN_SHIFT) ? 0 : 64 - __builtin_clzll(len - 1) - MIN_SHIFT;
}

// Handles: generation << 32 | slot. A slot's fields change only under `table_lock`,
// and `owner` is written last on open and first on close, so a thread that reads its
// own id there may use the driver without the lock: only it can close it.
#define DRIVERS 1024
// A lent buffer given back off its owner's thread (ratio_buf_return), until the owner frees it.
struct returned {
    struct returned *next;
    uint64_t id;
};
static struct {
    struct shared *driver;
    uint32_t generation;
    uint64_t owner; // the owner thread's id; 0: none
    // Lent buffers given back by other threads: a stack they push on and the owner empties at
    // once, so the lent table stays the owner's alone. CLOSED from close to the next open.
    struct returned *returns;
} table[DRIVERS];
#define CLOSED ((struct returned *)&table)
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

static void take_returns(struct shared *d, struct returned *then);

struct shared *owned(int64_t handle) {
    if (handle < 0) return NULL;
    uint32_t slot = (uint32_t)handle, generation = (uint32_t)((uint64_t)handle >> 32);
    if (slot >= DRIVERS) return NULL;
    if (__atomic_load_n(&table[slot].owner, __ATOMIC_ACQUIRE) != self()) return NULL;
    if (table[slot].generation != generation) return NULL;
    take_returns(table[slot].driver, NULL);
    return table[slot].driver;
}

// Whether `fd` is one the driver needs: an op or close on it would break wait or notify,
// or let notify write into whatever socket reuses the number.
static int driver_fd(const struct shared *d, int fd) {
    return fd == d->fds[0] || fd == d->fds[1];
}

// Frees the spare buffers, the held data the OS let go of, and the held table, then the
// backend's part. Held buffers the OS may still use leak, though their list doesn't
// (CONTRACT.md §11). LENT buffers leak too: a binding may still hold their pointers.
static void destroy(struct shared *d) {
    for (unsigned k = 0; k < CLASSES; k++) {
        while (d->spare[k]) {
            void *next = *(void **)d->spare[k];
            free(d->spare[k]);
            d->spare[k] = next;
        }
    }
    // Reaped and not taken: no OS has the bytes, and no caller a pointer to them (a HELD lent
    // buffer's pointer must not be used), so they go, the lent ones' bytes too.
    for (size_t i = 0; i < d->held_cap; i++) {
        if (d->held[i].bytes && d->held[i].phase == FREED) free(d->held[i].bytes);
    }
    free(d->lent);
    free(d->held);
    backend_close(d);
}

// Each handle slot's last lent serial, kept across its opens under `table_lock`, so ids of a
// closed driver miss its successor's buffers.
static uint64_t lent_serials[DRIVERS];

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
        d->slot = slot;
        d->lent_serial = lent_serials[slot];
        d->lent_free = LENT_NONE;
        table[slot].driver = d;
        __atomic_store_n(&table[slot].returns, NULL, __ATOMIC_RELAXED);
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
    // What was given back up to now is freed; from now on a give-back sees CLOSED.
    take_returns(d, CLOSED);
    lent_serials[slot] = d->lent_serial;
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

// A buffer of class k: a spare one, or a new one. NULL when memory is out.
static uint8_t *pooled(struct shared *d, unsigned k) {
    uint8_t *bytes = d->spare[k];
    if (!bytes) return malloc((size_t)1 << (MIN_SHIFT + k));
    d->spare[k] = *(void **)bytes;
    d->spare_bytes -= (size_t)1 << (MIN_SHIFT + k);
    return bytes;
}

// Gives back a buffer of class k: kept for reuse up to SPARE_BYTES, else freed.
static void unpool(struct shared *d, uint8_t *bytes, unsigned k) {
    size_t size = (size_t)1 << (MIN_SHIFT + k);
    if (d->spare_bytes + size > SPARE_BYTES) {
        free(bytes);
        return;
    }
    *(void **)bytes = d->spare[k];
    d->spare[k] = bytes;
    d->spare_bytes += size;
}

struct held *held_of(struct shared *d, uint64_t user) {
    uint32_t index = (uint32_t)user;
    return index < d->held_cap && d->held[index].bytes && d->held[index].user == user ? &d->held[index] : NULL;
}

// The id of entry `index` lent with `serial` (common.h).
#define LENT_ID(d, serial, index) ((serial) << 30 | (uint64_t)(d)->slot << 20 | (index))

// The entry lent under `id` (LENT or HELD), or NULL for an id of no lent buffer of this driver.
static struct lent *lent_of(struct shared *d, uint64_t id) {
    uint32_t index = (uint32_t)(id & (RATIO_MAX_HELD - 1));
    if (index >= d->lent_cap || (id >> 20 & (DRIVERS - 1)) != d->slot) return NULL;
    struct lent *l = &d->lent[index];
    return l->phase != UNLENT && l->serial == id >> 30 ? l : NULL;
}

// Lends `bytes` of `size` under a new id, written to *id: its entry, or NULL when memory is out.
static struct lent *lend(struct shared *d, uint8_t *bytes, size_t size, uint64_t *id) {
    if (d->lent_free == LENT_NONE) {
        size_t cap = d->lent_cap ? 2 * d->lent_cap : 64;
        struct lent *grown = cap <= RATIO_MAX_HELD ? realloc(d->lent, cap * sizeof *grown) : NULL;
        if (!grown) return NULL;
        for (size_t i = d->lent_cap; i < cap; i++) grown[i] = (struct lent){.next = i + 1 < cap ? (uint32_t)i + 1 : LENT_NONE};
        d->lent = grown;
        d->lent_free = (uint32_t)d->lent_cap;
        d->lent_cap = cap;
    }
    uint32_t index = d->lent_free;
    struct lent *l = &d->lent[index];
    d->lent_free = l->next;
    d->lent_serial = d->lent_serial % LENT_SERIALS + 1;
    *l = (struct lent){.bytes = bytes, .size = size, .serial = d->lent_serial, .next = LENT_NONE, .phase = LENT};
    *id = LENT_ID(d, d->lent_serial, index);
    return l;
}

// Frees a held slot whose op the OS is done with: a lent buffer goes back to its caller
// (LENT), the driver's own to the pool.
static void release(struct shared *d, struct held *held) {
    if (held->lent) d->lent[held->lent - 1].phase = LENT;
    else unpool(d, held->bytes, class_of(held->len + held->msg));
    *held = (struct held){0};
}

// The bytes an op's own OS call wrote: an output op's count, at most its buffer. The rest of
// a reused buffer holds an earlier op's.
static size_t arrived(const struct held *held) {
    size_t n = held->output && held->result > 0 ? (size_t)held->result : 0;
    return n < held->len ? n : held->len;
}

// axiom: OPENAT's path is the driver's own NUL-terminated bytes, so the OS reads no further: a
// path of `len` bytes whose only NUL ends it, within RATIO_FILE_PATH_MAX; and known flags that
// read or write, making or cutting the file only with a write (driver.h).
static int opens(const struct ratio_op *op, const uint8_t *path, size_t len) {
    uint64_t writes = RATIO_O_WRITE | RATIO_O_APPEND, makes = RATIO_O_CREATE | RATIO_O_TRUNCATE | RATIO_O_EXCL;
    uint64_t flags = op->len;
    return len && len <= RATIO_FILE_PATH_MAX && memchr(path, 0, len) == path + len - 1 && !(flags & ~(RATIO_O_READ | writes | makes)) &&
           (flags & (RATIO_O_READ | writes)) && (!(flags & makes) || (flags & writes));
}

// push and push_buf: `id` 0 copies `data` in (or allocates for output); another id is a
// lent buffer, whose first `data_len` bytes the op sends or receives into.
static int push(struct shared *d, const struct ratio_op *op, const uint8_t *data, size_t data_len, uint64_t id) {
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
    // A lent buffer carries plain bytes only: no address, no time.
    if (id && kind != IN_LEN && kind != OUT_LEN) return -RATIO_EINVAL;
    int input = kind == IN_LEN || kind == IN_PEER || kind == IN_MSG || kind == IN_META || kind == IN_TIME || kind == IN_PATH;
    int output = kind == OUT_LEN || kind == OUT_MSG || kind == OUT_META || kind == OUT_STAT;
    uint32_t msg = OPCODES[op->opcode].head;
    // What ends a SENDTO's or SENDMSG's data after its payload: an address, or a ratio_dgram.
    size_t tail = kind == IN_MSG ? sizeof(struct ratio_addr) : kind == IN_META ? sizeof(struct ratio_dgram) : 0;
    size_t len = id ? data_len : kind == OUT_STAT ? STAT_ROOM : !input ? (output ? op->len : 0) : data_len >= tail ? data_len - tail : data_len;
    if (len > RATIO_MAX_DATA - msg || (kind == IN_TIME && len != 2 * sizeof(int64_t))) return -RATIO_EINVAL;
    if ((kind == IN_PEER && len != sizeof(struct ratio_addr)) || data_len < tail) return -RATIO_EINVAL;
    if (!id && input && data_len && !data) return -RATIO_EINVAL;
    if (kind == IN_PATH && !opens(op, data, data_len)) return -RATIO_EINVAL;
    if (op->user == NOTIFY_USER || TAGGED(op->user)) return -RATIO_EINVAL;
    // An address becomes the OS's sockaddr here, so a bad one refuses the push; and SENDMSG's
    // metadata the OS's control messages. A SENDMSG to family NONE names no destination.
    struct mhead m;
    struct head *head = &m.head;
    head->addr_len = sizeof head->addr;
    m.control_len = CONTROL;
    struct ratio_dgram dgram;
    if (kind == IN_META) memcpy(&dgram, data + len, sizeof dgram);
    if (kind == IN_META && dgram.peer.family == RATIO_AF_NONE) head->addr_len = 0;
    if (kind == IN_PEER || kind == IN_MSG || (kind == IN_META && head->addr_len)) {
        int bad = to_sockaddr(kind == IN_META ? (const uint8_t *)&dgram.peer : data + (kind == IN_MSG ? len : 0), sizeof(struct ratio_addr), head->addr, &head->addr_len);
        if (bad) return bad;
    }
    if (kind == IN_META) {
        int bad = to_control(&dgram, len, m.control, &m.control_len);
        if (bad) return bad;
    }

    struct held *held = NULL;
    if (input || output) {
        if (op->user == 0) return -RATIO_EINVAL;
        held = held_slot(d, op->user);
        if (!held) return (uint32_t)op->user >= RATIO_MAX_HELD ? -RATIO_EINVAL : -RATIO_ENOMEM;
        if (held->bytes) return -RATIO_EEXIST;
    }
    struct lent *lent = id ? lent_of(d, id) : NULL;
    if (id && !lent) return -RATIO_ENOENT;
    if (lent && lent->phase == HELD) return -RATIO_EBUSY;
    if (lent && len > lent->size) return -RATIO_EINVAL;
    int room = backend_room(d, op);
    if (room < 0) return room;
    if (held) {
        // CONNECT holds its sockaddr alone; a datagram op its head, then its payload.
        size_t size = kind == IN_PEER ? (size_t)head->addr_len : len + msg;
        uint8_t *bytes = lent ? lent->bytes : pooled(d, class_of(size));
        if (!bytes) return -RATIO_ENOMEM;
        if (kind == IN_PEER) memcpy(bytes, head->addr, size);
        if (msg) {
            struct head *h = (struct head *)bytes;
            // A RECVFROM's sockaddr names no family until the OS writes one.
            if (input) memcpy(h->addr, head->addr, (size_t)head->addr_len);
            else memset(h->addr, 0, 2);
            h->addr_len = head->addr_len;
        }
        // SENDMSG's control messages; a RECVMSG's room for the OS's.
        if (msg == sizeof m) {
            struct mhead *mh = (struct mhead *)bytes;
            mh->control_len = m.control_len;
            if (input) memcpy(mh->control, m.control, m.control_len);
        }
        if (!lent && input && kind != IN_PEER && len) memcpy(bytes + msg, data, len);
        *held = (struct held){.user = op->user, .bytes = bytes, .len = kind == IN_PEER ? size : len, .output = output, .msg = msg,
                              .lent = lent ? (uint32_t)(lent - d->lent) + 1 : 0, .opcode = op->opcode};
        if (lent) {
            lent->phase = HELD;
            lent->user = op->user;
        }
    }
    backend_queue(d, op, held);
    return 0;
}

int ratio_driver_push(int64_t handle, const struct ratio_op *op, const uint8_t *data, size_t data_len) {
    struct shared *d = owned(handle);
    return d ? push(d, op, data, data_len, 0) : -RATIO_EBADF;
}

int ratio_driver_push_buf(int64_t handle, const struct ratio_op *op, uint64_t id, size_t len) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    // Id 0 names no buffer: push would take it for "copy".
    return id ? push(d, op, NULL, len, id) : -RATIO_ENOENT;
}

struct held *reaped(struct shared *d, uint64_t user, int32_t result, uint32_t flags) {
    struct held *held = held_of(d, user);
    if (!held) return NULL;
    held->phase = FREED;
    held->result = result;
    held->flags = flags | (ZC_COPIES && held->opcode == RATIO_SEND_ZC ? RATIO_MSG_COPIED : 0);
    return held;
}

int ratio_driver_take(int64_t handle, uint64_t user, uint8_t *out, size_t out_len) {
    return ratio_driver_take_msg(handle, user, out, out_len, NULL, 0);
}

// Writes op `held`'s struct ratio_msg to `msg`, if it has room and the op reports one.
static void write_msg(const struct held *held, void *msg, size_t msg_len) {
    uint32_t size = OPCODES[held->opcode].reports;
    if (!msg || !size || msg_len < size) return;
    // Only of an op that succeeded: a reused head holds another op's sender. Only a RECVFROM
    // and a RECVMSG have a head, and name one; only a RECVMSG has control messages.
    struct head *head = held->msg ? (struct head *)held->bytes : NULL;
    struct ratio_dgram m = {0};
    if (held->result >= 0 && head) from_sockaddr(head->addr, head->addr_len, &m.peer);
    if (held->result >= 0) m.flags = held->flags & (RATIO_MSG_TRUNC | RATIO_MSG_COPIED);
    if (held->result >= 0 && held->msg == sizeof(struct mhead)) {
        const struct mhead *mh = (const struct mhead *)held->bytes;
        from_control(mh->control, mh->control_len, &m);
    }
    memcpy(msg, &m, size);
}

int ratio_driver_take_msg(int64_t handle, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    struct held *held = held_of(d, user);
    if (!held) return -RATIO_ENOENT;
    if (held->phase != FREED) return -RATIO_EBUSY;
    size_t n = out_len < arrived(held) ? out_len : arrived(held);
    if (n && out) memcpy(out, held->bytes + held->msg, n);
    write_msg(held, msg, msg_len);
    release(d, held);
    return out ? (int)n : 0;
}

int ratio_driver_take_buf(int64_t handle, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size) {
    return ratio_driver_take_buf_msg(handle, user, id, ptr, size, NULL, 0);
}

int ratio_driver_take_buf_msg(int64_t handle, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg, size_t msg_len) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    if (!id || !ptr || !size) return -RATIO_EINVAL;
    struct held *held = held_of(d, user);
    if (!held) return -RATIO_ENOENT;
    if (held->phase != FREED) return -RATIO_EBUSY;
    // Only plain bytes become a lent buffer: no head, no sockaddr, no time.
    enum data kind = OPCODES[held->opcode].data;
    if (kind != IN_LEN && kind != OUT_LEN) return -RATIO_EINVAL;
    struct lent *lent = held->lent ? &d->lent[held->lent - 1] : lend(d, held->bytes, held->len, id);
    if (!lent) return -RATIO_ENOMEM;
    if (held->lent) *id = LENT_ID(d, lent->serial, held->lent - 1);
    int n = (int)arrived(held);
    write_msg(held, msg, msg_len);
    lent->phase = LENT;
    *ptr = lent->bytes;
    *size = lent->size;
    *held = (struct held){0};
    return n;
}

struct ratio_bytes ratio_buf_bytes(const struct ratio_lent *lent) {
    // A valid empty slice still has a non-null, aligned address.
    static uint8_t none[1];
    return lent && lent->ptr ? (struct ratio_bytes){lent->ptr, (size_t)lent->size} : (struct ratio_bytes){none, 0};
}

int ratio_buf_alloc(int64_t handle, size_t len, uint64_t *id, uint8_t **ptr) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    if (len > RATIO_MAX_DATA || !id || !ptr) return -RATIO_EINVAL;
    uint8_t *bytes = pooled(d, class_of(len));
    if (!bytes) return -RATIO_ENOMEM;
    struct lent *lent = lend(d, bytes, len, id);
    if (!lent) {
        unpool(d, bytes, class_of(len));
        return -RATIO_ENOMEM;
    }
    *ptr = bytes;
    return 0;
}

// ratio_buf_free's work once the owner is known: 0, -ENOENT or -EBUSY.
static int free_lent(struct shared *d, uint64_t id) {
    struct lent *lent = lent_of(d, id);
    if (!lent) return -RATIO_ENOENT;
    // A HELD buffer is free to go only once the OS let go of it: its held slot goes with it.
    struct held *held = lent->phase == HELD ? held_of(d, lent->user) : NULL;
    if (held && held->phase != FREED) return -RATIO_EBUSY;
    if (held) release(d, held);
    unpool(d, lent->bytes, class_of(lent->size));
    *lent = (struct lent){.next = d->lent_free, .phase = UNLENT};
    d->lent_free = (uint32_t)(lent - d->lent);
    return 0;
}

int ratio_buf_free(int64_t handle, uint64_t id) {
    struct shared *d = owned(handle);
    return d ? free_lent(d, id) : -RATIO_EBADF;
}

#ifdef RATIO_TEST_HOOKS
// Test builds only: how many ids given back off the owner's thread were bad when it freed them.
uint64_t ratio_test_dropped_returns;
#define DROPPED_RETURN() __atomic_add_fetch(&ratio_test_dropped_returns, 1, __ATOMIC_RELAXED)
#else
#define DROPPED_RETURN() ((void)0)
#endif

// The owner frees what other threads gave back, with ratio_buf_free's checks: a stale, double
// or busy id is dropped (and counted in test builds). Every owner call runs it, in owned(), and
// close leaves `then` CLOSED.
static void take_returns(struct shared *d, struct returned *then) {
    if (!then && !__atomic_load_n(&table[d->slot].returns, __ATOMIC_RELAXED)) return;
    struct returned *r = __atomic_exchange_n(&table[d->slot].returns, then, __ATOMIC_ACQUIRE);
    while (r) {
        struct returned *next = r->next;
        if (free_lent(d, r->id)) DROPPED_RETURN();
        free(r);
        r = next;
    }
}

int ratio_buf_return(uint64_t id) {
    uint32_t slot = id >> 20 & (DRIVERS - 1);
    if (!(id >> 30)) return -RATIO_ENOENT;
    uint64_t owner = __atomic_load_n(&table[slot].owner, __ATOMIC_ACQUIRE);
    if (!owner) return -RATIO_EBADF;
    // Its owner frees it at once; it may read the generation, which only it can change.
    if (owner == self()) return ratio_buf_free((int64_t)((uint64_t)table[slot].generation << 32 | slot), id);
    struct returned *r = malloc(sizeof *r);
    if (!r) return -RATIO_ENOMEM;
    r->id = id;
    r->next = __atomic_load_n(&table[slot].returns, __ATOMIC_RELAXED);
    // Taking the whole stack at once makes this push ABA-free: a head seen again is a live one.
    for (;;) {
        if (r->next == CLOSED) {
            free(r);
            return -RATIO_EBADF;
        }
        if (__atomic_compare_exchange_n(&table[slot].returns, &r->next, r, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
    }
}

#ifdef RATIO_TEST_HOOKS
// Test builds only (sys/Makefile's driver_test): 0 makes drain cancel nothing, so an op that
// never completes shows its timeout.
int ratio_test_drain_cancels = 1;
#define DRAIN_CANCELS() __atomic_load_n(&ratio_test_drain_cancels, __ATOMIC_RELAXED)
// And 1 makes drain's own TIMEOUT refused, as when memory is out.
int ratio_test_drain_timer_fails = 0;
#define DRAIN_TIMER_FAILS() __atomic_load_n(&ratio_test_drain_timer_fails, __ATOMIC_RELAXED)
#else
#define DRAIN_CANCELS() 1
#define DRAIN_TIMER_FAILS() 0
#endif

// Pushes `op` (without data, or a TIMEOUT's), submitting the queue while it is full.
static int push_now(int64_t handle, struct shared *d, const struct ratio_op *op, const void *data, size_t len) {
    int r;
    while ((r = push(d, op, data, len, 0)) == -RATIO_EBUSY) ratio_driver_wait(handle, 0);
    return r;
}

int ratio_driver_drain(int64_t handle, int32_t timeout_ms) {
    struct shared *d = owned(handle);
    if (!d) return -RATIO_EBADF;
    // One cancel per op whose data the OS has: the caller pushes nothing while drain runs.
    for (size_t i = 0; i < d->held_cap && DRAIN_CANCELS(); i++) {
        struct ratio_op cancel = {.opcode = RATIO_CANCEL, .addr = d->held[i].user};
        int r = d->held[i].bytes && d->held[i].phase == IN_OS ? push_now(handle, d, &cancel, NULL, 0) : 0;
        if (r) return r;
    }
    // The deadline is a TIMEOUT of drain's own, keyed by a free held slot so it holds no op's
    // data; once nothing else is held it is cancelled, and taken like the rest.
    uint32_t timer = 1;
    while (timer < d->held_cap && d->held[timer].bytes) timer++;
    const int64_t span[2] = {timeout_ms / 1000, (int64_t)(timeout_ms % 1000) * 1000000};
    for (int timing = 0, cutting = 0;;) {
        // Take what the OS let go of; count what it still has, the timer apart.
        size_t left = 0;
        int expired = 0;
        for (uint32_t i = 0; i < d->held_cap; i++) {
            if (!d->held[i].bytes) continue;
            int mine = timing && i == timer;
            if (d->held[i].phase == FREED) {
                expired |= mine;
                ratio_driver_take(handle, d->held[i].user, NULL, 0);
            } else {
                left += !mine;
            }
        }
        int ticking = timing && timer < d->held_cap && d->held[timer].bytes;
        if (!left && !ticking) return 0;
        if (expired) return -RATIO_ETIME;
        struct ratio_op op = {.user = timer, .opcode = left ? RATIO_TIMEOUT : RATIO_CANCEL, .addr = timer};
        int r = 0;
        if (left && !timing && timeout_ms >= 0) r = DRAIN_TIMER_FAILS() ? -RATIO_ENOMEM : push_now(handle, d, &op, span, sizeof span), timing = r == 0;
        if (!left && !cutting) r = push_now(handle, d, &op, NULL, 0), cutting = r == 0;
        // Either refused: without its timer drain would wait past its deadline, without its
        // cancel for a timer that may never fire.
        if (r) return r;
        ratio_driver_wait(handle, 1);
        struct ratio_done done[64];
        while (ratio_driver_reap(handle, done, 64) == 64) {}
    }
}
