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
#define TAGGED(user) ((uint32_t)(user) >= DATA_TAG && (uint32_t)(user) < DATA_TAG + RATIO_MAX_HELD)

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
/*@ requires \valid_read(dgram) && \valid(control + (0 .. CONTROL - 1)) && \valid(len);
    requires \separated(control + (0 .. CONTROL - 1), len);
    assigns control[0 .. CONTROL - 1], *len;
    ensures \result == 0 || \result == -RATIO_EOPNOTSUPP || \result == -RATIO_EINVAL;
    ensures \result == 0 ==> *len <= CONTROL;
*/
int to_control(const struct ratio_dgram *dgram, size_t payload, uint8_t *control, uint32_t *len);
/*@ requires \valid_read(control + (0 .. CONTROL - 1)) && \valid(dgram);
    assigns *dgram;
*/
void from_control(const uint8_t *control, uint32_t len, struct ratio_dgram *dgram);

// The longest Unix socket path the OS takes, with no NUL: sockaddr_un's sun_path (socket.c
// checks it).
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define UNIX_PATH 104u
#else
#define UNIX_PATH 108u
#endif

// `ratio` as the OS's sockaddr in `addr` (128 bytes) with its length in *len: 0;
// -RATIO_EAFNOSUPPORT for a family that is no RATIO_AF_*, or NONE; -RATIO_EINVAL for a Unix
// path longer than UNIX_PATH. And back, for a sockaddr of `len` bytes, into a whole struct
// ratio_addr. socket.c, for every backend.
/*@ requires \valid_read(ratio);
    requires \valid((uint8_t *)addr + (0 .. 127)) && \valid(len);
    requires \separated((uint8_t *)addr + (0 .. 127), len);
    assigns ((uint8_t *)addr)[0 .. 127], *len;
    ensures \result == 0 || \result == -RATIO_EAFNOSUPPORT || \result == -RATIO_EINVAL;
    ensures \result == -RATIO_EAFNOSUPPORT <==> \old(ratio->family) == RATIO_AF_NONE || \old(ratio->family) > RATIO_AF_UNIX;
    ensures \result == -RATIO_EINVAL <==> \old(ratio->family) == RATIO_AF_UNIX && \old(ratio->len) > UNIX_PATH;
    ensures \result == 0 ==> 0 < *len <= 128;
*/
int to_sockaddr(const struct ratio_addr *ratio, void *addr, int32_t *len);
/*@ requires \valid_read((uint8_t *)addr + (0 .. 127)) && \valid(ratio);
    assigns *ratio;
    ensures ratio->family <= RATIO_AF_UNIX && ratio->len <= UNIX_PATH;
*/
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
// RATIO_MAX_DATA. take keeps up to SPARE_BYTES of them per driver, and up to SPARES of each
// class, for push to reuse, which saves a malloc and a free per op. Only ops already reaped
// give theirs back.
#define MIN_SHIFT 6
#define CLASSES 21
#define SPARE_BYTES (4u << 20)
#define SPARES 256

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
    uint32_t class; // the driver's own: their pool class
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
    uint32_t class;  // the bytes' pool class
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
    // Freed buffers by size class, a stack each, for push to reuse.
    uint8_t *spare[CLASSES * SPARES]; // class k's from k * SPARES
    uint32_t spares[CLASSES];
    size_t spare_bytes;
    // Lent buffers by entry, and the head of the UNLENT ones' list.
    struct lent *lent;
    size_t lent_cap;
    uint32_t lent_free;
    uint32_t slot;        // the handle's slot, in every lent id
    uint64_t lent_serial; // the last lent id's serial
};

// The handle table's size: at most this many drivers at once, and a slot fits 10 bits of a
// lent id.
#define DRIVERS 1024

#ifdef __FRAMAC__
#include "proof/proof.h"
#endif

// Held slot i and lent entry i of driver d, as macros, not predicates: inline, each states
// its entry's value read from memory, which is the term a prover matches a write against.
#define held_ok(d, i) held_val((d)->held[i], i, d, (d)->held, (d)->held_cap, (d)->lent, (d)->lent_cap)
#define spare_ok(d, k, j) spare_val((d)->spare[j], k, d, (d)->held, (d)->held_cap, (d)->lent, (d)->lent_cap)
#define lent_ok(d, i) lent_val((d)->lent[i], d, (d)->held, (d)->held_cap, (d)->lent, (d)->lent_cap)

// A lent buffer is HELD exactly while the slot of op `user` names it: each names the other,
// so no two slots share a lent buffer, and release can give one back (LENT) knowing no
// other op has it.
#define lent_linked(d, i) ((d)->held[i].bytes != \null && (d)->held[i].lent != 0 ==> \
    (d)->lent[(d)->held[i].lent - 1].phase == HELD && (d)->lent[(d)->held[i].lent - 1].user == (d)->held[i].user)
#define held_linked(d, k) ((d)->lent[k].phase == HELD ==> (uint32_t)(d)->lent[k].user < (d)->held_cap && \
    (d)->held[(uint32_t)(d)->lent[k].user].bytes != \null && (d)->held[(uint32_t)(d)->lent[k].user].user == (d)->lent[k].user && \
    (d)->held[(uint32_t)(d)->lent[k].user].lent == k + 1)
// The free list's head is UNLENT, so lend never hands out an entry that is lent.
#define free_head(d) ((d)->lent_free == LENT_NONE || (d)->lent[(d)->lent_free].phase == UNLENT)
/*@ // What every function of common.c keeps true of a driver (docs/DRIVER_PROOFS.md). The
    // per-entry predicates take an entry's value and the table's place, not memory, so a
    // write elsewhere keeps them by congruence.

    // `n` bytes at `p` that the driver may write: none of them is the driver's struct `d`,
    // its held table (`hc` at `hb`) or its lent table (`lc` at `lb`).
    predicate buf_in(uint8_t *p, integer n, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        \valid(p + (0 .. n - 1)) &&
        (n > 0 ==> \base_addr(p) != \base_addr(d) && \base_addr(p) != \base_addr(hb) && \base_addr(p) != \base_addr(lb)) &&
        \separated(p + (0 .. n - 1), d) &&
        \separated(p + (0 .. n - 1), hb + (0 .. hc - 1)) &&
        \separated(p + (0 .. n - 1), lb + (0 .. lc - 1));

    // The bytes an op with data holds: its opcode's head first (OPCODES[].head), then len.
    logic integer held_size(struct held h) = h.len + h.msg;

    // A whole block of pool class k from malloc: what the pool gives and takes back, so a buffer
    // goes back to the class it came from.
    predicate block(uint8_t *p, integer k) =
        0 <= k < CLASSES && \offset(p) == 0 && \block_length(p) == 1 << (MIN_SHIFT + k);

    // Held slot i: free, or op `user`'s, with its user's low 32 bits as its index and its
    // bytes the driver's to write: its own, or lent buffer `lent - 1`'s.
    predicate held_val(struct held h, integer i, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        h.bytes != \null ==>
            (uint32_t)h.user == i &&
            h.opcode < RATIO_OPCODES &&
            (h.phase == IN_OS || h.phase == NOTIFYING || h.phase == FREED) &&
            h.len <= RATIO_MAX_DATA &&
            h.msg == OPCODES[h.opcode].head &&
            h.len + h.msg <= RATIO_MAX_DATA &&
            h.lent <= lc &&
            (h.lent != 0 ==> h.msg == 0) &&
            (h.lent == 0 ==> block(h.bytes, h.class) && held_size(h) <= \block_length(h.bytes) &&
                buf_in(h.bytes, \block_length(h.bytes), d, hb, hc, lb, lc)) &&
            buf_in(h.bytes, held_size(h), d, hb, hc, lb, lc);

    // Lent entry: UNLENT and linked to an entry or none, or lent under a serial in
    // 1 ..= LENT_SERIALS with its bytes.
    predicate lent_val(struct lent l, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        (l.phase == UNLENT || l.phase == LENT || l.phase == HELD) &&
        (l.phase == UNLENT ==> l.next == LENT_NONE || l.next < lc) &&
        (l.phase != UNLENT ==>
            1 <= l.serial <= LENT_SERIALS && l.size <= RATIO_MAX_DATA && block(l.bytes, l.class) &&
            l.size <= \block_length(l.bytes) && buf_in(l.bytes, l.size, d, hb, hc, lb, lc) &&
            buf_in(l.bytes, \block_length(l.bytes), d, hb, hc, lb, lc));

    predicate buf_ok(struct shared *d, uint8_t *p, integer n) =
        buf_in(p, n, d, d->held, d->held_cap, d->lent, d->lent_cap);

    predicate holds(struct shared *d, uint64_t user) =
        (uint32_t)user < d->held_cap && d->held[(uint32_t)user].bytes != \null && d->held[(uint32_t)user].user == user;

    // SHARED_OK's part with no quantifier.
    predicate shape(struct shared *d) =
        \valid(d) &&
        d->held_cap <= 2 * RATIO_MAX_HELD && d->lent_cap <= RATIO_MAX_HELD &&
        \valid(d->held + (0 .. d->held_cap - 1)) && \valid(d->lent + (0 .. d->lent_cap - 1)) &&
        \separated(d, d->held + (0 .. d->held_cap - 1), d->lent + (0 .. d->lent_cap - 1)) &&
        \base_addr(d) != \base_addr(d->held) && \base_addr(d) != \base_addr(d->lent) &&
        (d->held_cap > 0 && d->lent_cap > 0 ==> \base_addr(d->held) != \base_addr(d->lent)) &&
        d->slot < DRIVERS && d->lent_serial <= LENT_SERIALS &&
        (d->lent_free == LENT_NONE || d->lent_free < d->lent_cap);

    // Spare buffer j, of class k: a whole block of that class, the driver's to write.
    predicate spare_val(uint8_t *p, integer k, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        block(p, k) && buf_in(p, \block_length(p), d, hb, hc, lb, lc);
*/
// What every function of common.c keeps true of a driver: its shape, each entry, and the links
// between them. A macro, so each part is a hypothesis of its own, with no definition to unfold.
#define SHARED_OK(d) (shape(d) && (\forall integer i_; 0 <= i_ < (d)->held_cap ==> held_ok(d, i_)) && \
                      (\forall integer i_; 0 <= i_ < (d)->lent_cap ==> lent_ok(d, i_)) && \
                      (\forall integer i_; 0 <= i_ < (d)->held_cap ==> lent_linked(d, i_)) && \
                      (\forall integer i_; 0 <= i_ < (d)->lent_cap ==> held_linked(d, i_)) && \
                      free_head(d) && \
                      (\forall integer k_; 0 <= k_ < CLASSES ==> (d)->spares[k_] <= SPARES) && \
                      (\forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + (d)->spares[k_] ==> spare_ok(d, k_, j_)))
/*@

    // Caller memory of `n` bytes at `p`: none of the driver's struct or tables.
    predicate theirs(struct shared *d, uint8_t *p, integer n) =
        \separated(p + (0 .. n - 1), d) &&
        \separated(p + (0 .. n - 1), d->held + (0 .. d->held_cap - 1)) &&
        \separated(p + (0 .. n - 1), d->lent + (0 .. d->lent_cap - 1));
*/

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
/*@ requires SHARED_OK(d);
    assigns \nothing;
    ensures holds(d, user) ? \result == &d->held[(uint32_t)user] : \result == \null;
*/
struct held *held_of(struct shared *d, uint64_t user);

// Records that the completion of the op with data under `user` was reaped with `result`
// and, for an op that reports them, `flags` (RATIO_MSG_TRUNC),
// so take may free its bytes. Backends call it only for that op's own completion. Gives
// its held slot, or NULL if none holds `user`.
/*@ requires SHARED_OK(d);
    assigns d->held[(uint32_t)user].phase, d->held[(uint32_t)user].result, d->held[(uint32_t)user].flags;
    ensures SHARED_OK(d);
    ensures holds(d, user) ? \result == &d->held[(uint32_t)user] : \result == \null;
    ensures holds(d, user) ==> \result->phase == FREED && \result->result == result;
    ensures holds(d, user) ==> \result->flags == flags || \result->flags == (flags | RATIO_MSG_COPIED);
*/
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
