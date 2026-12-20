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
    IN_PEER,   // input: exactly a ratio_addr, held as the OS's sockaddr, whose length the OS
               // takes apart from the buffer (CONNECT)
    IN_MSG,    // input: the payload, then a ratio_addr; held as a head, then the payload (SENDTO)
    OUT_MSG,   // output: a head, then a buffer of op->len bytes (RECVFROM)
    IN_META,   // input: the payload, then a ratio_dgram; held as a struct mhead, then the payload (SENDMSG)
    OUT_META,  // output: a struct mhead, then a buffer of op->len bytes (RECVMSG)
    IN_TIME,   // exactly 16 input bytes: int64_t seconds, nanoseconds (TIMEOUT)
    OUT_LEN,   // output: a buffer of op->len bytes
    IN_PATH,   // input: a path ending in its only NUL, and op->len its RATIO_O_* flags (OPENAT)
    OUT_STAT,  // output: STAT_ROOM bytes, for the OS's own stat; reaped as a struct ratio_stat (STATX)
    KEY,       // op->addr is a user value (CANCEL's target)
};

// What the contract says of each opcode, whatever the backend: where its bytes go, whether
// it closes op->fd, how many bytes take_msg reports of it (a ratio_msg: the flags, RECVFROM's
// sender too; a ratio_dgram; 0: none), and how many bytes of head its held data begins with,
// before the payload. A new opcode is one row here, one in driver.h and one in each backend's
// own table.
extern const struct opcode {
    enum data data;
    int closes;
    uint32_t reports;
    uint32_t head;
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

// The start of the held bytes of an op with a peer (SENDTO, RECVFROM), before its payload:
// the peer as the OS's sockaddr, and room for the backend's own records of the call, which
// must stay put while the OS has the op. Backends write `addr_len` of a RECVFROM by the
// time its completion is reaped; take_msg reads it.
struct head {
    _Alignas(16) uint8_t addr[128]; // a sockaddr: SENDTO's destination, RECVFROM's sender
    int32_t addr_len;               // its length; RECVFROM: the room, then the sender's
    _Alignas(16) uint8_t os[112];   // uring, kqueue: a msghdr and an iovec; iocp: unused
};
_Static_assert(sizeof(struct head) == RATIO_MAX_DATA - RATIO_MAX_DATAGRAM, "a head is what a datagram op gives up");

// The held head of SENDMSG and RECVMSG: a head, and the control messages (cmsgs) that carry a
// datagram's metadata, in the OS's layout. SENDMSG's are built at push (to_control); a RECVMSG's
// room is CONTROL bytes, and backends write what the OS filled in back into `control_len` by the
// time its completion is reaped, for take_msg (from_control).
#define CONTROL 240
struct mhead {
    struct head head;
    uint32_t control_len;
    _Alignas(16) uint8_t control[CONTROL];
};
_Static_assert(sizeof(struct mhead) == RATIO_MAX_DATA - RATIO_MAX_DATAGRAM_MSG, "an mhead is what SENDMSG gives up");

// SENDMSG's metadata as the OS's control messages, in `control` (CONTROL bytes) with their length
// in *len, for `payload` bytes: 0, -RATIO_EOPNOTSUPP (what the OS can't send: GSO, a TOS or a
// source), -RATIO_EINVAL (a segment above 65535, a source of another family than INET or INET6).
// And back: a RECVMSG's control messages of `len` bytes into `dgram`'s segment, tos, local and
// ifindex. socket.c, for every backend.
int to_control(const struct ratio_dgram *dgram, size_t payload, uint8_t *control, uint32_t *len);
void from_control(const uint8_t *control, uint32_t len, struct ratio_dgram *dgram);

// `ratio`, a struct ratio_addr of `ratio_len` bytes, as the OS's sockaddr in `addr` (128
// bytes) with its length in *len: 0, -RATIO_EAFNOSUPPORT or -RATIO_EINVAL. And back, for a
// sockaddr of `len` bytes, into a whole struct ratio_addr. socket.c, for every backend.
int to_sockaddr(const void *ratio, size_t ratio_len, void *addr, int32_t *len);
void from_sockaddr(const void *addr, int32_t len, struct ratio_addr *ratio);

// STATX's held room: the OS's stat (Linux's struct statx, 256 bytes) goes there, and its struct
// ratio_stat over its start once reaped.
#define STAT_ROOM 256u

// The file ops on POSIX, for the readiness backends (epoll, kqueue), blocking: OPENAT of the path
// in `bytes` with RATIO_O_* `flags` and the mode in `offset`, FSYNC of fd with `flags`, STATX of fd
// into `bytes` (STAT_ROOM), FTRUNCATE of fd to `offset`. Their result. And the RATIO_O_* flags
// push let through, as open(2)'s (close-on-exec), for io_uring's OPENAT too. posix.c.
int32_t file_op(uint32_t opcode, int fd, uint8_t *bytes, uint64_t flags, uint64_t offset);
int open_flags(uint64_t flags);

// Op buffers come in size classes: class k holds 2^(MIN_SHIFT + k) bytes, up to
// RATIO_MAX_DATA. take keeps up to SPARE_BYTES of them per driver for push to reuse,
// which saves a malloc and a free per op. Only ops already reaped give theirs back.
#define MIN_SHIFT 6
#define CLASSES 21
#define SPARE_BYTES (4u << 20)

// An op with data's held bytes: the OS has them (IN_OS); its completion was reaped but the OS
// still reads them (NOTIFYING: a SEND_ZC until its notification); or the OS let go (FREED),
// so take may free them.
enum hold { IN_OS, NOTIFYING, FREED };

// The bytes of one op with data, until take frees them. Indexed by the low 32 bits of
// the op's user value.
struct held {
    uint64_t user;
    uint8_t *bytes; // NULL: the slot is free
    size_t len;
    int output;     // take copies bytes out
    uint32_t msg;   // the bytes begin with a head of this many bytes: struct head (SENDTO, RECVFROM),
                    // struct mhead (SENDMSG, RECVMSG), or 0
    enum hold phase; // axiom: take frees only once the OS is done (FREED)
    int32_t result; // the op's result, once reaped: an output op's count of arrived bytes
    uint32_t op;    // the backend's own name for the op holding the bytes, if it needs one
    uint32_t lent;  // the bytes are lent buffer `lent - 1` (push_buf), or 0: the driver's own
    uint32_t opcode;
    uint32_t flags; // RATIO_MSG_* of an op that reports them, from reaped
    // [uring] a SEND_ZC's notifications still to come: +1 for each CQE with IORING_CQE_F_MORE,
    // -1 for each notification, whichever comes first, so the bytes are freed only at 0.
    int32_t notifs;
};

// A lent buffer's life (CONTRACT.md §6, "Lent buffers"): UNLENT entries are free and linked
// through `next`; a LENT one is the caller's to read and write; a HELD one is op `user`'s, in
// its held slot, until take or take_buf makes it LENT again. Whether the OS still has a HELD
// one is its held slot's business, not the entry's.
enum lent_phase { UNLENT, LENT, HELD };
struct lent {
    uint8_t *bytes;
    size_t size;     // what the caller may use
    uint64_t serial; // the top of its id
    uint64_t user;   // HELD: the op's
    uint32_t next;   // UNLENT: the next free entry, or LENT_NONE
    enum lent_phase phase;
};
#define LENT_NONE UINT32_MAX
// A lent buffer's id: serial << 30 | the driver's handle slot << 20 | its entry, never 0. The
// slot makes every other live driver's ids miss; serials go on across a slot's opens, so a
// closed driver's ids miss too, until 2^34 - 1 more buffers were lent on that slot.
#define LENT_SERIALS ((UINT64_C(1) << 34) - 1)

// The part of every backend's driver that common.c keeps. Each backend's
// `struct ratio_driver` begins with it, so a pointer to one is a pointer to the other.
struct shared {
    int fds[2]; // the driver's own fds, in the bitmap; a backend with one gives it twice
    struct held *held;
    size_t held_cap;
    // Freed buffers by size class, linked through their first bytes, for push to reuse.
    void *spare[CLASSES];
    size_t spare_bytes;
    // Lent buffers by entry, and the head of the UNLENT ones' list.
    struct lent *lent;
    size_t lent_cap;
    uint32_t lent_free;
    uint32_t slot;        // the handle's slot, in every lent id
    uint64_t lent_serial; // the last lent id's serial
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

// The held slot of the op with data under exactly `user`, or NULL.
struct held *held_of(struct shared *d, uint64_t user);

// Records that the completion of the op with data under `user` was reaped with `result`
// and, for an op that reports them, `flags` (RATIO_MSG_TRUNC),
// so take may free its bytes. Backends call it only for that op's own completion. Gives
// its held slot, or NULL if none holds `user`.
struct held *reaped(struct shared *d, uint64_t user, int32_t result, uint32_t flags);

// The native error `e` (errno), as -RATIO_E* (posix.c).
int error_of(int e);

// ---- Each backend defines these. -------------------------------------------------------

// Whether the OS's sockets are ready to use: [iocp] Winsock started; elsewhere always.
int sockets_ready(void);
// Whether the backend's SEND_ZC always copies (kqueue, iocp: it is SEND), so reaped flags
// every one RATIO_MSG_COPIED. [uring]: 0; reap flags those it sent again as a SEND.
extern const int ZC_COPIES;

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
