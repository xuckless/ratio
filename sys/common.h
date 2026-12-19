// The backend-independent half of the driver (CONTRACT.md §4-§7, §12): the handle table
// with generations and owner threads, the fd bitmap, the held table keyed by the low 32
// bits of a user, the size-class buffers, push's checks and take. common.c defines them;
// each backend (uring.c, kqueue.c) supplies the hooks at the bottom and its own wait and
// reap. Not part of the ABI: bindings see only driver.h.

#ifndef RATIO_COMMON_H
#define RATIO_COMMON_H

#include "driver.h"

// Where an op's bytes go, by opcode.
enum data {
    NO_DATA,   // none
    IN_LEN,    // input bytes
    IN_OFF,    // input bytes, a length the OS takes apart from the buffer (CONNECT's sockaddr)
    IN_TIME,   // exactly 16 input bytes: int64_t seconds, nanoseconds (TIMEOUT)
    OUT_LEN,   // output: a buffer of op->len bytes
    KEY,       // op->addr is a user value (CANCEL's target)
};

// What the contract says of each opcode, whatever the backend: where its bytes go and
// whether it closes op->fd. A new opcode is one row here, one in driver.h and one in
// each backend's own table.
extern const struct opcode {
    enum data data;
    int closes;
} OPCODES[RATIO_OPCODES];

// The user value the driver keeps for its own wake. reap never returns it, and push
// refuses it.
#define NOTIFY_USER UINT64_MAX
// [uring]: an op with data goes to the kernel with this bit set in its user value, so its
// own completion is told apart from another op's with the same user. Every backend
// refuses the users it makes, so a binding runs on all (CONTRACT.md §7).
#define DATA_TAG (UINT64_C(1) << 31)
// [uring]: the user of the cancel a CLOSE queues ahead of itself; reap drops its completion.
// User 0 tagged: push refuses tagged users, and user 0 holds no data, so no op of a
// binding's has it in the kernel and no held slot is its.
#define CUT_USER DATA_TAG
#define TAGGED(user) (((user) & DATA_TAG) && ((uint32_t)(user) & ~(uint32_t)DATA_TAG) < RATIO_MAX_HELD)

// Op buffers come in size classes: class k holds 2^(MIN_SHIFT + k) bytes, up to
// RATIO_MAX_DATA. take keeps up to SPARE_BYTES of them per driver for push to reuse,
// which saves a malloc and a free per op. Only ops already reaped give theirs back.
#define MIN_SHIFT 6
#define CLASSES 21
#define SPARE_BYTES (4u << 20)

// The bytes of one op with data, until take frees them. Indexed by the low 32 bits of
// the op's user value.
struct held {
    uint64_t user;
    uint8_t *bytes; // NULL: the slot is free
    size_t len;
    int output;     // take copies bytes out
    int reaped;     // axiom: take frees only after the OS is done
    int32_t result; // the op's result, once reaped: an output op's count of arrived bytes
    uint32_t op;    // the backend's own name for the op holding the bytes, if it needs one
};

// The part of every backend's driver that common.c keeps. Each backend's
// `struct ratio_driver` begins with it, so a pointer to one is a pointer to the other.
struct shared {
    int fds[2]; // the driver's own fds, in the bitmap; a backend with one gives it twice
    struct held *held;
    size_t held_cap;
    // Freed buffers by size class, linked through their first bytes, for push to reuse.
    void *spare[CLASSES];
    size_t spare_bytes;
};

// Take and release `table_lock`, the process-wide lock over the handle table and the fd
// bitmap.
void lock_table(void);
void unlock_table(void);

// Under `table_lock`: whether `fd` belongs to a live driver.
int any_driver_fd(int fd);

// Under `table_lock`: marks an fd the backend keeps for the whole process, not one driver's
// (IOCP's shared completion port and AFD device), so CLOSE and ratio_close refuse it for
// good. At most two.
void keep_driver_fd(int fd);

// axiom: a driver for this handle owned by the calling thread, or NULL.
struct shared *owned(int64_t handle);

// Records that the completion of the op with data under `user` was reaped with `result`,
// so take may free its bytes. Backends call it only for that op's own completion.
void reaped(struct shared *d, uint64_t user, int32_t result);

// The native error `e` (errno), as -RATIO_E* (posix.c).
int error_of(int e);

// ---- Each backend defines these. -------------------------------------------------------

// Under `table_lock`: a new driver for at least `entries` queued ops with its fds in
// fds[], zeroed but for its own fields, or NULL with -RATIO_E* in *err.
struct shared *backend_open(uint32_t entries, int *err);
// Under `table_lock`: closes the driver's fds and frees it. common.c has already freed the
// spare buffers and the held table, not the held bytes (CONTRACT.md §11).
void backend_close(struct shared *d);
// Under `table_lock`: ends the owner's current or next wait. 0 or -RATIO_E*.
int backend_notify(struct shared *d);
// Whether `op`, checked by push, fits: 0, -RATIO_EBUSY (queue full) or -RATIO_ENOMEM.
// Changes nothing a binding can see.
int backend_room(struct shared *d, const struct ratio_op *op);
// Queues `op`, which push has checked and backend_room made room for. `held` is its slot,
// with the bytes, or NULL for an op without data.
void backend_queue(struct shared *d, const struct ratio_op *op, struct held *held);

#endif
