// ratio driver ABI: completion-based I/O, one driver per worker thread.
//
// This is the portability seam, and a standalone C library (libratio_driver)
// that async runtimes in any language can build on. io_uring implements it
// natively (uring.c); kqueue and IOCP backends implement the same functions
// later. Rattle code sees only this file, so backends never leak into the
// runtime. CONTRACT.md is the full specification: what every backend must do
// and what every binding may rely on.
//
// Every function is safe at any arguments, on any thread, at any time, and
// touches only the bytes its arguments point to, during the call. Rattle
// takes these as axioms, so this is a contract, not a guideline:
// - A driver is an integer handle, not a pointer. A stale or made-up handle
//   gives -EBADF.
// - Only the thread that opened a driver may push, wait, reap, take or close
//   it; any other gets -EBADF, also one that starts after the owner exits.
//   notify works from any thread, even racing a close. An owner that exits
//   without closing its driver leaks it until the process exits.
// - The driver owns all memory the kernel reads or writes. push copies input
//   bytes in; take copies output bytes out, only after the op's completion
//   was reaped, and only the bytes the op received. Ops still in flight at
//   close leak their buffers, since closing a ring doesn't wait for the
//   kernel to let go of them.
//
// Errors are negative RATIO_E* values (below), the same on every OS: each
// backend maps its native errors to them. -EBADF in these comments means
// -RATIO_EBADF, and so on.

#ifndef RATIO_DRIVER_H
#define RATIO_DRIVER_H

#include <stddef.h>
#include <stdint.h>

// The ABI's version: the major changes with any incompatible change, the minor
// with additions (CONTRACT.md, "Version").
#define RATIO_DRIVER_VERSION_MAJOR 2
#define RATIO_DRIVER_VERSION_MINOR 6

// Every error the driver gives, negated, and every op result's error. The
// values are Linux's (asm-generic), so the io_uring backend passes the
// kernel's through unchanged; other backends translate theirs, and give
// RATIO_EIO for a native error with no row here. A row is name, value.
#define RATIO_ERRORS(X)            \
    X(EPERM, 1)                    \
    X(ENOENT, 2)                   \
    X(EINTR, 4)                    \
    X(EIO, 5)                      \
    X(EBADF, 9)                    \
    X(EAGAIN, 11)                  \
    X(ENOMEM, 12)                  \
    X(EACCES, 13)                  \
    X(EBUSY, 16)                   \
    X(EEXIST, 17)                  \
    X(ENOTDIR, 20)                 \
    X(EISDIR, 21)                  \
    X(EINVAL, 22)                  \
    X(ENFILE, 23)                  \
    X(EMFILE, 24)                  \
    X(EFBIG, 27)                   \
    X(ENOSPC, 28)                  \
    X(ESPIPE, 29)                  \
    X(EROFS, 30)                   \
    X(EPIPE, 32)                   \
    X(ENAMETOOLONG, 36)            \
    X(ENOSYS, 38)                  \
    X(ELOOP, 40)                   \
    X(ETIME, 62)                   \
    X(ENOTSOCK, 88)                \
    X(EDESTADDRREQ, 89)            \
    X(EMSGSIZE, 90)                \
    X(ENOPROTOOPT, 92)             \
    X(EOPNOTSUPP, 95)              \
    X(EAFNOSUPPORT, 97)            \
    X(EADDRINUSE, 98)              \
    X(EADDRNOTAVAIL, 99)           \
    X(ENETDOWN, 100)               \
    X(ENETUNREACH, 101)            \
    X(ECONNABORTED, 103)           \
    X(ECONNRESET, 104)             \
    X(ENOBUFS, 105)                \
    X(EISCONN, 106)                \
    X(ENOTCONN, 107)               \
    X(ETIMEDOUT, 110)              \
    X(ECONNREFUSED, 111)           \
    X(EHOSTUNREACH, 113)           \
    X(EALREADY, 114)               \
    X(EINPROGRESS, 115)            \
    X(ECANCELED, 125)

#define RATIO_ERROR_VALUE(name, value) RATIO_##name = value,
enum ratio_error { RATIO_ERRORS(RATIO_ERROR_VALUE) };
#undef RATIO_ERROR_VALUE

// The library's version, major << 16 | minor. A binding refuses a library
// whose major differs from the header's it was built against.
uint32_t ratio_driver_version(void);

// What to do, and which ratio_op fields and data each opcode reads. `data`
// is push's byte slice; "an address" is a struct ratio_addr (below), never an OS
// sockaddr. Add an opcode as a row here and in each backend's table.
enum ratio_opcode {
    RATIO_NOP = 0,       // -
    RATIO_READ = 1,      // fd, len (bytes to read), offset (-1 = current position); output
    RATIO_WRITE = 2,     // fd, data, offset (-1 = current position)
    RATIO_ACCEPT = 3,    // fd (listener); result is the new fd, or -EAGAIN at once if none waits
    RATIO_CONNECT = 4,   // fd, data (exactly an address)
    RATIO_RECV = 5,      // fd, len (bytes to receive); output
    RATIO_SEND = 6,      // fd, data
    RATIO_CLOSE = 7,     // fd
    RATIO_TIMEOUT = 8,   // data (16 bytes: seconds, nanoseconds; i64 each); result is -ETIME when it fires
    RATIO_CANCEL = 9,    // addr (user value of the op to cancel; while an op with data holds it, that op)
    RATIO_READABLE = 10, // fd; completes when the fd has data or a connection waiting
    RATIO_SENDTO = 11,   // fd, data (the datagram's bytes, then an address: the destination)
    RATIO_RECVFROM = 12, // fd, len (bytes to receive); output, and the sender, for take_msg
    RATIO_SEND_ZC = 13,  // fd, data: SEND, from the driver's buffer without the OS's copy where it can
                         // (io_uring); take frees the data only after the OS's notification. Pays
                         // off for sends of 64 KB and up (CONTRACT.md §8). Where the OS can't pin
                         // the pages it is a plain SEND, and take_msg says RATIO_MSG_COPIED
    RATIO_RECV_DGRAM = 14, // fd, len: RECV of one datagram on a datagram socket; take_msg says if
                           // it was cut (RATIO_MSG_TRUNC), with no sender. Not for stream sockets
    RATIO_SENDMSG = 15,  // fd, data (the bytes, then a struct ratio_dgram: destination, GSO segment, TOS,
                         // source address); one datagram, or with a segment many (2.3)
    RATIO_RECVMSG = 16,  // fd, len; output, and a struct ratio_dgram for take_msg: sender, GRO segment,
                         // TOS, local address, truncation (2.3)
    // Files (2.5). [iocp]: -EOPNOTSUPP, all four.
    RATIO_OPENAT = 17,    // data (a path, relative to the working directory, ending in its only NUL, at
                          // most RATIO_FILE_PATH_MAX bytes with it), len (RATIO_O_*), offset (the
                          // permission bits a CREATE gives); result is the new fd, close-on-exec, blocking
    RATIO_FSYNC = 18,     // fd, len (RATIO_FSYNC_DATA: the data alone, as fdatasync)
    RATIO_STATX = 19,     // fd; output, one struct ratio_stat (op->len is ignored); result is its size
    RATIO_FTRUNCATE = 20, // fd, offset (the new length)
    RATIO_OPCODES = 21,
};

// The most bytes one op may carry in or out. SENDTO and RECVFROM carry 256 fewer: the
// driver keeps the peer's address beside their bytes.
#define RATIO_MAX_DATA (64u << 20)
#define RATIO_MAX_DATAGRAM (RATIO_MAX_DATA - 256u)
// SENDMSG and RECVMSG carry 512 fewer: the driver keeps the address and the control messages.
#define RATIO_MAX_DATAGRAM_MSG (RATIO_MAX_DATA - 512u)

// OPENAT's path, its NUL included: Linux's PATH_MAX.
#define RATIO_FILE_PATH_MAX 4096u
// OPENAT's flags; push refuses others, a set with none of READ, WRITE, APPEND, and CREATE,
// TRUNCATE or EXCL without WRITE or APPEND.
#define RATIO_O_READ 1u
#define RATIO_O_WRITE 2u
#define RATIO_O_APPEND 4u   // every write at the end; writes too
#define RATIO_O_CREATE 8u   // makes the file if it is missing
#define RATIO_O_TRUNCATE 16u
#define RATIO_O_EXCL 32u    // makes the file, -EEXIST if it exists
// FSYNC's flag.
#define RATIO_FSYNC_DATA 1u
// What STATX gives of a file, the same on every OS: what a newer minor adds goes after.
struct ratio_stat {
    uint64_t size; // in bytes
};

// A socket address, the same on every OS: the driver converts it to and from the OS's
// sockaddr, so no sockaddr layout reaches a binding. Addresses cross the ABI as bytes
// with their length (push's data, the helpers' `addr, addr_len`), which must be exactly
// sizeof(struct ratio_addr) where one is read.
enum ratio_family {
    RATIO_AF_NONE = 0,  // none: an unnamed sender (a Unix socket that never bound)
    RATIO_AF_INET = 1,  // IPv4: bytes[0..4], port
    RATIO_AF_INET6 = 2, // IPv6: bytes[0..16], port, scope
    RATIO_AF_UNIX = 3,  // a Unix socket's path: bytes[0..len], no NUL; len 0 is unnamed
};
#define RATIO_PATH_MAX 108
struct ratio_addr {
    uint16_t family; // RATIO_AF_*
    uint16_t port;   // INET, INET6: host byte order
    uint32_t scope;  // INET6: the scope id (an interface index); else 0
    uint32_t len;    // UNIX: the path's length; else 0
    uint8_t bytes[RATIO_PATH_MAX];
};

// What take_msg gives of a RECVFROM, RECV_DGRAM or SEND_ZC besides its bytes (a RECVMSG: a
// struct ratio_dgram, below).
#define RATIO_MSG_TRUNC 1u  // the datagram was longer than the op's len: the rest is lost
#define RATIO_MSG_COPIED 2u // a SEND_ZC the OS sent from a copy: it couldn't pin the pages
                            // ([uring] -ENOMEM past RLIMIT_MEMLOCK), or has no zero copy
struct ratio_msg {
    struct ratio_addr from; // the sender; family RATIO_AF_NONE if unnamed, the op failed, or not a RECVFROM
    uint32_t flags;         // RATIO_MSG_*
    uint32_t reserved;      // 0
};

// A datagram's metadata (2.3), what SENDMSG reads after its bytes and take_msg gives of a RECVMSG
// (CONTRACT.md §8, "Datagram metadata"). Its first 128 bytes are a struct ratio_msg.
struct ratio_dgram {
    struct ratio_addr peer;  // SENDMSG: the destination, family NONE for a connected socket's peer;
                             // RECVMSG: the sender
    uint32_t flags;          // RECVMSG: RATIO_MSG_TRUNC; SENDMSG: ignored
    uint32_t segment;        // SENDMSG: GSO, the bytes are datagrams of `segment` bytes, the last may be
                             // shorter; 0 or at least the bytes: one datagram. RECVMSG: GRO, the bytes are
                             // datagrams of `segment` bytes coalesced (RATIO_OPT_GRO); 0: one datagram
    struct ratio_addr local; // SENDMSG: the source address (INET or INET6; port ignored), family NONE: the
                             // OS picks. RECVMSG: the address the datagram was sent to (RATIO_OPT_PKTINFO)
    uint32_t tos;            // the IPv4 TOS or IPv6 traffic class byte; ECN is its low 2 bits. SENDMSG:
                             // 0 sends the socket's own; RECVMSG: needs RATIO_OPT_RECV_TOS
    uint32_t ifindex;        // SENDMSG: the interface to send from, 0: any; RECVMSG: the one it came
                             // in on (RATIO_OPT_PKTINFO)
};

// Socket types for the helpers.
enum ratio_socktype {
    RATIO_SOCK_STREAM = 1,
    RATIO_SOCK_DGRAM = 2,
};
// Ops with data are keyed by `user`: its low 32 bits are below this. The driver
// keeps two kinds of user for itself, and push refuses them for any op: UINT64_MAX,
// and those whose low 32 bits are 2^31 plus a number below RATIO_MAX_HELD. Ops with
// data may not have user 0 either: that is the user of ops nobody waits for, and
// such an op's data would hold slot 0 against the op keyed there.
#define RATIO_MAX_HELD (1u << 20)

// One request. `user` comes back unchanged in its completion. `addr` is read
// only by CANCEL.
struct ratio_op {
    uint64_t user;
    uint64_t addr;
    uint64_t len;
    uint64_t offset;
    int32_t fd;
    uint32_t opcode;
};

// One completion: `result` is the syscall's return value, or -RATIO_E*.
struct ratio_done {
    uint64_t user;
    int32_t result;
    uint32_t flags;
};

// Opens a driver for this thread with room for `entries` queued submissions.
// Returns its handle (>= 0) or -RATIO_E*; -EMFILE also when its fds would land at or
// above 2^20, the kernel's default fd ceiling.
int64_t ratio_driver_open(uint32_t entries);

// Closes the ring, which cancels everything in flight. Returns 0 or -EBADF.
int ratio_driver_close(int64_t driver);

// Queues one op, copying `data` (input ops) or allocating `op->len` bytes
// (output ops). Returns 0, -EBUSY when the queue is full (call wait, then
// retry), -EEXIST if an op with data already holds this user's slot, or
// -EINVAL for an unknown opcode, bad sizes, a user the driver keeps, or data on user 0, or
// -EAFNOSUPPORT for an address whose family is no RATIO_AF_* (-EINVAL for a bad path). -EBADF if
// op->fd is one of the driver's own (its ring or its notify eventfd), for any opcode,
// or for CLOSE, one of any live driver's.
int ratio_driver_push(int64_t driver, const struct ratio_op *op, const uint8_t *data, size_t data_len);

// Submits queued ops and blocks until at least `min_complete` completions
// are ready, or a notify arrives; a notify counts as one, so above 1 it ends the
// wait only with min_complete - 1 others. min_complete = 0 never blocks.
// Returns the number of ops submitted, or -RATIO_E* (-EINTR is harmless).
int ratio_driver_wait(int64_t driver, uint32_t min_complete);

// wait, gathering completions (2.2): blocks until `min_complete` are ready, or until at least one
// is ready and `min_usec` has passed since the wait began, or until `max_ns` nanoseconds have
// passed (< 0: no bound; IOCP rounds it up to a millisecond). A notify counts as a completion, as
// in wait. So a completion, or a notify, is held at most `min_usec` past its arrival, and with
// none the wait ends by `max_ns`; it may end sooner (CONTRACT.md §9). min_usec = 0 waits for all
// min_complete, as wait does: wait(d, n) is wait_min(d, n, 0, -1). The time bound passing is no
// error. Returns as wait does.
int ratio_driver_wait_min(int64_t driver, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);

// A monotonic clock, in nanoseconds since some fixed point in the past (2.2): the one TIMEOUT and
// wait_min count on. For a runtime's own timers. Any thread.
uint64_t ratio_clock_ns(void);

// take, also giving a RECVFROM's sender and flags: for a RECVFROM, RECV_DGRAM or SEND_ZC, if `msg_len`
// is at least sizeof(struct ratio_msg), writes one struct ratio_msg to `msg` (all zero if the op
// failed; only a RECVFROM's names a sender); for a RECVMSG, if it is at least sizeof(struct
// ratio_dgram), one struct ratio_dgram. For any other op `msg` is left alone. take(d, u, out, n) is
// take_msg(d, u, out, n, NULL, 0).
int ratio_driver_take_msg(int64_t driver, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len);

// Copies up to `cap` completions into `out` and returns how many, or -EBADF.
int ratio_driver_reap(int64_t driver, struct ratio_done *out, size_t cap);

// Frees the data of op `user`, whose completion was reaped, copying the bytes
// that arrived into `out` first: for an output op (READ, RECV, RECVFROM), the first
// min(out_len, max(result, 0)) of its buffer; for any other, none. Never a byte
// the op's own OS call didn't write. Returns the bytes copied (0 for input ops
// or a NULL `out`), -ENOENT if `user` holds no data, or -EBUSY before its
// completion was reaped.
int ratio_driver_take(int64_t driver, uint64_t user, uint8_t *out, size_t out_len);

// Wakes the owning thread out of ratio_driver_wait. Returns 0 or -EBADF.
int ratio_driver_notify(int64_t driver);

// Cancels every op with data still in flight, then waits, reaps and takes until no data is
// held, so a following close leaks nothing (2.1). Reaps and drops every completion that comes
// meanwhile, of any op: call it to shut down, after the last push. `timeout_ms` < 0 waits as long
// as it takes. 0 when nothing is held; -ETIME when the time passed first (what is left stays
// held, and close leaks it as before); -EBADF; push's -ENOMEM.
int ratio_driver_drain(int64_t driver, int32_t timeout_ms);

// ---- Lent buffers (2.1) -----------------------------------------------------------------
// Zero copy, for a caller that keeps one rule: it touches a lent buffer only while it is
// LENT, never between pushing it and taking it back. The driver still owns every byte the OS
// can touch: it lends its own pooled buffers out, takes them back for an op, and never frees
// one the OS may still use. CONTRACT.md §6, "Lent buffers", has the states and which pointer
// is valid when. An id is never 0 and names one buffer of one driver: an id freed, made up,
// or another driver's gives -ENOENT, never another buffer. Closing the driver leaves its LENT
// buffers allocated (their pointers stay valid, on any thread, and are never freed: free them
// first); a HELD one goes as held data does.

// Lends a buffer of `len` bytes (at most RATIO_MAX_DATA): its id into *id, and its bytes,
// the caller's to read and write, into *ptr. 0, or -EBADF, -EINVAL (len; id or ptr NULL), -ENOMEM.
int ratio_buf_alloc(int64_t driver, size_t len, uint64_t *id, uint8_t **ptr);

// Returns a lent buffer to the driver, with the held data of its op if that was reaped and not
// taken. 0, or -EBADF, -ENOENT (no lent buffer has this id), -EBUSY (an op still has it).
int ratio_buf_free(int64_t driver, uint64_t id);

// ratio_buf_free from any thread, even racing close (2.4): the id names its driver. On the
// owner's thread it frees at once, with ratio_buf_free's results. Elsewhere it queues the id and
// returns 0; the owner frees it at its next call into the driver, with ratio_buf_free's checks,
// and drops a stale, doubly freed or busy id (CONTRACT.md §6, "Giving back from any thread").
// -ENOENT (id 0), -EBADF (no driver has the id's slot), -ENOMEM: the buffer stays lent.
int ratio_buf_return(uint64_t id);

// push, with the op's bytes in lent buffer `id` instead of copied in: an input op sends its
// first `len` bytes; an output op receives up to `len` into it (op->len is ignored). For ops
// whose data is plain bytes: READ, WRITE, RECV, SEND. The buffer is the op's until take or
// take_buf gives it back. push's errors, and -EINVAL for another opcode; then -ENOENT (no lent
// buffer has this id), -EBUSY (an op has it), -EINVAL (len above the buffer's size).
int ratio_driver_push_buf(int64_t driver, const struct ratio_op *op, uint64_t id, size_t len);

// take without the copy: gives op `user`'s buffer back as a lent one, its id in *id, its bytes
// in *ptr and its size in *size, and returns the bytes that arrived, as take counts them. An op
// pushed with push_buf gives its own buffer and id back; another READ, WRITE, RECV or SEND
// lends out the driver's buffer under a new id (its size is the op's len). take's errors, then
// -EINVAL (id, ptr or size NULL; an op whose data is not plain bytes), -ENOMEM.
int ratio_driver_take_buf(int64_t driver, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size);

// take_buf, also giving the flags as take_msg does: a RECV_DGRAM's RATIO_MSG_TRUNC, a SEND_ZC's
// RATIO_MSG_COPIED. take_buf(d, u, i, p, s) is take_buf_msg(d, u, i, p, s, NULL, 0).
int ratio_driver_take_buf_msg(int64_t driver, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg,
                              size_t msg_len);

// A lent buffer as a binding keeps it: the `ptr` and `size` that alloc or take_buf gave. A
// binding may put more after them in its own record.
struct ratio_lent {
    uint8_t *ptr;
    uint64_t size;
};
struct ratio_bytes {
    uint8_t *ptr;
    size_t len;
};
// `lent`'s bytes, {ptr, size}, or {a static non-null pointer, 0} for a NULL ptr. It reads only
// `lent` and touches no table, so it works on any thread. For bindings that can only make a
// slice of foreign memory through a call (Rattle: CONTRACT.md §6, "Leases"); C needs none.
struct ratio_bytes ratio_buf_bytes(const struct ratio_lent *lent);


// Blocking socket setup; no backend runs these asynchronously yet. Each socket is
// close-on-exec and blocking; IPv6 ones are IPV6_V6ONLY. `addr` is a struct ratio_addr of
// `addr_len` bytes. Return an fd, 0, or -RATIO_E*: -EAFNOSUPPORT for a family not
// RATIO_AF_*, or one the OS lacks (Unix datagrams on Windows); -EINVAL for a bad length.
// A stream socket listening on `addr` (TCP: SO_REUSEADDR but on Windows; Unix: the path,
// which must not exist).
int ratio_listen(const void *addr, size_t addr_len, int32_t backlog);
// ratio_listen with SO_REUSEPORT (2.6): several sockets listen on one TCP address, and the
// kernel spreads connections over them (Linux; FreeBSD's SO_REUSEPORT_LB). -EOPNOTSUPP where
// the OS doesn't balance (macOS, Windows) and for a Unix address.
int ratio_listen_shared(const void *addr, size_t addr_len, int32_t backlog);
// An unbound stream socket of `family`, for CONNECT.
int ratio_socket(uint32_t family);
// A datagram socket bound to `addr` (UDP, or Unix); a Unix address of length 0 binds nothing.
int ratio_bind_datagram(const void *addr, size_t addr_len);
// Sets a datagram socket's peer, at once: it then sends there with SEND, and receives only
// from there. 0 or -RATIO_E*.
int ratio_connect_datagram(int32_t fd, const void *addr, size_t addr_len);
// Writes the address `fd` is bound to as a struct ratio_addr. 0 or -RATIO_E*.
int ratio_local_addr(int32_t fd, void *addr, size_t addr_len);
// IPv4 TCP shorthands: `ip` and `port` in host byte order.
int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog);
int ratio_tcp_socket(void);
// Socket options for ratio_set_option (2.3), the same on every OS: each names the IPv4 or the
// IPv6 option by the socket's family. -EOPNOTSUPP where the OS has none (CONTRACT.md §9).
enum ratio_option {
    RATIO_OPT_GRO = 1,      // UDP_GRO: RECVMSG may coalesce datagrams (Linux)
    RATIO_OPT_RECV_TOS = 2, // IP_RECVTOS, IPV6_RECVTCLASS: RECVMSG gives each datagram's TOS (ECN)
    RATIO_OPT_PKTINFO = 3,  // IP_PKTINFO, IPV6_RECVPKTINFO: RECVMSG gives its local address
    RATIO_OPT_TOS = 4,      // IP_TOS, IPV6_TCLASS: the TOS of every datagram sent
    RATIO_OPT_RCVBUF = 5,   // SO_RCVBUF, in bytes
    RATIO_OPT_SNDBUF = 6,   // SO_SNDBUF, in bytes
    RATIO_OPT_INCOMING_CPU = 7, // SO_INCOMING_CPU (2.6, Linux): the CPU whose connections a shared listener prefers
};
// Sets option `option` of socket `fd` to `value`. 0 or -RATIO_E*: -EINVAL for an unknown option.
int ratio_set_option(int32_t fd, uint32_t option, int32_t value);
// The port a socket is bound to, or -RATIO_E*.
int ratio_local_port(int32_t fd);
// Pins the calling thread to the CPUs it may run on numbered `first` to `first + count - 1`
// in the order of its affinity mask (count 0: `first` to the last), and gives the CPU number
// of the first (2.6, Linux). -EINVAL if `first` is past the mask; -EOPNOTSUPP elsewhere.
int ratio_pin_thread(uint32_t first, uint32_t count);
// close(2), except it refuses with -EBADF an fd that a live driver owns. Returns 0 or -RATIO_E*.
int ratio_close(int32_t fd);

#endif
