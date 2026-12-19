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
// Errors are negative errno values, as the kernel returns them.

#ifndef RATIO_DRIVER_H
#define RATIO_DRIVER_H

#include <stddef.h>
#include <stdint.h>

// The ABI's version: the major changes with any incompatible change, the minor
// with additions (CONTRACT.md, "Version").
#define RATIO_DRIVER_VERSION_MAJOR 1
#define RATIO_DRIVER_VERSION_MINOR 1

// The library's version, major << 16 | minor. A binding refuses a library
// whose major differs from the header's it was built against.
uint32_t ratio_driver_version(void);

// What to do, and which ratio_op fields and data each opcode reads. `data`
// is push's byte slice. Add an opcode as a row here and in uring.c's OPS.
enum ratio_opcode {
    RATIO_NOP = 0,       // -
    RATIO_READ = 1,      // fd, len (bytes to read), offset (-1 = current position); output
    RATIO_WRITE = 2,     // fd, data, offset (-1 = current position)
    RATIO_ACCEPT = 3,    // fd (listener); result is the new fd, or -EAGAIN at once if none waits
    RATIO_CONNECT = 4,   // fd, data (a sockaddr)
    RATIO_RECV = 5,      // fd, len (bytes to receive); output
    RATIO_SEND = 6,      // fd, data
    RATIO_CLOSE = 7,     // fd
    RATIO_TIMEOUT = 8,   // data (16 bytes: seconds, nanoseconds; i64 each); result is -ETIME when it fires
    RATIO_CANCEL = 9,    // addr (user value of the op to cancel; while an op with data holds it, that op)
    RATIO_READABLE = 10, // fd; completes when the fd has data or a connection waiting
    RATIO_OPCODES = 11,
};

// The most bytes one op may carry in or out.
#define RATIO_MAX_DATA (64u << 20)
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

// One completion: `result` is the syscall's return value, or -errno.
struct ratio_done {
    uint64_t user;
    int32_t result;
    uint32_t flags;
};

// Opens a driver for this thread with room for `entries` queued submissions.
// Returns its handle (>= 0) or -errno; -EMFILE also when its fds would land at or
// above 2^20, the kernel's default fd ceiling.
int64_t ratio_driver_open(uint32_t entries);

// Closes the ring, which cancels everything in flight. Returns 0 or -EBADF.
int ratio_driver_close(int64_t driver);

// Queues one op, copying `data` (input ops) or allocating `op->len` bytes
// (output ops). Returns 0, -EBUSY when the queue is full (call wait, then
// retry), -EEXIST if an op with data already holds this user's slot, or
// -EINVAL for an unknown opcode, bad sizes, a user the driver keeps, or data on user 0. -EBADF if
// op->fd is one of the driver's own (its ring or its notify eventfd), for any opcode,
// or for CLOSE, one of any live driver's.
int ratio_driver_push(int64_t driver, const struct ratio_op *op, const uint8_t *data, size_t data_len);

// Submits queued ops and blocks until at least `min_complete` completions
// are ready, or a notify arrives; a notify counts as one, so above 1 it ends the
// wait only with min_complete - 1 others. min_complete = 0 never blocks.
// Returns the number of ops submitted, or -errno (-EINTR is harmless).
int ratio_driver_wait(int64_t driver, uint32_t min_complete);

// Copies up to `cap` completions into `out` and returns how many, or -EBADF.
int ratio_driver_reap(int64_t driver, struct ratio_done *out, size_t cap);

// Frees the data of op `user`, whose completion was reaped, copying the bytes
// that arrived into `out` first: for an output op (READ, RECV), the first
// min(out_len, max(result, 0)) of its buffer; for any other, none. Never a byte
// the op's own OS call didn't write. Returns the bytes copied (0 for input ops
// or a NULL `out`), -ENOENT if `user` holds no data, or -EBUSY before its
// completion was reaped.
int ratio_driver_take(int64_t driver, uint64_t user, uint8_t *out, size_t out_len);

// Wakes the owning thread out of ratio_driver_wait. Returns 0 or -EBADF.
int ratio_driver_notify(int64_t driver);

// Blocking socket setup; no backend runs these asynchronously yet.
// `ip` and `port` are in host byte order. Return an fd or -errno.
int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog);
int ratio_tcp_socket(void);
// The port a socket is bound to, or -errno.
int ratio_local_port(int32_t fd);
// close(2), except it refuses with -EBADF an fd that a live driver owns. Returns 0 or -errno.
int ratio_close(int32_t fd);

#endif
