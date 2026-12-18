// ratio driver ABI: completion-based I/O, one driver per worker thread.
//
// This is the portability seam. io_uring implements it natively (uring.c);
// kqueue and IOCP backends implement the same functions later. Rattle code
// sees only this file, so backends never leak into the runtime.
//
// Threading: every function except ratio_driver_notify is called only by the
// driver's owning thread. ratio_driver_notify may be called from any thread.
//
// Errors are negative errno values, as the kernel returns them.

#ifndef RATIO_DRIVER_H
#define RATIO_DRIVER_H

#include <stdint.h>

// What to do. Each opcode reads the ratio_op fields listed beside it, and
// fields pass to the kernel unchanged, so a backend maps opcodes by table.
// Memory that `addr` points to must stay valid until the op completes.
// Add an opcode as a row here and a row in uring.c's OP_TABLE.
enum ratio_opcode {
    RATIO_NOP = 0,     // -
    RATIO_READ = 1,    // fd, addr (buffer), len, offset (-1 = current position)
    RATIO_WRITE = 2,   // fd, addr (buffer), len, offset (-1 = current position)
    RATIO_ACCEPT = 3,  // fd (listener); result is the new fd, or -EAGAIN at once if none waits
    RATIO_CONNECT = 4, // fd, addr (sockaddr), offset (sockaddr length)
    RATIO_RECV = 5,    // fd, addr (buffer), len
    RATIO_SEND = 6,    // fd, addr (buffer), len
    RATIO_CLOSE = 7,   // fd
    RATIO_TIMEOUT = 8, // addr (struct ratio_timespec), len = 1; result is -ETIME when it fires
    RATIO_CANCEL = 9,  // addr (user value of the op to cancel)
    RATIO_READABLE = 10, // fd; completes when the fd has data or a connection waiting
    RATIO_OPCODES = 11,
};

// One request. `user` comes back unchanged in its completion.
struct ratio_op {
    uint64_t user;
    uint64_t addr;
    uint64_t len;
    uint64_t offset;
    int32_t fd;
    uint32_t opcode;
};

// A relative time, for RATIO_TIMEOUT.
struct ratio_timespec {
    int64_t sec;
    int64_t nsec;
};

// One completion: `result` is the syscall's return value, or -errno.
struct ratio_done {
    uint64_t user;
    int32_t result;
    uint32_t flags;
};

// Opaque per-thread driver.
struct ratio_driver;

// Creates a driver with room for `entries` in-flight submissions.
int ratio_driver_open(struct ratio_driver **out, uint32_t entries);
void ratio_driver_close(struct ratio_driver *driver);

// Queues one op. Returns 0, -EBUSY when the queue is full (call wait, then
// retry), or -EINVAL for an unknown opcode.
int ratio_driver_push(struct ratio_driver *driver, const struct ratio_op *op);

// Submits queued ops and blocks until at least `min_complete` completions
// are ready, or a notify arrives. min_complete = 0 never blocks.
// Returns the number of ops submitted, or -errno (-EINTR is harmless).
int ratio_driver_wait(struct ratio_driver *driver, uint32_t min_complete);

// Copies up to `cap` completions into `out` and returns how many.
uint32_t ratio_driver_reap(struct ratio_driver *driver, struct ratio_done *out, uint32_t cap);

// Wakes the owning thread out of ratio_driver_wait. Safe from any thread.
int ratio_driver_notify(struct ratio_driver *driver);

// Blocking socket setup; no backend runs these asynchronously yet.
// `ip` and `port` are in host byte order. Return an fd or -errno.
int ratio_tcp_listen(uint32_t ip, uint16_t port, int32_t backlog);
int ratio_tcp_socket(void);
// Writes an IPv4 sockaddr for CONNECT into `out` (16 bytes). Returns its length.
uint32_t ratio_sockaddr_v4(uint8_t *out, uint32_t ip, uint16_t port);
// The port a socket is bound to, or -errno.
int ratio_local_port(int32_t fd);

#endif
