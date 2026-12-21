# The ratio driver contract

This is what every backend of `driver.h` must do and what every binding may rely on, in any language. It is derived from `driver.h`, `uring.c` (the io_uring backend, the first), `driver_test.c`, `driver_fuzz.c` and the history of those files. Where `uring.c` was the only definition, this file says what it does, and every other backend does the same. `common.c` holds what every backend shares (handles, held data, buffers, push's checks, take) and `posix.c` what the POSIX backends share (errors, `ratio_close`, the socket helpers); `kqueue.c` is the macOS and FreeBSD backend, `iocp.c` the Windows one.

Marks used below:

- **[uring]** how the io_uring backend meets a rule, or a detail only it has. A binding must not rely on it.
- **[kqueue]**, **[epoll]**, **[iocp]** how the readiness backends (`kqueue.c`, and `epoll.c` on Linux where io_uring is refused) or the IOCP backend (`iocp.c`) meet the rule.

`driver_test.c` checks this contract and `driver_fuzz.c` checks it at random; both must pass unchanged on every backend (the io_uring and IOCP sections of `driver_test.c` excepted). See [Conformance](#13-conformance).

Contents:

1. [Model](#1-model)
2. [Version](#2-version)
3. [Types](#3-types)
4. [Handles and generations](#4-handles-and-generations)
5. [Threads](#5-threads)
6. [Memory and buffers](#6-memory-and-buffers)
7. [Users](#7-users)
8. [Opcodes and their data](#8-opcodes-and-their-data)
9. [Functions](#9-functions): open, close, push, wait, wait_min, reap, take, notify, the clock, the socket helpers
10. [Completion and cancel](#10-completion-and-cancel)
11. [Close](#11-close)
12. [The driver's fds](#12-the-drivers-fds)
13. [Conformance](#13-conformance)
14. [Writing a backend](#14-writing-a-backend)

## 1. Model

Completion-based I/O, one driver per thread. The owner thread `push`es ops (each with its input bytes, copied in), `wait`s, `reap`s completions, and `take`s each op's output bytes (copied out) once its completion was reaped. Any thread may `notify` a driver to end its owner's `wait`. Nothing reaches the OS until a `wait`: `push` only queues.

Every function is safe at any integer arguments, on any thread, at any time, and touches only the memory its pointer arguments name, and only during the call. The driver never keeps a caller pointer, and never writes into caller memory after a call returns. Rattle takes these as axioms (`src/sys.rt`), so they are a contract, not a guideline.

Errors are negative `RATIO_E*` values from `driver.h`, the same numbers on every OS, so a binding needs no per-OS table. Every backend translates its native errors, op results included. -EBADF in this file means -`RATIO_EBADF`, and so on. See [Errors](#errors).

## 2. Version

`driver.h` defines `RATIO_DRIVER_VERSION_MAJOR` and `RATIO_DRIVER_VERSION_MINOR`, and `ratio_driver_version()` returns the library's `major << 16 | minor`. A binding compares the library's major with the header's it was built against and refuses a mismatch. The major changes when a call, a struct layout, a reserved value or a stated behaviour changes incompatibly; the minor when something is added (an opcode, a function), so a newer minor runs older bindings. `RATIO_OPCODES` grows with the minor: a binding built against an older header just doesn't use the newer opcodes.

| Version | Change |
|---|---|
| 1.0 | First version. |
| 2.0 | CONNECT's data is a `struct ratio_addr`, not a `sockaddr` ([§3](#3-types)): no OS address layout reaches a binding. New: SENDTO and RECVFROM ([§8](#8-opcodes-and-their-data)), `take_msg`, the socket helpers for every family (IPv4, IPv6, Unix; stream and datagram), `RATIO_MAX_DATAGRAM`. A 1.x binding that never pushes CONNECT runs unchanged. |
| 2.1 | Lent buffers ([§6](#lent-buffers)): `ratio_buf_alloc`, `ratio_buf_free`, `ratio_driver_push_buf`, `ratio_driver_take_buf`, zero copy without giving up the driver's ownership. `RATIO_SEND_ZC` ([§8](#8-opcodes-and-their-data)): a send the OS makes from the driver's buffer, whose data take frees only after the OS's notification. `ratio_driver_drain` ([§11](#11-close)): close without a leak. `RATIO_RECV_DGRAM` ([§8](#8-opcodes-and-their-data)): one datagram with its truncation flag and no sender, for a connected socket. `ratio_driver_take_buf_msg`: take_buf with take_msg's flags. `ratio_buf_bytes`: a binding's record of a lent buffer as a slice. A SEND_ZC the OS can't pin goes as a copy, flagged `RATIO_MSG_COPIED`. Close frees reaped data it held and leaves LENT buffers allocated. Nothing a 2.0 binding calls changes. |
| 2.2 | `ratio_driver_wait_min`: a wait that gathers completions, for up to `min_usec` past the start once one is ready, bounded by `max_ns` ([§9](#9-functions)). `ratio_driver_wait` is `wait_min` with no times. `ratio_clock_ns`: the monotonic clock, for a runtime's own timers. Nothing a 2.1 binding calls changes. |
| 2.3 | Datagrams for QUIC-grade work ([§8](#datagram-metadata)): `RATIO_SENDMSG` and `RATIO_RECVMSG` with a `struct ratio_dgram` of metadata: GSO (one send, many datagrams), GRO (one receive, many coalesced), the TOS and its ECN bits both ways, the local address and interface of each datagram both ways, for multi-homed servers. `ratio_set_option` ([§9](#socket-helpers)) and `enum ratio_option`: GRO, receiving the TOS and the packet info, the TOS sent, the buffer sizes. `RATIO_MAX_DATAGRAM_MSG`. The errors `RATIO_EDESTADDRREQ` and `RATIO_ENOPROTOOPT`. [epoll] neighbouring datagram ops go to the kernel in one `sendmmsg` or `recvmmsg`. Linux falls back to epoll at open when the kernel lacks an opcode the driver needs ([§9](#int64_t-ratio_driver_openuint32_t-entries)), rather than failing ACCEPT later. Nothing a 2.2 binding calls changes. |
| 2.4 | `ratio_buf_return(id)` ([§6](#giving-back-from-any-thread)): `ratio_buf_free` from any thread, even racing close. The owner frees the buffer at its next call into the driver, so the lent table stays one thread's. A binding no longer has to send a buffer home to its owner's thread to free it. Nothing a 2.3 binding calls changes. |
| 2.5 | Files ([§8](#files)): `RATIO_OPENAT` (a NUL-terminated path in the op's data, checked at push, and portable `RATIO_O_*` flags), `RATIO_FSYNC` (with `RATIO_FSYNC_DATA`), `RATIO_STATX` (a portable `struct ratio_stat`) and `RATIO_FTRUNCATE`; `RATIO_FILE_PATH_MAX`. [uring] native ops, all in the opcode probe at open; [epoll], [kqueue] the blocking call inline; [iocp] -EOPNOTSUPP. The errors `RATIO_ENOTDIR`, `RATIO_ENAMETOOLONG` and `RATIO_ELOOP`. Nothing a 2.4 binding calls changes. |
| 2.6 | Thread per core ([§9](#socket-helpers)): `ratio_listen_shared`, a listener others share by `SO_REUSEPORT` so the kernel spreads connections over them (Linux; FreeBSD `SO_REUSEPORT_LB`; -EOPNOTSUPP elsewhere); `RATIO_OPT_INCOMING_CPU` (`SO_INCOMING_CPU`, Linux); `ratio_pin_thread`, which pins the calling thread to CPUs of its affinity mask (Linux). Nothing a 2.5 binding calls changes. |
| 1.1 | `take` copies only the bytes that arrived ([§6](#6-memory-and-buffers)), so its count is now at most the op's result. A 1.0 binding that used only the first `result` bytes runs unchanged. A driver's owner is a unique thread id, not an address that a later thread may reuse ([§5](#5-threads)). Errors are the `RATIO_E*` constants, Linux's numbers on every OS ([Errors](#errors)); on Linux nothing changes. |

## 3. Types

All integers are fixed-width, in the host's byte order. Layouts are C's, and bindings declare them field for field (`#[repr(C)]` in Rattle and Rust).

| Type | Field | Size | Meaning |
|---|---|---|---|
| `struct ratio_op` (40 bytes) | `user` | u64 | Comes back unchanged in the op's completion ([Users](#7-users)). |
| | `addr` | u64 | Read only by CANCEL: the target's user. Ignored by every other opcode; never an address. |
| | `len` | u64 | Bytes to read, for output ops; OPENAT's `RATIO_O_*` flags; FSYNC's `RATIO_FSYNC_DATA`. Ignored by others. |
| | `offset` | u64 | File position for READ and WRITE; `UINT64_MAX` (-1) is the file's current position. FTRUNCATE's new length; OPENAT's mode. Ignored by others. |
| | `fd` | i32 | The fd the op acts on, where the opcode has one. |
| | `opcode` | u32 | An `enum ratio_opcode`. |
| `struct ratio_done` (16 bytes) | `user` | u64 | The op's `user`, as pushed. |
| | `result` | i32 | The op's result: a count, an fd, a mask or 0, or -`RATIO_E*` ([Opcodes](#8-opcodes-and-their-data)). |
| | `flags` | u32 | Backend-specific. [uring]: the CQE's flags. Bindings ignore it; other backends give 0. |

| `struct ratio_addr` (120 bytes) | `family` | u16 | `RATIO_AF_INET` (1), `RATIO_AF_INET6` (2), `RATIO_AF_UNIX` (3), or `RATIO_AF_NONE` (0): no address, as a sender that never bound has. |
| | `port` | u16 | INET, INET6: the port, host byte order. |
| | `scope` | u32 | INET6: the scope id (an interface index). |
| | `len` | u32 | UNIX: the path's length, no NUL; 0 is unnamed. At most 108 (Linux, Windows) or 104 (the BSDs); a longer one gives -EINVAL. Linux's abstract names begin with a 0 byte. |
| | `bytes` | u8[108] | INET: the address in its first 4 bytes, network order as written; INET6: its first 16; UNIX: the path. |
| `struct ratio_msg` (128 bytes) | `from` | `ratio_addr` | A RECVFROM's sender, from `take_msg`; family NONE if unnamed, the op failed, or another op. |
| | `flags` | u32 | `RATIO_MSG_TRUNC` (1): the datagram was longer than the op's `len`; the rest is lost. `RATIO_MSG_COPIED` (2): a SEND_ZC sent from a copy ([§8](#8-opcodes-and-their-data)). |
| | `reserved` | u32 | 0. |
| `struct ratio_dgram` (256 bytes, 2.3) | `peer` | `ratio_addr` | SENDMSG: the destination; family NONE sends to a connected socket's peer. RECVMSG: the sender. |
| | `flags` | u32 | RECVMSG: `RATIO_MSG_TRUNC`. SENDMSG: ignored. The first 128 bytes are laid out as a `ratio_msg`. |
| | `segment` | u32 | SENDMSG: the GSO segment size, the payload being datagrams of `segment` bytes, the last maybe shorter; 0, or at least the payload, is one datagram. RECVMSG: the GRO segment size of a coalesced buffer; 0 is one datagram. |
| | `local` | `ratio_addr` | SENDMSG: the source address (INET or INET6, port ignored); family NONE lets the OS pick. RECVMSG: the address the datagram was sent to, port 0, with `RATIO_OPT_PKTINFO`; else family NONE. |
| | `tos` | u32 | The IPv4 TOS or IPv6 traffic class byte; ECN is its low 2 bits. SENDMSG: 0 sends the socket's own (`RATIO_OPT_TOS`, else 0). RECVMSG: with `RATIO_OPT_RECV_TOS`; else 0. |
| | `ifindex` | u32 | SENDMSG: the interface to send from, 0 any. RECVMSG: the interface it came in on, with `RATIO_OPT_PKTINFO` ([kqueue] FreeBSD IPv4: 0). |
| `struct ratio_stat` (8 bytes, 2.5) | `size` | u64 | STATX: the file's length in bytes. A later minor adds fields after it; `take` copies at most `out_len` bytes, so an older binding's shorter struct still fits. |

A driver handle is an `int64_t`. An address crosses the ABI as bytes with their length (push's `data`, the helpers' `addr, addr_len`), and is read only if that length is exactly 120 (CONNECT and the helpers) or at least 120 (SENDTO), so a binding can't hand a short one. The driver converts it to and from the OS's `sockaddr` (`socket.c`, every backend's), so a binding never builds one.

## 4. Handles and generations

- A handle is `generation << 32 | slot`, with `slot` below 1024 (`DRIVERS` in `common.c`) and `generation` in 1 ..= 2^31 - 1, so a live handle is at least 2^32 and never negative. A binding may use any negative value, or 0, as "no driver".
- Each open of a slot moves its generation on by one (wrapping from 2^31 - 1 to 1). A handle whose slot was closed, or closed and reopened, is stale: every call on it gives -EBADF, `notify` included. A made-up handle gives -EBADF too. A stale handle becomes valid again only after its slot is reopened 2^31 - 1 more times.
- At most 1024 drivers are open at once, process-wide; open gives -EMFILE past that.
- The handle table, its lock and the fd bitmap ([§12](#12-the-drivers-fds)) are process-wide, shared by all drivers of the library in the process. Two copies of the library in one process (say, a static and a shared one) don't see each other's drivers.

## 5. Threads

| Call | Who may call it | From another thread |
|---|---|---|
| `ratio_driver_open` | any thread; that thread becomes the driver's owner | - |
| `push`, `wait`, `reap`, `take`, `close` | the owner only | -EBADF, and nothing changes |
| `notify` | any thread, even racing `close` | 0 on a live handle; -EBADF once closed |
| `ratio_buf_return` (2.4) | any thread, even racing `close` | 0: queued for the owner, who frees it at its next call; -EBADF once closed ([§6](#giving-back-from-any-thread)) |
| `ratio_close` and the socket helpers | any thread | - |

- A driver has one owner for its life. There is no hand-off: to move work between threads, open a driver on each.
- Ownership is a thread id unique for the life of the process, never an address or an OS thread id that may be reused: a thread that starts after the owner exits never passes the owner check (driver_test: "open on a thread that exits"). [uring]: a 64-bit id from a process-wide counter, given to each thread at its first call.
- The owner must close its driver before the thread exits. A driver whose owner exited is never closed: it holds its slot, its fds and its held data until the process exits, and every owner-only call on it gives -EBADF. `notify` on it still gives 0. The driver does not close it at thread exit: a thread-exit hook would run inside a library that may be unloaded, and the binding knows its threads' lifetimes better.
- `notify` racing `close` is safe: both take the process-wide table lock, and `notify` checks the generation under it, so it never writes to a closed or reused fd.

## 6. Memory and buffers

The driver owns all memory the OS reads or writes for an op ("held data"). The caller's buffers are touched only during `push` (input copied in) and `take` (output copied out).

- An op "with data" is an input op (WRITE, CONNECT, SEND, SENDTO, SENDMSG, TIMEOUT) or an output op (READ, RECV, RECVFROM, RECV_DGRAM, RECVMSG). Its held data is kept by the low 32 bits of its user ([§7](#7-users)) from push until `take`, which may free it only after the op's own completion was reaped. Until then `take` gives -EBUSY.
- Input: `push` copies `data_len` bytes from `data`. The caller may reuse its buffer as soon as push returns; changes after push never reach the OS (driver_test: "bytes as pushed").
- Output: `push` allocates `op->len` bytes. `take` copies only the bytes that arrived, `min(out_len, arrived)`, and never a byte the op's own OS call didn't write. Held buffers are reused (below) and may hold an earlier op's bytes, possibly another connection's, so a backend must never copy past `arrived`. Per opcode:

| Opcode | Arrived bytes |
|---|---|
| `READ`, `RECV`, `RECVFROM`, `RECV_DGRAM`, `RECVMSG` | `min(op->len, max(result, 0))`: the count read; none on an error or a cancel. A RECVFROM's sender is not counted: `take_msg` gives it apart, and only for an op that succeeded |
| every other | none: input ops' data is never copied back, and no other op has output (ACCEPT asks for no peer address, so it writes none) |

  A new output opcode adds its row here; one whose OS call writes a length separately from its result (an ACCEPT that returns the peer's sockaddr, say) counts that length, not the result.
- `RATIO_MAX_DATA` (64 MiB) is the most bytes one op carries in or out; more gives -EINVAL. Zero is allowed. SENDTO and RECVFROM carry at most `RATIO_MAX_DATAGRAM`, 256 bytes fewer: their held data begins with a 256-byte head, the peer as the OS's `sockaddr` and the backend's records of the call (`struct head` in `common.h`), which the OS reads or writes while it has the op. SENDMSG and RECVMSG carry at most `RATIO_MAX_DATAGRAM_MSG`, 512 bytes fewer: their head (`struct mhead`) adds 240 bytes of the OS's control messages.
- Held data of ops still in flight at `close` is leaked, never freed under the OS ([§11](#11-close)).
- Every backend (`common.c`): buffers come in power-of-two size classes from 64 bytes to 64 MiB; `take` keeps up to 4 MiB of freed ones per driver for `push` to reuse, without zeroing them: `take`'s bound on arrived bytes is what keeps their old bytes in. reap records each op's result for `take`.


### Lent buffers

Since 2.1 a caller may skip the copies: the driver lends it one of its own pooled buffers, the caller fills or reads it in place, and the driver takes it back for each op. The driver still owns every byte the OS can touch and frees none the OS may still use; what the caller gains is the two `memcpy`s of push and take ([THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md) #3). What it takes on is one rule: touch a buffer only while it is LENT. Breaking it is a data race with the OS on memory that stays allocated, never a use-after-free by the OS. Rattle's runtime uses them for its `Lease` ops ([Leases](#leases)), and push and take for the rest.

A buffer's id is `serial << 30 | slot << 20 | entry`: `slot` is the driver's handle slot, so no other live driver's id matches, and serials run on across a slot's opens, so a closed driver's ids don't match its successor's buffers until 2^34 - 1 more were lent on that slot. Id 0 is never one. At most 2^20 buffers are lent per driver at once (-ENOMEM past that).

Each buffer is in one state ([uring], [kqueue], [iocp] alike: `common.c`, `struct lent`). "Its op" is the op the buffer was pushed with; the op's own state is its held slot's.

| State | The caller's pointer | Who may touch the bytes |
|---|---|---|
| Free | invalid: the bytes are the pool's, or freed | nobody but the driver |
| Lent | valid for `size` bytes, read and write | the caller |
| InFlight (held, its op not yet reaped; a SEND_ZC's until the OS's notification, after its completion) | still points at the bytes, but must not be used | the OS |
| Reaped (held, its op reaped) | must not be used until take or take_buf | nobody: the OS is done |

Every transition, refused ones included (driver_test's `lent_buffers` walks them in order; `driver_fuzz` at random):

| From | Call | To | Result |
|---|---|---|---|
| Free | `ratio_buf_alloc(d, len, &id, &ptr)` | Lent | 0; `ptr` valid for `len` bytes, not zeroed |
| Lent | `ratio_driver_push_buf(d, op, id, n)`, `n` ≤ size, a READ, WRITE, RECV or SEND | InFlight | 0, as push |
| Lent | `push_buf` with `n` above the size | Lent | -EINVAL |
| Lent | `push_buf` of another opcode (one with an address or a time) | Lent | -EINVAL |
| Lent | `ratio_buf_free(d, id)` | Free | 0 |
| InFlight | its op's completion reaped ([uring] a SEND_ZC's: its notification too) | Reaped | - |
| InFlight | `ratio_buf_free` | InFlight | -EBUSY |
| InFlight | `push_buf` again | InFlight | -EBUSY |
| InFlight | `ratio_driver_take_buf(d, user, ...)` or `take` | InFlight | -EBUSY |
| Reaped | `take_buf(d, user, &id, &ptr, &size)` | Lent | the bytes that arrived, as take counts them; the same id and `ptr` |
| Reaped | `take` or `take_msg` | Lent | as take: arrived bytes copied out, the buffer the caller's again |
| Reaped | `ratio_driver_take_buf_msg(d, user, &id, &ptr, &size, &msg, n)` | Lent | as take_buf, and `msg` as take_msg writes it: a RECV_DGRAM's `RATIO_MSG_TRUNC`, a SEND_ZC's `RATIO_MSG_COPIED` (driver_test's `datagrams`, the lent RECV_DGRAM rows; `send_zc`) |
| Reaped | `ratio_buf_free` | Free | 0; its op's held data goes too, so a later take gives -ENOENT |
| Reaped | `push_buf` again | Reaped | -EBUSY: take it first |
| Lent | `take_buf` or `take` again (taken twice) | Lent | -ENOENT: no data held under the user |
| Free | `push_buf`, `ratio_buf_free` (a freed id, a made-up one, id 0) | Free | -ENOENT |
| any | any call with another driver's id | unchanged | -ENOENT |
| (none) | `take_buf` of a reaped READ, WRITE, RECV or SEND pushed with plain `push` | Lent, under a new id | the bytes that arrived; the op's own buffer, its size the op's len: zero copy for receives the driver allocated |
| (none) | `take_buf` of an op whose data isn't plain bytes (CONNECT, TIMEOUT, SENDTO, RECVFROM) | - | -EINVAL; take it with take |
| Lent | `ratio_driver_close(d)` | gone | left allocated: its pointer stays valid for `size` bytes, on any thread, and nothing frees it (2.1; free it first). So a binding may keep a pointer for as long as it holds the buffer, whatever closes the driver meanwhile (Rattle's leases rest on this: [Leases](#leases)). driver_test's `lent_buffers`, the other driver's buffer |
| InFlight | `ratio_driver_close(d)` | gone | as held data ([§11](#11-close)): leaked, or [iocp] freed by the router once the OS lets go. `ratio_driver_drain` first leaks nothing |
| Reaped | `ratio_driver_close(d)` | gone | freed with the held data the OS let go of ([§11](#11-close)) |

A lent buffer is held data like any op's while it is InFlight or Reaped: the held slot of its op's user is busy, and §7's rules on users apply unchanged.

### Giving back from any thread

Since 2.4, `ratio_buf_return(id)` is `ratio_buf_free` for any thread. A buffer's id names its driver's handle slot, so it takes no handle. On the owner's thread it frees at once, with `ratio_buf_free`'s results and states. On another thread it can't check the lent table, which only the owner touches. So it pushes the id onto the slot's return stack, a lock-free stack that other threads push onto and the owner empties whole (`common.c`, `take_returns`), and returns 0. The owner empties it at the start of every call that checks the owner (push, wait, reap, take, alloc, free, drain, close: `owned()`), and frees each id as `ratio_buf_free` would. An id that `ratio_buf_free` would refuse is dropped: stale, freed twice, another driver's, or one an op still has. Nothing else changes, and test builds count it (`ratio_test_dropped_returns`). The checks are the same as `ratio_buf_free`'s and only come later: a stale or double give-back can never free another buffer, since serials don't repeat.

| From | Call | Returns |
|---|---|---|
| the owner | `ratio_buf_return(id)` | as `ratio_buf_free(d, id)`: 0, -ENOENT, -EBUSY |
| another thread | `ratio_buf_return(id)`, the driver live | 0; the owner's next call frees it, or drops it if `ratio_buf_free` would refuse |
| any | id 0 (no serial) | -ENOENT |
| any | the id's slot has no driver, or its driver closed | -EBADF; the buffer stays allocated, as a LENT one at close |
| any | memory out | -ENOMEM; the buffer stays lent |

Racing close: a give-back that lands before the close is freed by it, and one after finds the slot closed (-EBADF). A buffer is freed or left allocated, never both, and never lost silently, as long as no driver opens on the slot between the give-back's two reads of it. If one does, the old id misses the new driver's serials and is dropped, and the buffer stays allocated like any LENT buffer at close. driver_test's `returns` covers the owner and another thread with every kind of id, the other thread giving back while the owner waits. `returns_race_close` runs 500 give-backs against closes, under TSan and LeakSanitizer. `driver_fuzz` gives its own ids back by free or by return at random.

### Leases

`ratio_buf_bytes(const struct ratio_lent *lent)` gives `{lent->ptr, lent->size}` as a `struct ratio_bytes`, or `{a static non-null pointer, 0}` for a NULL `lent` or `ptr`. It reads only `lent`, touches no table and checks nothing, so it works on any thread, even after close. It exists for a binding that can only make a slice of foreign memory through a call: Rattle's `sys::Lease` (`src/sys.rt`) begins with a `struct ratio_lent` and gets its bytes as a slice from this call, whose result's lifetime is the `Lease`'s borrow. That is sound because of the rules above, which make a lent buffer the holder's alone: the driver touches no LENT buffer, frees one only when its id is freed or given back (not at close), and gives each id once. ratio keeps the rest: a `Lease` is linear, made only from `ratio_buf_alloc` or `take_buf_msg`, and spent only by `push_buf` or by its drop's `ratio_buf_return`, on whatever thread drops it (2.4; before, a `Lease` dropped off its worker went home as an errand, or leaked off every worker). driver_test's `lent_buffers` checks the call.

## 7. Users

`user` is the caller's name for an op; its completion carries it back. The driver reserves some values and keeps held data by the low 32 bits:

| User | push accepts | Why |
|---|---|---|
| 0 (`UNWATCHED`) | ops without data only; with data, -EINVAL | Callers give user 0 to ops nobody waits for (ratio's cancels). Its data would hold slot 0 against the op keyed there (f543464). |
| `UINT64_MAX` | nothing: -EINVAL | The driver's own notify completion. [uring]: the user of the eventfd read and of a MSG_RING notify (result 0); reap swallows both. |
| low 32 bits = 2^31 + n, n < `RATIO_MAX_HELD` | nothing: -EINVAL | [uring]: the user an op with data has in the kernel ("tagged", bit 31 set), so its own completion is told from another op's with the same user. |
| low 32 bits ≥ `RATIO_MAX_HELD` (2^20), otherwise | ops without data only; with data, -EINVAL | Held data is indexed by the low 32 bits. |
| any other | any op | |

- One op with data per slot: a second op with data whose user has the same low 32 bits gives -EEXIST until the first's data is taken, even if the high 32 bits differ.
- Users need not be unique. Several ops may share a user; each gets its own completion. Only the op with data's own completion lets `take` free its data (driver_test: "only the nop completes", "take after the nop").
- ratio's slab keys are `generation << 32 | index` with index below 2^20 and bit 31 clear, so they meet every rule above.

A backend that needs no tag must still refuse the same users, so that a binding written against one backend runs on all.

## 8. Opcodes and their data

"Data" is push's `data`, `data_len`. Fields not listed are ignored. "Result" is the completion's `result`; every op may also complete with -ECANCELED ([§10](#10-completion-and-cancel)) or with the OS's error for its syscall, translated to -`RATIO_E*` ([Errors](#errors)).

| Opcode | Reads | Data | Result | [uring] | [kqueue] | [iocp] |
|---|---|---|---|---|---|---|
| `NOP` (0) | - | none | 0 | `IORING_OP_NOP` | complete at the next wait | complete at the next wait |
| `READ` (1) | fd, len, offset | output, `len` bytes | bytes read, 0 at end of file | `IORING_OP_READ` | `pread`/`read` into the held buffer at once, with `O_NONBLOCK`; on `EAGAIN`, again at each `EVFILT_READ` | `NtReadFile`, overlapped, into the held buffer |
| `WRITE` (2) | fd, offset | input | bytes written | `IORING_OP_WRITE` | `pwrite`/`write` at once, with `O_NONBLOCK`; on `EAGAIN`, again at each `EVFILT_WRITE` | `NtWriteFile`, overlapped |
| `ACCEPT` (3) | fd (a listener) | none | a new fd, close-on-exec, blocking; -EAGAIN at once if no connection waits | `IORING_OP_ACCEPT`, `SOCK_CLOEXEC`, `IORING_ACCEPT_DONTWAIT` (Linux 6.10+) | `accept` on the listener, made `O_NONBLOCK` | `accept` on the listener, made non-blocking; see [below](#iocp) |
| `CONNECT` (4) | fd | input: exactly a `struct ratio_addr` (120 bytes), held as the OS's `sockaddr` | 0 | `IORING_OP_CONNECT`, the length in `off` | `connect` with `O_NONBLOCK` for the call; on `EINPROGRESS`, `SO_ERROR` at `EVFILT_WRITE` | `ConnectEx`, after binding the socket to any address; a Unix socket's is a non-blocking `connect` and an AFD poll ([below](#iocp)) |
| `RECV` (5) | fd, len | output, `len` bytes | bytes received, 0 at end of stream | `IORING_OP_RECV`, flags 0 | `recv(MSG_DONTWAIT)` at once; on `EAGAIN`, again at each `EVFILT_READ` | `WSARecv`, overlapped |
| `SEND` (6) | fd | input | bytes sent; -EPIPE, never `SIGPIPE`, on a closed peer | `IORING_OP_SEND`, `MSG_NOSIGNAL` | `send(MSG_DONTWAIT)` like RECV; `MSG_NOSIGNAL` on FreeBSD, `SO_NOSIGPIPE` on macOS | `WSASend`, overlapped |
| `CLOSE` (7) | fd | none | 0; -EBADF for any live driver's fd ([§12](#12-the-drivers-fds)) | `IORING_OP_ASYNC_CANCEL` (`IORING_ASYNC_CANCEL_FD \| IORING_ASYNC_CANCEL_ALL`, hard-linked, its completion dropped by reap), then `IORING_OP_CLOSE` | `close` at the next wait; the fd's waiting ops complete with -ECANCELED | `closesocket`, or `CloseHandle` for a handle that is no socket, at the next wait |
| `TIMEOUT` (8) | - | input, exactly 16 bytes: `int64_t seconds, nanoseconds` | -ETIME when it fires | `IORING_OP_TIMEOUT`, relative, `CLOCK_MONOTONIC`, count 0 | `EVFILT_TIMER`, `NOTE_NSECONDS`, one-shot | a timer list, checked by `wait`, which sleeps until the next |
| `CANCEL` (9) | addr | none | 0 found and cancelled; -ENOENT none; -EALREADY found but already running ([§10](#10-completion-and-cancel)) | `IORING_OP_ASYNC_CANCEL` by user_data | take the target off its fd's list or delete its timer; complete it with -ECANCELED | `CancelIoEx` on the target's `OVERLAPPED` |
| `READABLE` (10) | fd | none | > 0 once the fd has data, a connection waiting, or a hang-up | `IORING_OP_POLL_ADD`, `POLLIN`, one-shot; the result is the poll mask | `EVFILT_READ`, `EV_ONESHOT`; the result is `POLLIN`, with `POLLHUP` at end of stream | `IOCTL_AFD_POLL` on a socket, a zero-byte read on another handle; the result is AFD's event mask, or 1; see [below](#iocp) |
| `SENDTO` (11) | fd | input: the datagram's bytes, then a `struct ratio_addr`, its destination (`data_len` ≥ 120) | bytes sent (the whole datagram, or an error) | `IORING_OP_SENDMSG`, `MSG_NOSIGNAL`, a `msghdr` in the head | `sendmsg` like SEND | `WSASendTo`, overlapped |
| `RECVFROM` (12) | fd, len | output, `len` bytes; the sender, for `take_msg` | bytes received, at most `len`; a longer datagram's rest is lost and its `ratio_msg` says `RATIO_MSG_TRUNC` | `IORING_OP_RECVMSG`, flags 0; reap copies the `msghdr`'s `msg_namelen` and `MSG_TRUNC` into the head | `recvmsg(MSG_DONTWAIT)` like RECV, its `msg_flags` read at once | `WSARecvFrom`, overlapped; truncation is the completion's `STATUS_BUFFER_OVERFLOW` |
| `SEND_ZC` (13) | fd | input | bytes sent, as SEND; its completion may come before the OS is done with the data, and take gives -EBUSY until it is | `IORING_OP_SEND_ZC`, `MSG_NOSIGNAL`: a first CQE with the result (`IORING_CQE_F_MORE` when a notification follows) is the completion; the notification CQE (`IORING_CQE_F_NOTIF`), which reap swallows, frees the data for take. On a socket the kernel can't send zero copy from (any but TCP and UDP) the result is -EOPNOTSUPP: use SEND there. Past the process's `RLIMIT_MEMLOCK` (8 MB by default: 32 connections with 128 KB each in flight fit, 512 don't) the kernel can't pin the pages and gives -ENOMEM: reap swallows that CQE and queues the op again as `IORING_OP_SEND` from the same bytes, once, so its completion is that SEND's, and `take_msg` flags it `RATIO_MSG_COPIED`; any notification the failed one announced is still waited for (`held.notifs`). A queue too full to take it, even after a submit, leaves -ENOMEM as the result. A notification that came before the CQE announcing it is counted too, so the data is freed whichever comes first. driver_test's `send_zc`, with the soft limit at 0 | `send` as SEND; `RATIO_MSG_COPIED` always | `WSASend` as SEND; `RATIO_MSG_COPIED` always |
| `SENDMSG` (15, 2.3) | fd | input: the bytes, then a `struct ratio_dgram` (`data_len` ≥ 256) | bytes sent (all of them, as one or `segment`-sized datagrams) | `IORING_OP_SENDMSG`, `MSG_NOSIGNAL`, a `msghdr` with its control messages in the head | `sendmsg` like SENDTO, with the control messages; FreeBSD has `sendmmsg` but this backend doesn't batch | `WSASendTo`, overlapped, as SENDTO: metadata refused at push ([below](#iocp)) |
| `RECVMSG` (16, 2.3) | fd, len | output, `len` bytes; a `struct ratio_dgram`, for `take_msg` | bytes received, at most `len`: one datagram, or with GRO several coalesced | `IORING_OP_RECVMSG`; reap copies `msg_namelen`, `MSG_TRUNC` and `msg_controllen` into the head | `recvmsg(MSG_DONTWAIT)` with room for control messages | `WSARecvFrom`, overlapped, as RECVFROM: no metadata but the sender |
| `OPENAT` (17, 2.5) | len (flags), offset (mode) | input: a path ending in its only NUL, at most `RATIO_FILE_PATH_MAX` (4096) bytes with it, relative to the working directory | a new fd, close-on-exec, blocking | `IORING_OP_OPENAT`, `AT_FDCWD`, the flags as `open(2)`'s | `open` at the next wait, blocking ([below](#files)) | -EOPNOTSUPP |
| `FSYNC` (18, 2.5) | fd, len (`RATIO_FSYNC_DATA`) | none | 0 | `IORING_OP_FSYNC`, `IORING_FSYNC_DATASYNC` for the data alone | `fsync`/`fdatasync` at the next wait, blocking (macOS: `fsync` for both) | -EOPNOTSUPP |
| `STATX` (19, 2.5) | fd | output: one `struct ratio_stat` (`len` is ignored) | `sizeof(struct ratio_stat)` | `IORING_OP_STATX` of the fd (`AT_EMPTY_PATH`, `STATX_SIZE`) into a 256-byte held room; reap writes the `ratio_stat` over its start | `fstat` at the next wait | -EOPNOTSUPP |
| `FTRUNCATE` (20, 2.5) | fd, offset (the length) | none | 0; -EINVAL for a length past `INT64_MAX` | `IORING_OP_FTRUNCATE` (6.9) | `ftruncate` at the next wait | -EOPNOTSUPP |
| `RECV_DGRAM` (14) | fd, len | output, `len` bytes; the flags, for `take_msg` | bytes received, at most `len`, of one datagram; a longer one's rest is lost and its `ratio_msg` says `RATIO_MSG_TRUNC`, with no sender. `take_buf_msg` of a lent one gives its bytes and the flag. On a stream socket: the backend's (Linux drops the bytes it counts), so don't | `IORING_OP_RECV`, `MSG_TRUNC`: the result is the datagram's whole length, which reap cuts to `len` and flags | `recvmsg(MSG_DONTWAIT)` with no name, its `msg_flags` read at once | `WSARecv`, overlapped; truncation as RECVFROM's |

Notes:

- **Every op's syscall is the backend's to run.** A blocking fd given to READ, RECV, WRITE, SEND or CONNECT must never block the owner thread. [uring]: the kernel handles it. [kqueue]: the call is non-blocking (`MSG_DONTWAIT` for sockets; pipes and files have no per-call flag, see [kqueue](#kqueue)), and waits for readiness when it would block.
- **ACCEPT never waits.** Callers wait with READABLE, then ACCEPT. Every READABLE waiter wakes, so cancelling one can't strand another (ISSUES.md, kernel 1; driver_test: "other waiter wakes").
- **TIMEOUT** is relative to the time its `wait` submitted it. A pushed TIMEOUT that is never waited on never starts. Negative seconds or nanoseconds give -EINVAL.
- **offset** is read only by READ, WRITE, FTRUNCATE (a length) and OPENAT (a mode), and **addr** only by CANCEL: no caller integer becomes an address (driver_test: "send ignores offset", "read ignores addr").
- **Addresses** are converted at push: one whose family is no `RATIO_AF_*` (or NONE) refuses the push with -EAFNOSUPPORT, a Unix path too long or a CONNECT whose data is not exactly 120 bytes with -EINVAL (driver_test's `bad_addresses`). A family the OS lacks fails at the helper that makes the socket.
- **Datagrams** keep their boundaries: one RECVFROM gets one datagram, a zero-length one included (result 0, its sender named). Truncation is never silent: the result is the bytes received and `take_msg`'s flags say `RATIO_MSG_TRUNC`. A RECVFROM on a stream socket works as RECV and names no sender. SENDTO on a connected datagram socket is the backend's: the BSDs give -EISCONN, Linux and Windows send to the address given. A binding sends with SEND there; ratio's `ConnectedUdp` has no `send_to`, so it can't ask. driver_test's `datagrams` checks each backend's outcome. RECV on a datagram socket truncates silently, as the OS does: use RECV_DGRAM to know, which costs no sender (ratio's `ConnectedUdp::recv` uses it), or RECVFROM. driver_test's `datagrams`, per family, a whole, a cut and an empty datagram for RECV_DGRAM.
- **SEND_ZC** is for large sends: the OS sends from the driver's buffer instead of copying it into the socket, and keeps the buffer until the peer has acknowledged it. On ratio's bare ring that saved 35–53% of the server's CPU per MB with 64 KB sends, but through the driver on loopback, at 32 connections, it cost 2–11% ([THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md) #26); the kernel's own notes (6.10) put the break-even near 3 KB on real NICs. Measure on the real network before turning it on. On loopback, a send under one MSS (64 KB) waits for the peer's delayed ACK before its notification: at 16 KB an echo fell to 155 MB/s. Its completion is the send's result; its data is freed for take, buf_free or another push only once the notification came, so a caller that reuses buffers keeps two (driver_test's `send_zc`). [kqueue], [iocp]: plain SEND, whose take succeeds at once.
- A new opcode is one row in `driver.h`'s enum, one in each backend's table, and one here.

### Files

OPENAT, FSYNC, STATX and FTRUNCATE (2.5), with READ and WRITE at an offset, are what a binding needs for a file. As everywhere, the driver owns every byte the OS reads: OPENAT's path is the op's data, copied in at push, and the OS reads it only up to its NUL, which push checks is its last byte and its only one.

- **Push's checks** (-EINVAL): a path that is empty, has a NUL before its last byte, ends in no NUL, or is longer than `RATIO_FILE_PATH_MAX` with it; flags outside `RATIO_O_*`, none of READ, WRITE or APPEND, or CREATE, TRUNCATE or EXCL without WRITE or APPEND. A path the OS finds too long or wrong gives its error as the result: -ENAMETOOLONG, -ENOENT, -ENOTDIR, -ELOOP, -EACCES, -EISDIR (a directory opened to write), -EEXIST (EXCL). The mode's bits above `07777` are ignored. Lent buffers carry neither OPENAT's path nor STATX's room (push_buf and take_buf: -EINVAL).
- **Flags.** `RATIO_O_READ` and `RATIO_O_WRITE` give the access mode (both: read-write); `RATIO_O_APPEND` writes at the end and implies a write; `RATIO_O_CREATE` makes a missing file, `RATIO_O_EXCL` makes one that must not exist, `RATIO_O_TRUNCATE` cuts it to nothing. The fd is always close-on-exec. `posix.c`'s `open_flags` is the one table from them to `open(2)`'s, for io_uring's OPENAT too.
- **STATX** gives a `struct ratio_stat`, the same on every OS: io_uring's `statx` needs a buffer the kernel writes after push returns, so the op holds 256 bytes of room ([uring] a `struct statx`), and the backend writes the `ratio_stat` over its start once the OS is done (reap on io_uring, the call itself elsewhere). `take` then copies `sizeof(struct ratio_stat)` bytes, the result.
- **Blocking.** [uring] the kernel runs each in its own workers when it can't finish at once: the ring never blocks. [epoll], [kqueue] a regular file is always ready, and readiness APIs have no file ops: `wait` makes the call itself as it starts the op, so a slow disk or NFS server blocks the owner thread for that call, as READ and WRITE on a file already do ([kqueue](#kqueue), "Regular files"; THROUGHPUT_NERFS.md, 31). A pool of blocking threads would keep the owner free, at the cost of threads, a queue and a wake per op, all of it outside what this contract can check; on io_uring, the backend that matters, there is nothing to gain.
- **FTRUNCATE** needs Linux 6.9, older than the 6.10 the opcode probe already asks for ([§9](#int64_t-ratio_driver_openuint32_t-entries)): a kernel without it runs on epoll, where it is `ftruncate(2)`.
- [iocp] each gives -EOPNOTSUPP: a file there needs a handle opened overlapped (`FILE_FLAG_OVERLAPPED`) and named by an fd, which this backend has no OPENAT to make yet. `CreateFileW`, `FlushFileBuffers`, `GetFileInformationByHandleEx` and `SetFileInformationByHandle` would do, through a worker thread for the blocking ones; not yet done.
- An OPENAT whose completion nobody takes (its binding gave up waiting) still opened an fd: the binding closes the result, or it leaks, as an ACCEPT's does.

driver_test's `files` runs each op on io_uring and epoll (CI: on kqueue too): open, create, exclusive, missing, a directory, a path too long for the OS; reads and writes at offsets, short reads, end of file, past it; FSYNC both ways; STATX; FTRUNCATE down, up and past `INT64_MAX`; and its `file_rejects` every refusal at push. driver_fuzz pushes all four with good and bad paths and any flags.

### Datagram metadata

SENDMSG and RECVMSG (2.3) are what a QUIC stack needs from UDP, portable: a `struct ratio_dgram` ([§3](#3-types)) rides after a SENDMSG's bytes, and `take_msg` with `msg_len` ≥ 256 writes one for a RECVMSG (all zero if it failed or was cancelled; a shorter `msg_len` leaves `msg` alone). The driver owns every byte the OS touches: push converts the metadata to the OS's `sockaddr` and control messages (`to_control` in `socket.c`) into the op's head, and `take_msg` converts the OS's back (`from_control`). Lent buffers don't take them (push_buf gives -EINVAL, as for SENDTO); the payload is copied in and out.

| What | Send (SENDMSG) | Receive (RECVMSG) | Linux (io_uring, epoll) | macOS, FreeBSD | Windows |
|---|---|---|---|---|---|
| GSO / GRO | `segment` below the payload: one call, many datagrams (`UDP_SEGMENT`; above 65535, -EINVAL; the kernel caps the count at 64 and the total near 64 KB) | `RATIO_OPT_GRO` on: one buffer of coalesced datagrams and their `segment` (`UDP_GRO`). Give a `len` of 64 KB: a shorter buffer cuts the coalesced ones off | yes | -EOPNOTSUPP at push and from `ratio_set_option` | -EOPNOTSUPP |
| ECN | `tos` non-zero (`IP_TOS` and `IPV6_TCLASS` both: the OS reads its socket family's) | `RATIO_OPT_RECV_TOS` on: `tos` (`IP_RECVTOS`, `IPV6_RECVTCLASS`) | yes | yes | -EOPNOTSUPP |
| local address | `local` and/or `ifindex` (`IP_PKTINFO`, FreeBSD `IP_SENDSRCADDR` with no interface, which FreeBSD refuses with -EINVAL on a socket bound to an address other than the wildcard; `IPV6_PKTINFO`) | `RATIO_OPT_PKTINFO` on: `local` and `ifindex` (FreeBSD IPv4: `IP_RECVDSTADDR`, no interface) | yes | yes | -EOPNOTSUPP |
| batches | push N, wait once | push N, wait once | [uring] N SQEs in one `io_uring_enter`; [epoll] one `sendmmsg` or `recvmmsg` for neighbours on one fd | one syscall each | one overlapped call each |

- **Refusals at push**, after the address checks: -EOPNOTSUPP for what the OS can't send (a `segment` below the payload without GSO; [iocp] any `tos`, `local` or `ifindex`), -EINVAL for a `tos` above 255, a GSO `segment` above 65535, a `local` (or with `ifindex` alone, `peer`) of no IP family. A SENDMSG whose `peer` has family NONE names no destination: the socket's connected peer; one with none fails with the OS's error (Linux -EDESTADDRREQ, the BSDs -ENOTCONN).
- **Batches.** The ABI already batches: push N ops, wait once. On io_uring that is one `io_uring_enter` for N SQEs, which is what a sendmmsg-style op would be anyway, since io_uring has no `sendmmsg`; one op carrying N datagrams would only save N-1 held slots and reaps, and lose per-datagram results and cancels. So there is no batch opcode; instead [epoll] gives the batch to the kernel whole (CONTRACT.md §14, "epoll"). Measured in `bench/README.md`, "QUIC-sized datagrams". driver_test's `datagram_meta`, every row on io_uring and on epoll; driver_fuzz pushes SENDMSG and RECVMSG with any metadata.

## 9. Functions

Preconditions are only about pointers: every pointer argument is either valid for the bytes stated or as allowed below. Integers may be anything. Errors are listed in the order they are checked, so a call that breaks two rules gets the first.

### `int64_t ratio_driver_open(uint32_t entries)`

Opens a driver owned by the calling thread with room for at least `entries` queued ops. Returns a handle (≥ 2^32) or:

| Error | When |
|---|---|
| -EINVAL | `entries` out of range ([uring]: 0, or above the kernel's 32768; [kqueue]: 0, or above 32768, the same) |
| -EMFILE | 1024 drivers open, or the driver's fds would land at or above 2^20 ([§12](#12-the-drivers-fds)), or out of fds |
| -ENOMEM | out of memory |
| -ENOSYS, -EPERM | the OS has no usable backend ([uring]: no `IORING_FEAT_SINGLE_MMAP`, io_uring compiled out, or disabled by `kernel.io_uring_disabled`, and only when `RATIO_BACKEND=uring` forces it: otherwise Linux falls back to epoll, below; [kqueue], [epoll]: never) |

**Linux backend.** One library holds both Linux backends; the process's first open that settles it picks one, and every later driver of the process uses the same. `RATIO_BACKEND=uring` or `RATIO_BACKEND=epoll` in the environment forces one; unset (or any other value), io_uring is tried, and if the OS refuses it with -ENOSYS (compiled out, too old) or -EPERM (a seccomp filter, as Docker's default profile; `kernel.io_uring_disabled`), epoll is used instead. Another error (-EMFILE, -ENOMEM, -EINVAL) settles nothing and is returned. [uring] open probes the kernel's opcodes (`IORING_REGISTER_PROBE`) for every one the driver uses, and needs `IORING_FEAT_RECVSEND_BUNDLE`, which came in 6.10 with ACCEPT's `IORING_ACCEPT_DONTWAIT`: a kernel short of either gives -ENOSYS, so an older kernel runs on epoll instead of failing ACCEPT later (2.3; driver_test's io_uring section, with a test hook that fails the probe, in a child that chooses its backend anew). A binding sees the same contract either way ([epoll](#epoll)).

### `int ratio_driver_close(int64_t driver)`

Owner only. Closes the driver ([§11](#11-close)) and returns 0, or -EBADF for a stale, made-up or foreign handle.

### `int ratio_driver_push(int64_t driver, const struct ratio_op *op, const uint8_t *data, size_t data_len)`

Owner only. `op` must point to a `ratio_op`. `data` must be valid for `data_len` bytes, or NULL. `data` is read only for input ops; for others it and `data_len` are ignored.

Queues the op; it reaches the OS at the next `wait`. Returns 0 (the op will complete exactly once, [§10](#10-completion-and-cancel)), or:

| Error | When |
|---|---|
| -EBADF | stale, made-up or foreign handle |
| -EBADF | `op->fd` is one of this driver's own fds, for any opcode |
| -EINVAL | unknown opcode (≥ `RATIO_OPCODES`) |
| -EBADF | a CLOSE whose `fd` is any live driver's fd |
| -EINVAL | data above `RATIO_MAX_DATA` (`data_len` for input, `len` for output); TIMEOUT's `data_len` not 16; input with `data_len` > 0 and `data` NULL |
| -EINVAL | CONNECT's data not exactly 120 bytes; SENDTO's under 120, SENDMSG's under 256; SENDTO's or RECVFROM's payload above `RATIO_MAX_DATAGRAM`, SENDMSG's or RECVMSG's above `RATIO_MAX_DATAGRAM_MSG` |
| -EINVAL | OPENAT's path or flags ([Files](#files)) |
| -EINVAL | a reserved user ([§7](#7-users)): `UINT64_MAX` or tagged for any op |
| -EAFNOSUPPORT, -EINVAL | CONNECT's, SENDTO's or SENDMSG's address: a family that is no `RATIO_AF_*`, or NONE (SENDMSG: NONE is the connected peer); a Unix path longer than the OS takes |
| -EOPNOTSUPP, -EINVAL | SENDMSG's metadata: what the OS can't send, or out of range ([Datagram metadata](#datagram-metadata)) |
| -EINVAL | a reserved user ([§7](#7-users)): 0 or low 32 bits ≥ `RATIO_MAX_HELD` for an op with data |
| -ENOMEM | out of memory growing the held table |
| -EEXIST | an op with data already holds this user's slot ([§7](#7-users)) |
| -EBUSY | the queue is full: call `wait` (which submits), then push again |
| -ENOMEM | out of memory for the op's buffer |

A refused push changes nothing. The queue holds at least `entries` ops, counting a CLOSE as two; push gives -EBUSY only once that many are queued and not yet submitted. [uring]: the submission queue's size, `entries` rounded up to a power of two (two at least); a CLOSE takes two places, its cut-off cancel and itself ([§10](#10-completion-and-cancel)), and a CLOSE that finds one place left gives -EBUSY. [kqueue]: exactly `entries`.

### `int ratio_driver_wait(int64_t driver, uint32_t min_complete)`

Owner only. Submits every queued op, then blocks until at least `min_complete` completions are ready to reap or a notify arrives. A notify counts as one of the `min_complete` but is never reaped, so with `min_complete` above 1 it ends the wait only alongside `min_complete - 1` others. `min_complete = 0` never blocks. A notify that arrives while no wait runs ends the next wait that blocks: wakes are never lost, and several may coalesce into one.

Returns a count ≥ 0 or -`RATIO_E*`. The count's meaning is backend-specific ([uring]: ops handed to the kernel, the driver's own notify read included; [kqueue]: ops started); bindings use only its sign. Errors end the wait early and are harmless: reap what is ready and go on.

| Error | When |
|---|---|
| -EBADF | stale, made-up or foreign handle |
| -EINTR | a signal |
| -EBUSY, -EAGAIN | the OS is short of room for completions or resources ([uring]: `io_uring_enter`'s); reap, then wait again |

A wait may return with nothing to reap (a notify, a signal, or [uring] deferred work). Callers loop.

### `int ratio_driver_wait_min(int64_t driver, uint32_t min_complete, uint32_t min_usec, int64_t max_ns)`

Owner only (2.2). `wait`, gathering completions into fewer, larger batches: fewer wake-ups and context switches under load, and none of a busy-polling loop's CPU. Submits every queued op, then blocks until the first of:

| Ends the wait | When |
|---|---|
| `min_complete` ready | as `wait`: a notify counts as one |
| one ready, and `min_usec` past | at least one completion (or a notify) is ready and `min_usec` µs have passed since the wait began. So no completion, and no notify, waits more than `min_usec` past its arrival |
| `max_ns` past | `max_ns` ≥ 0 ns have passed since the wait began, whatever is ready ([iocp]: rounded up to a millisecond). It is no error |

`min_complete = 0` never blocks. `min_usec = 0` waits for all `min_complete`, as `wait` does: `wait(d, n)` is `wait_min(d, n, 0, -1)`. `max_ns` < 0 sets no bound; 0 never blocks. It may end sooner, as `wait` may (a signal, deferred work): the rows bound how long it holds what is ready, and the caller reaps and loops. Returns as `wait` does, with its errors.

- [uring]: one `io_uring_enter` with `IORING_ENTER_EXT_ARG` and an `io_uring_getevents_arg` of `min_wait_usec` (Linux 6.12, `IORING_FEAT_MIN_TIMEOUT`, checked at open) and `ts` for `max_ns`, whose -ETIME it turns into a count. The kernel applies `ts` only after `min_wait_usec`, so `min_usec` is cut to `max_ns`. Without `IORING_FEAT_MIN_TIMEOUT` a `min_usec` makes the wait end at the first completion. A TIMEOUT op that fires ends any wait, `wait`'s too: the kernel wakes every waiter on a timeout.
- [kqueue]: `kevent` in a loop, its timeout the time left to the row that comes first, on `ratio_clock_ns`, in nanoseconds.
- [iocp]: `GetQueuedCompletionStatusEx` in a loop, in milliseconds: a wait that would hold a ready completion less than a millisecond more ends at once; `max_ns` is waited out in full, rounded up to a millisecond.
- driver_test's `waits_min`: min reached, a ready one held at most `min_usec`, one alone with `min_complete` 8, `max_ns` with none, `max_ns` before `min_usec`, `max_ns` under a millisecond, `max_ns` 0, a notify, `min_complete` 0; its io_uring section: gathering past the first with `min_wait_usec`, and ending at the first without (a test hook). driver_fuzz calls it with any arguments, with bounds from below a millisecond to 19 ms, and checks that `max_ns` bounds it.

### `uint64_t ratio_clock_ns(void)`

Any thread (2.2). A monotonic clock, in nanoseconds from some fixed point: [uring], [kqueue] `CLOCK_MONOTONIC`, [iocp] `QueryPerformanceCounter`. For a runtime's own timers, measured on the clock its waits count on.

### `int ratio_driver_reap(int64_t driver, struct ratio_done *out, size_t cap)`

Owner only. `out` must be valid for `cap` entries (NULL is fine when `cap` is 0). Copies up to `cap` ready completions into `out` and returns how many (≤ `cap`, ≤ `INT32_MAX`), or -EBADF. Never blocks and never submits. Never returns the driver's own notify completion. Completions come in no promised order.

### `int ratio_driver_take(int64_t driver, uint64_t user, uint8_t *out, size_t out_len)`

Owner only. `out` must be valid for `out_len` bytes, or NULL. Frees the held data of the op with data under exactly `user`, copying an output op's bytes into `out` first. Returns:

| Result | When |
|---|---|
| bytes copied | output op: `min(out_len, arrived)` ([§6](#6-memory-and-buffers)), so 0 for a failed or cancelled op; 0 when `out` is NULL |
| 0 | input op |
| -EBADF | stale, made-up or foreign handle |
| -ENOENT | no data held under exactly this `user` (an op without data, a NOP, a slot held by another generation, or already taken) |
| -EBUSY | the op's own completion wasn't reaped yet, or (SEND_ZC) the OS hasn't let go of its data: a later wait returns when it does; nothing changes |

### `int ratio_driver_take_msg(int64_t driver, uint64_t user, uint8_t *out, size_t out_len, void *msg, size_t msg_len)`

`take`, which also gives a RECVFROM's sender and flags: for a RECVFROM, RECV_DGRAM or SEND_ZC, if `msg_len` ≥ 128, it writes one `struct ratio_msg` to `msg` (all zero if the op failed or was cancelled; only a RECVFROM's names a sender); for a RECVMSG, if `msg_len` ≥ 256, one `struct ratio_dgram`. For any other op, or a shorter `msg_len`, `msg` is left alone. `take(d, u, out, n)` is `take_msg(d, u, out, n, NULL, 0)`. `msg` must be valid for `msg_len` bytes, or NULL; it is written only during the call, like `out`.

Taking is how data is freed. A binding takes after every reaped completion whose op had data, including failed and cancelled ones; `take` on a user that holds nothing is a cheap -ENOENT, so ratio takes after any completion it has no op for.

### Lent buffers: `ratio_buf_alloc`, `ratio_buf_free`, `ratio_driver_push_buf`, `ratio_driver_take_buf`

Owner only, all four (`ratio_buf_return` excepted: any thread); the states are [§6's](#lent-buffers). Pointer arguments (`id`, `ptr`, `size`) must be valid or NULL; NULL gives -EINVAL.

| Call | Returns, in the order checked |
|---|---|
| `int ratio_buf_alloc(int64_t d, size_t len, uint64_t *id, uint8_t **ptr)` | 0; -EBADF; -EINVAL (`len` above `RATIO_MAX_DATA`, a NULL pointer); -ENOMEM |
| `int ratio_buf_free(int64_t d, uint64_t id)` | 0; -EBADF; -ENOENT (no lent buffer of this driver has `id`); -EBUSY (its op isn't reaped, or is a SEND_ZC the OS hasn't let go of) |
| `int ratio_buf_return(uint64_t id)` (2.4) | Any thread. -ENOENT (id 0); -EBADF (no driver has the id's slot); on the owner's thread, `ratio_buf_free`'s; elsewhere -ENOMEM, or 0 with the free to come ([Giving back](#giving-back-from-any-thread)) |
| `int ratio_driver_push_buf(int64_t d, const struct ratio_op *op, uint64_t id, size_t len)` | push's results, in push's order, with -EINVAL also for an opcode whose data isn't plain bytes; then -ENOENT (no such buffer; id 0); -EBUSY (an op has it); -EINVAL (`len` above its size); then push's -EBUSY (queue full) and -ENOMEM. An input op sends the buffer's first `len` bytes, an output op receives up to `len` into it; `op->len` is ignored |
| `int ratio_driver_take_buf(int64_t d, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size)` | the bytes that arrived; -EBADF; -EINVAL (a NULL pointer); -ENOENT, -EBUSY as take; -EINVAL (data that isn't plain bytes); -ENOMEM (no room to lend). Writes `*id`, `*ptr`, `*size` only on success |
| `struct ratio_bytes ratio_buf_bytes(const struct ratio_lent *lent)` | `{lent->ptr, lent->size}`, or `{non-null, 0}` for none ([Leases](#leases)). Any thread; never fails |
| `int ratio_driver_take_buf_msg(int64_t d, uint64_t user, uint64_t *id, uint8_t **ptr, size_t *size, void *msg, size_t msg_len)` | take_buf's results; on success also writes `msg` as `take_msg` does. `take_buf(d, u, i, p, s)` is `take_buf_msg(d, u, i, p, s, NULL, 0)` |

### `int ratio_driver_notify(int64_t driver)`

Any thread. Ends the owner's current or next `wait` ([`wait`](#int-ratio_driver_waitint64_t-driver-uint32_t-min_complete)). Returns 0 on a live handle (also when a wake is already pending), or -EBADF once closed, stale or made up. Never blocks on the owner. [uring]: under the table lock, a MSG_RING into the driver's ring (`IORING_REGISTER_SEND_MSG_RING`, Linux 6.13): a CQE of the notify's user, result 0, that `reap` swallows. Notifies coalesce: one that finds such a CQE posted and not yet reaped posts none, and the reap that takes the posted one makes the next `wait` not block, so it isn't lost (`sys/proof/genmc/wake.c`). A kernel that refuses MSG_RING gets the eventfd from then on: an 8-byte write, whose one read the driver keeps in the ring, re-armed by `wait` after each wake. `RATIO_URING_OFF=msg_ring` in the environment at open forces the eventfd (docs/IO_URING.md). [kqueue]: `NOTE_TRIGGER` on the kqueue's `EVFILT_USER`, under the table lock.

### Socket helpers

Blocking setup, on any thread; no backend runs these asynchronously. `addr` is a `struct ratio_addr` of `addr_len` bytes ([§3](#3-types)); `ip` and `port` are host byte order. Sockets are close-on-exec and blocking, IPv6 ones `IPV6_V6ONLY` (an IPv4 peer needs an IPv4 socket, as Windows has it by default). Each returns an fd (≥ 0), 0, or -`RATIO_E*`: -EINVAL for an `addr_len` not 120, -EAFNOSUPPORT for a family that is no `RATIO_AF_*`, or that the OS lacks.

| Function | Does |
|---|---|
| `ratio_listen(addr, addr_len, backlog)` | A stream socket bound to `addr` and listening: TCP (`SO_REUSEADDR`, but on Windows), or Unix on a path, which must not exist (-EADDRINUSE). Port 0 picks one. |
| `ratio_listen_shared(addr, addr_len, backlog)` (2.6) | `ratio_listen` with `SO_REUSEPORT` set before the bind (FreeBSD: `SO_REUSEPORT_LB`), so several sockets listen on one TCP address and the kernel gives each connection to one of them, by a hash of its addresses (Linux 6.1 and later first prefers one whose `RATIO_OPT_INCOMING_CPU` is the CPU handling the connection). A plain `ratio_listen` on the same address then fails with -EADDRINUSE. -EOPNOTSUPP on macOS, whose `SO_REUSEPORT` doesn't balance, on Windows, and for a Unix address. |
| `ratio_socket(family)` | An unbound stream socket of the family, for CONNECT. |
| `ratio_bind_datagram(addr, addr_len)` | A datagram socket bound to `addr`: UDP, or Unix. A Unix address of length 0 binds nothing: the socket can send but not be answered. Windows has no Unix datagrams: -EAFNOSUPPORT. [iocp]: UDP sockets have `SIO_UDP_CONNRESET` off, so an ICMP port-unreachable doesn't fail the next receive of an unconnected socket, as on POSIX. |
| `ratio_connect_datagram(fd, addr, addr_len)` | Sets a datagram socket's peer at once (`connect(2)`, which sends nothing): SEND then goes there, and only its datagrams arrive. Returns 0. |
| `ratio_local_addr(fd, addr, addr_len)` | Writes the address `fd` is bound to, as a `struct ratio_addr`. Returns 0. |
| `ratio_tcp_listen(ip, port, backlog)`, `ratio_tcp_socket()` | IPv4 TCP shorthands for `ratio_listen` and `ratio_socket`. |
| `ratio_local_port(fd)` | The port `fd` is bound to. |
| `ratio_pin_thread(first, count)` (2.6) | Pins the calling thread to the CPUs of its affinity mask numbered `first` to `first + count - 1` in the mask's order (`count` 0: `first` to the last), and returns the first one's CPU number. -EINVAL if `first` is past the mask. Other threads keep their masks; a thread the caller starts later inherits the new one. -EOPNOTSUPP but on Linux. Not a socket helper, but blocking setup like them. |
| `ratio_close(fd)` | `close(2)`, but -EBADF for any live driver's fd ([§12](#12-the-drivers-fds)). Returns 0. |
| `ratio_set_option(fd, option, value)` (2.3) | `setsockopt` of a portable `enum ratio_option` to the int `value`, the IPv4 or the IPv6 option by the socket's family (`getsockname`): `RATIO_OPT_GRO` (`UDP_GRO`, Linux), `RATIO_OPT_RECV_TOS` (`IP_RECVTOS` / `IPV6_RECVTCLASS`), `RATIO_OPT_PKTINFO` (`IP_PKTINFO`, macOS `IP_RECVPKTINFO`, FreeBSD `IP_RECVDSTADDR` / `IPV6_RECVPKTINFO`), `RATIO_OPT_TOS` (`IP_TOS` / `IPV6_TCLASS`), `RATIO_OPT_RCVBUF`, `RATIO_OPT_SNDBUF`, `RATIO_OPT_INCOMING_CPU` (2.6, `SO_INCOMING_CPU`, Linux: a CPU number). Returns 0; -EINVAL for an unknown option; -EOPNOTSUPP where the OS has none ([Datagram metadata](#datagram-metadata); [iocp]: all but the buffer sizes); -ENOTSOCK; the OS's error (an option of another level, -ENOPROTOOPT; Linux gives -EOPNOTSUPP for any IP or UDP option on a Unix socket). |

## 10. Completion and cancel

- **Exactly once.** Every push that returned 0 gives exactly one completion while its driver stays open, carrying the op's user unchanged. No completion is ever invented: every reaped `user` names an op in flight (driver_fuzz's model).
- **When.** An op starts at the `wait` after its push. Its completion is reapable after a later (or the same) `wait` returns. An op that would block stays in flight until its fd is ready, it is cancelled, or the driver closes.
- **Order.** None promised, even among ops on one fd. A caller that needs order pushes the second op after reaping the first.
- **Cancel.** A CANCEL with `addr = u` targets one op of this driver with user `u`: the op with data under `u` if there is one, else the first in flight with user `u`. The CANCEL completes under its own user, with 0 (found; the target completes with -ECANCELED), -ENOENT (no such op in flight) or -EALREADY (the target is running and can't be stopped: it completes with its own result, soon). A target that finished before the cancel reached it completes with its own result and the cancel gives -ENOENT. Both completions come; the order between them is not promised. A cancel reaches only the driver it is pushed on: ratio sends each cancel to the ring that submitted the op.
- **Held data of a cancelled op** is taken like any other, after its completion.
- **Cut off by CLOSE.** A CLOSE of this driver cuts off the ops in flight on its fd: each completes with -ECANCELED, or with its own result if it finished before the cut (an op already complete keeps its one completion). Every backend: [uring] queues a cancel of every op of the ring on the fd's file (`IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL`, so also ops on a dup of it) ahead of the close, hard-linked so the close runs after it whatever it finds, and drops the cancel's own completion (user 0 tagged, which no op holds data under); [kqueue] drops the fd's filters at `close` and completes the fd's lists; [iocp] `closesocket` and the last `CloseHandle` abort the handle's I/O, each op with an error of its own, which `iocp.c` reports as -ECANCELED for this driver's ops on the fd. A CLOSE that fails with -EBADF closed nothing and cuts nothing off ([uring]: except an io_uring fd not ratio's, which `IORING_OP_CLOSE` refuses after the cancel ran); after another error the fd is closed all the same (Linux, macOS, FreeBSD) and its ops are cut off. An fd closed any other way (`ratio_close`, another driver's CLOSE, `close(2)`) cuts nothing: its ops run on ([uring], [iocp] on the open file) or wait ([kqueue]) until cancelled. driver_test's `close_cuts_off`.
- [kqueue]: the backend keeps the in-flight list itself; a cancel finds the target there, takes it off its fd's list or deletes its timer, and posts both completions at once (-ECANCELED and 0). Nothing is ever "running" in kqueue, so -EALREADY doesn't occur. [iocp]: `CancelIoEx` makes the target complete with `ERROR_OPERATION_ABORTED`, reported as -ECANCELED. The CANCEL completes when its target does: 0 if the target was cancelled, -EALREADY if it finished with its own result anyway, and -ENOENT at once if `CancelIoEx` found nothing to cancel (the target's completion is on its way). A TIMEOUT is cancelled at once.

## 11. Close

`ratio_driver_close`:

1. Retires the handle: from now on every call on it, `notify` included, gives -EBADF, and its slot may be reopened under a new generation.
2. Unmarks the driver's fds in the bitmap and closes them.
3. Abandons every op: queued ones never start, and in-flight ones are cancelled by the OS. No completion of them is ever delivered.
4. Frees the driver's own memory and the held data of ops reaped and not taken (no OS has those bytes, and no caller a valid pointer to them, a lent one's included), but **leaks the held data of every op still in flight**: the OS may still read or write it after the close returns, so freeing it would be a use-after-free. [uring] A SEND_ZC reaped but still waiting for its notification counts as in flight. LENT buffers are left allocated ([§6](#lent-buffers)). driver_test's `drains`, "close frees reaped data", under LeakSanitizer. [uring]: closing the ring fd cancels its requests asynchronously; the kernel lets go of the buffers at some later point that userspace can't observe. A caller that wants no leak calls `ratio_driver_drain` first (below).

[kqueue]: a readiness backend has done no syscall into a held buffer while the op waits, so it may free held data at close. It may, not must: a binding can't tell. `kqueue.c` leaks it as io_uring does, since `common.c`'s close is every backend's. [iocp]: closing a port does not cancel overlapped I/O, and the ops are on the shared port anyway ([IOCP](#iocp)). Close calls `CancelIoEx` on every op in flight and leaves its record, `OVERLAPPED` and buffer to the router thread, which frees them when the op's completion comes; so `iocp.c` frees in-flight held data once the OS lets go of it, leaks the held data of ops that were queued and not started, and frees that of ops completed and not taken, as `common.c`'s close does for every backend.

### `int ratio_driver_drain(int64_t driver, int32_t timeout_ms)`

Owner only (2.1). Makes the following `close` leak nothing, for a process that opens and closes drivers for as long as it runs (libuv's `uv_close` gives the same guarantee):

1. Pushes one CANCEL for every op with data the OS still has (user 0; its completion is dropped like the rest).
2. Waits, reaps and takes until no data is held: every op with data has completed, and the OS let go of its data ([uring] a SEND_ZC's notification included). Every completion reaped meanwhile, of any op, is dropped, and every op's data taken: a lent buffer is LENT again ([§6](#lent-buffers)).
3. The deadline is a TIMEOUT of drain's own, keyed by a held slot no op holds data under, cancelled and taken before drain returns 0.

| Result | When |
|---|---|
| 0 | nothing is held: `close` now frees every byte the driver has but LENT buffers, which stay the caller's |
| -ETIME | `timeout_ms` (≥ 0) passed first; what is still held stays held, and close leaks it as above. Call again to go on |
| -EBADF | stale, made-up or foreign handle |
| -ENOMEM | out of memory for a cancel or for drain's own TIMEOUT. A refused TIMEOUT ends drain at once with its error, rather than wait with no deadline; what is held stays held |

`timeout_ms` < 0 waits as long as the OS takes: an op no cancel stops (a file read on [uring], already running) still ends. Ops without data are neither cancelled nor waited for: they hold no driver memory, and `close` abandons them as before. Call it after the last push: an op pushed by another path meanwhile isn't cancelled. driver_test's `drains`: ops pending, an idle driver, a timeout (with a test hook that turns the cancels off), a refused TIMEOUT (a test hook).

## 12. The driver's fds

A driver opens fds for itself ([uring]: the ring and a notify eventfd). Ops on them would break `wait` or `notify`, or let `notify` write into whatever socket reuses a closed number (d2c9af6, cd8b571). So:

- A process-wide bitmap marks every live driver's fds, one bit per fd number below 2^20 (the Linux default `nr_open`). `open` and `close` set and clear the bits together with making and closing the fds, under the table lock.
- `push` gives -EBADF for any op on the pushing driver's own fds (checked without the lock), and for a CLOSE on any live driver's fds (checked under the lock).
- `ratio_close` gives -EBADF for any live driver's fds, checked and closed under the lock, so no driver opens or closes that number in between.
- Other ops on another driver's fds are allowed: reading another driver's eventfd steals a wake at worst.
- `open` gives -EMFILE if its fds would land at or above 2^20.
- A driver's own fds are close-on-exec.

Bindings close every fd ratio may have seen through `ratio_close` or a pushed CLOSE, never `close(2)` directly.

[kqueue]: the kqueue is the driver's only fd (notify is `EVFILT_USER`), and goes in the bitmap. [iocp]: fds are handle values ([IOCP](#iocp)), so the bitmap holds them too. A driver's fds are its own port and the shared port; the shared port and the AFD device, which belong to no one driver, are marked for good (`keep_driver_fd`), so CLOSE and `ratio_close` refuse them while the process lives. Ports are not inherited. [epoll]: the epoll fd and a notify eventfd, both in the bitmap and close-on-exec, as io_uring's ring and eventfd.

## 13. Conformance

- `driver_test.c` is the contract as tests. Everything above its `io_uring only` section must pass on every backend; that section runs only on Linux and checks the io_uring backend's own choices (queue rounding, wait's count), and the `IOCP only` section runs only on Windows, through the test hooks (the router's life, failed reposts). `make test` builds it from the sources with `-DRATIO_TEST_HOOKS`.
- `driver_fuzz.c` drives random call sequences with a model of this contract: completions name only ops in flight; take frees only reaped data and never refuses data whose every op completed; every op completes once the rest are cancelled; the driver's fds are refused; notify always wakes. Run it under ASan and UBSan with leak checks off (close leaks by design).
- Both build with `sys/Makefile` (`make test`, `make fuzz`) and with Bazel (`//sys:driver_test`). CI (`.github/workflows/driver.yml`) runs both on Linux (io_uring, and epoll forced with `RATIO_BACKEND=epoll`), macOS and FreeBSD (kqueue), and Windows (IOCP). On epoll the `io_uring only` section skips itself.
- Both are C with pthreads; `test_os.h` gives their fixtures per OS. On POSIX: `pipe`, `socketpair`, `/dev/null`, `fcntl`. On Windows: an overlapped named pipe, a loopback TCP pair, `NUL`, and reads and writes that never block (overlapped, cancelled if they would wait); fds a driver opened are found among handle values, which step by 4. driver_fuzz opens and closes one driver before it starts, so the process-wide fds a backend makes at its first open (IOCP's shared port) aren't counted as a driver's own.

## 14. Writing a backend

1. Add `sys/iocp.c` (or another) implementing `ratio_driver_wait`, `ratio_driver_reap` and the five hooks at the bottom of `common.h`: `backend_open`, `backend_close`, `backend_notify`, `backend_room`, `backend_queue`. `common.c` gives the rest: open, close, notify, push and take over the handle table with generations and owner threads, the fd bitmap, the held table keyed by the low 32 bits with the reserved users, and the size-class buffers. They are the contract's memory and thread rules; only the OS code differs. `version.c` gives `ratio_driver_version`, and `posix.c` errors, `ratio_close` and the socket helpers to a POSIX backend.
2. Begin the backend's `struct ratio_driver` with `struct shared`. Its reap calls `reaped` for each op with data's own completion, which lets take free its bytes.
3. Select it by OS: the `select` in `sys/BUILD.bazel` and the `BACKEND_*` line in `sys/Makefile` already name the files.
4. Make `driver_test` and `driver_fuzz` pass unchanged, then enable the backend's CI job.

### kqueue

`kqueue.c`, on macOS and FreeBSD, emulates completions on a readiness API:

- `push` appends the op to the driver's queue (exactly `entries` long). `wait` starts each queued op in push order: NOP, CLOSE, ACCEPT and CANCEL run at once; an I/O op tries its syscall at once, into or from the held buffer; TIMEOUT adds an `EVFILT_TIMER` (`NOTE_NSECONDS`, one-shot). An op whose try would block (`EAGAIN`; `EINPROGRESS` for CONNECT) and every READABLE joins its fd's list for `EVFILT_READ` or `EVFILT_WRITE`. Then `wait` calls `kevent` with the changes, blocking until `min_complete` completions are ready (counting a notify, `EVFILT_USER`), and on each event tries the list's ops again. `reap` hands out the completions.
- Two ops waiting on one fd and filter share one knote, since kqueue keys filters by ident and filter: the backend keeps a list per fd and filter, in push order, and arms the filter `EV_ONESHOT` whenever the list is not empty. Every READABLE on the list completes when it fires (POLLIN, with POLLHUP at end of stream), so cancelling one waiter never strands another.
- **Blocking fds.** RECV and SEND take `MSG_DONTWAIT`, so a blocking socket stays blocking. READ and WRITE have no per-call flag: they set `O_NONBLOCK` on the fd, which changes the open file for every holder. ACCEPT sets it on the listener. CONNECT sets it for the `connect` call alone and restores the caller's flags.
- **Regular files** (the review's question): kqueue can't wait for a file, and reports one at end of file never readable. READ and WRITE on a file do the `pread`/`pwrite` synchronously at the `wait` that starts them, which never sees `EAGAIN`, and complete at once: a slow disk blocks the owner thread for that call. A READABLE on a file waits for `EVFILT_READ`, which at end of file never fires; use READ. OPENAT, FSYNC, STATX and FTRUNCATE (2.5) are the blocking call at that `wait` too ([Files](#files)).
- **Offsets.** `offset` other than -1 is `pread`/`pwrite`; on a pipe or socket, which has no position, the op falls back to `read`/`write`, as io_uring ignores the offset there.
- **CLOSE** of an fd with ops waiting on it completes them with -ECANCELED ([§10](#10-completion-and-cancel)): kqueue drops the fd's filters at `close`, so they would wait forever or run on whatever file reuses the number. An fd closed any other way (`ratio_close`, another driver's CLOSE, `close(2)`) leaves its ops waiting until cancelled, and a reused number may wake them: close an fd only after its ops completed.
- **Reused numbers.** A list that goes from empty to not empty registers its filter again (`EV_ADD`, which re-arms a live knote), whatever it was before: a cancel that empties a list leaves its one-shot filter armed, and if the fd is then closed the knote goes with it, so a new file on the number would otherwise never be armed (driver_test's `reused_fd`).
- **fds at or above 2^20** can't wait (the lists are indexed by fd, as the bitmap is): an op that would wait on one completes with -EBADF.
- **CANCEL** finds an op with data through its held slot at once; one without data by a scan of the driver's ops in flight.
- macOS has no `MSG_NOSIGNAL`: SEND and SENDTO set `SO_NOSIGPIPE` on the socket first, a syscall per op. FreeBSD uses `MSG_NOSIGNAL`.
- **SENDTO, RECVFROM, RECV_DGRAM, SENDMSG, RECVMSG** are `sendmsg`/`recvmsg` on a `msghdr` built on the stack at each try (SENDMSG's and RECVMSG's with the head's control messages; no GSO or GRO on the BSDs), naming the head's `sockaddr` and the payload after it (RECV_DGRAM: no name, no head); a RECVFROM writes its sender's length into the head as it completes, and either keeps `MSG_TRUNC` with the op for reap. The BSDs give -EISCONN for SENDTO on a connected socket.
- ACCEPT gives a blocking, close-on-exec fd: `accept` then `fcntl(FD_CLOEXEC)` (macOS has no `accept4`), and clears `O_NONBLOCK`, which a BSD `accept` inherits from the listener.
- FreeBSD's `<errno.h>` has no `ETIME`: a fired TIMEOUT gives -`RATIO_ETIME` all the same. Native errors map to `RATIO_E*` by `posix.c`'s table.
- A wake that a `wait` with `min_complete` 0 sees is kept, and ends the next wait that would block.

### epoll

`epoll.c`, on Linux when io_uring is refused or `RATIO_BACKEND=epoll` ([Linux backend](#int64_t-ratio_driver_openuint32_t-entries)), is the kqueue model on epoll; where nothing below says otherwise it does what [kqueue](#kqueue) does (push order, blocking fds, regular files, offsets, CANCEL, fds at or above 2^20, a kept wake).

- **One ABI, chosen at run time.** `uring.c` and `epoll.c` are both in the Linux library; `uring.c` names its hooks `uring_*` and `epoll.c` ends with the table that dispatches `backend_*`, `ratio_driver_wait_min` and `ratio_driver_reap` to the chosen one. One binary then runs in a container that blocks io_uring, and the same proved runtime runs on either for comparison. A compile-time choice would need two builds of every program and could not fall back.
- **Arming.** Each fd has a list of readers and one of writers, oldest first. The fd is armed `EPOLLONESHOT` for `EPOLLIN`, `EPOLLOUT` or both, as its lists need, and armed again (`EPOLL_CTL_MOD`) after it fires while a list is not empty. One-shot rather than edge-triggered: an fd nobody waits on stays quiet, so the wait isn't woken by sockets whose ops are all done, and every arm is a `epoll_ctl` on the file the number names now. `EPOLLERR` and `EPOLLHUP` wake both lists. The cost is one `epoll_ctl` per op that would block ([THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md), 28).
- **Reused numbers.** An fd whose lists both went empty is armed again from scratch on its next op (`MOD`, and `ADD` if the registration went with a closed file: `ENOENT`), so a new file on the number is never left unarmed (driver_test's `reused_fd`).
- **CLOSE** completes the fd's waiting ops with -ECANCELED, and forgets its registration.
- **fds epoll refuses** (`EPERM`: regular files, directories) are always ready: their ops are tried as if the fd fired, so a READABLE on a file gives POLLIN, as io_uring's poll does. An op that would still block there fails with the error.
- **TIMEOUT** is a deadline on `ratio_clock_ns` in an unordered list, scanned each round of `wait` (ratio keeps its own timers and uses wait_min's `max_ns` instead); the earliest bounds `epoll_pwait2`, in nanoseconds. A kernel before 5.11 or a filter without it gets `epoll_wait`, in milliseconds rounded up.
- **notify** writes the eventfd, which is in the epoll set level-triggered; the wait that sees it reads it back to zero.
- **ACCEPT** sets `O_NONBLOCK` on the listener and calls `accept4(SOCK_CLOEXEC)`: the new fd is blocking, as Linux's accept never inherits the flag.
- **CONNECT**: `EINPROGRESS` waits for writable, then `SO_ERROR`. A Unix listener's full backlog gives `EAGAIN` and leaves the socket unconnected and writable at once, so the CONNECT tries again every millisecond on the deadline list until it connects or fails (io_uring blocks a kernel worker instead); a CLOSE cuts it off too.
- **SEND, SENDTO** take `MSG_DONTWAIT | MSG_NOSIGNAL`; **SEND_ZC** is a SEND, and `take_msg` flags every one `RATIO_MSG_COPIED` (`MSG_ZEROCOPY`'s notifications come on the error queue, which nothing here waits on).
- **RECVFROM, RECV_DGRAM, RECVMSG** are `recvmsg` as on kqueue; `MSG_TRUNC` in the reply flags the op.
- **Datagram batches** (2.3): neighbouring datagram ops on one fd and side go to the kernel together, up to 64: consecutive queued sends (SENDTO, SENDMSG) in one `sendmmsg` as `wait` starts them, and receives (RECVFROM, RECV_DGRAM, RECVMSG) in one `recvmmsg`, as `wait` starts them and again from the fd's list of readers when it fires. Of the ops a call didn't reach, the first gets its error if the call moved none, or else a send is tried alone, to give the error that stopped it; the rest wait. Each op still completes alone, with its own result. driver_test's `datagram_meta` pushes four receives before four sends, so both paths run.
- `open` takes `entries` 1 to 32768, as io_uring; the queue is exactly `entries` long and `wait` returns the number of ops it started (the io_uring section's rounding and counts don't apply).

### IOCP

`iocp.c`, on Windows (mingw-w64: MSYS2's clang or gcc; it uses GNU C builtins, so not MSVC's `cl`):

- **One port for the process.** Windows binds a handle to one completion port for life (`CreateIoCompletionPort`), and ratio uses an fd on whichever worker polls it, so a socket meets several drivers. Per-driver ports with "a socket stays with the driver of its first op" would break work stealing; `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` doesn't lift the binding; `ProcessSocketNotifications` (Windows 11 and Server 2022 on) is readiness, not completion, and re-registering moves a socket between ports at a cost per move; the IoRing API (Windows 11 22H2 on) does file reads and writes, not sockets. So every handle an op touches is bound to one shared port (an already-bound handle gives `ERROR_INVALID_PARAMETER`, taken as bound here), each op's record names its driver, and a router thread dequeues the shared port and reposts each completion to its driver's own port. A driver waits only on its own port, which also takes notify (`PostQueuedCompletionStatus`, one packet at a time: notifies coalesce). The cost is a hop per completion: a repost and a second dequeue, and the table lock per batch of up to 64 (THROUGHPUT_NERFS.md, 19).
- **The router's life.** It runs while any driver is open: the last close posts it a stop, and it exits unless a driver opened since; the next open starts a new one. Its decisions are under the table lock, with the open and close that count drivers. It holds the module it runs in (`GetModuleHandleEx`) and exits through `FreeLibraryAndExitThread`, so a DLL unloaded once its drivers closed never runs code that is gone. The shared port stays: every handle bound to it is bound for life. Completions of closed drivers' ops that arrive while no router runs wait in the port for the next. A packet that names no driver entry (a caller's own I/O on a bound handle, against the rule below) is left alone.
- **A failed repost** (the driver's port out of memory) loses nothing and frees nothing still linked: the record stays in its driver's list of ops in flight and goes on the driver's pending stack, which `wait` drains after each dequeue; the router then tries to post a wake. Test builds (`-DRATIO_TEST_HOOKS`, `make test`) can make reposts fail (`ratio_test_failed_reposts`) and see the router's thread id (`ratio_test_router`), for driver_test's IOCP section.
- **fds** are `HANDLE` or `SOCKET` values as `int32_t`. Windows keeps handles in 32 bits (sign-extended, so 32- and 64-bit processes can share them) and makes them multiples of 4: an fd below 0 or not a multiple of 4 names nothing and gives -EBADF. The socket helpers give `SOCKET`s; ACCEPT's result is one. A handle given to an op must be overlapped (sockets are; files and pipes need `FILE_FLAG_OVERLAPPED`): READ, WRITE and READABLE on a synchronous handle give -EINVAL, since they would block the owner. The caller must not bind a handle to its own port, nor issue overlapped I/O on it without the low bit of `hEvent` set, or its completions would reach ratio's port.
- **Starting ops.** `wait` starts each queued op in push order. NOP, CLOSE, ACCEPT and CANCEL complete at once. READ and WRITE are `NtReadFile`/`NtWriteFile` (not `ReadFile`, which hides the status): a call that fails with an NT error queues no packet and completes at once; any other status, warnings included, completes through the port. Winsock calls queue none on an immediate failure either. A pipe whose writer closed reads as end of file (0), and READABLE sees it as a hang-up (1).
- **Offsets.** Pipes and sockets ignore the offset. An overlapped file has no current position, so -1 can't mean it: a WRITE at -1 appends (`FILE_WRITE_TO_END_OF_FILE`), a READ at -1 fails with -EINVAL. Give files explicit offsets.
- **ACCEPT** makes the listener non-blocking (`FIONBIO`) and calls `accept`: -EAGAIN when none waits. The new socket is made blocking and not inherited. `AcceptEx` would wait, which ACCEPT never does.
- **READABLE** on a socket is `IOCTL_AFD_POLL` on an AFD device the backend opens once (`\Device\Afd\Ratio`), as wepoll, mio and libuv do, for data, a connection, a hang-up or a reset; several READABLEs on one listener all complete. On another handle it is a zero-byte read, which completes when data arrives. A poll ended only by the socket's local close gives -ECANCELED, as any op a CLOSE cuts off ([§10](#10-completion-and-cancel)).
- **CONNECT** binds the socket to the family's any-address if it isn't bound (ConnectEx needs that), then `ConnectEx`, then `SO_UPDATE_CONNECT_CONTEXT`. ConnectEx is TCP's: a Unix socket's CONNECT is a `connect` with the socket non-blocking for the call, then, if it would block, an `IOCTL_AFD_POLL` for `AFD_POLL_SEND` (connected) or `AFD_POLL_CONNECT_FAIL` (the socket's `SO_ERROR`), as mio connects. The socket is left blocking, as `ratio_socket` makes it, so later overlapped ops run as on any socket; the worker never waits in `connect`. driver_test's `pending_connect` connects to a full listener that doesn't accept yet, and a TIMEOUT pushed after it completes meanwhile, on every backend; a Unix address on a socket of another family gives -EAFNOSUPPORT at once, as on Linux, and leaves its mode alone.
- **Unix sockets**: stream only (Windows 10 1803 on, `afunix.h`). `ratio_bind_datagram` on a Unix address gives -EAFNOSUPPORT. ACCEPT, READABLE, RECV and SEND work on Unix streams as on TCP.
- **SENDMSG, RECVMSG** (2.3) are SENDTO and RECVFROM: no control messages, so push refuses GSO, a `tos`, a `local` or an `ifindex` with -EOPNOTSUPP, a RECVMSG's `ratio_dgram` names the sender, the truncation and nothing else, and `ratio_set_option` sets only the buffer sizes. `WSASendMsg` and `WSARecvMsg` with `IP_PKTINFO`, `IP_ECN` and `UDP_SEND_MSG_SIZE` / `UDP_RECV_MAX_COALESCED_SIZE` would lift this; not yet done.
- **SENDTO, RECVFROM** are `WSASendTo`/`WSARecvFrom`, overlapped, on the head's `sockaddr` and its length, which stay put until the packet comes. A datagram longer than the buffer completes with NT's warning `STATUS_BUFFER_OVERFLOW` (Winsock's `WSAEMSGSIZE`), its head received: RECVFROM gives the count and `RATIO_MSG_TRUNC`; RECV_DGRAM, a plain `WSARecv`, the same with no sender. A warning's packet comes even when the call fails at once with it, so an immediate `WSAEMSGSIZE` counts as started, as any warning does for `NtReadFile`.
- **TIMEOUT** is a deadline on `QueryPerformanceCounter` in a per-driver list; `wait` fires the due ones and sleeps at most until the next. Waits are in milliseconds, rounded up.
- **SEND** never raises a signal (Windows has none); a reset or shut-down peer gives -ECONNRESET or -EPIPE.
- `ratio_tcp_listen` sets no `SO_REUSEADDR`: on Windows it lets another socket take the port, and Windows binds over `TIME_WAIT` without it.
- Results are NTSTATUS (through `RtlNtStatusToDosError`), Win32 or WSA errors, mapped by `iocp.c`'s table to `RATIO_E*` ([Errors](#errors)): `ERROR_NETNAME_DELETED` (a reset) to -ECONNRESET, `ERROR_OPERATION_ABORTED` to -ECANCELED, and so on.
- The table lock is an SRW lock on Windows (`common.c`): winpthreads' mutex makes a handle when first contended, which the tests would take for a driver's fd.

### Errors

`driver.h` defines every error as a `RATIO_E*` constant, in one table, `RATIO_ERRORS`. The values are Linux's (asm-generic) numbers, fixed for every OS: EAGAIN is `RATIO_EAGAIN` = 11 on macOS too, where the native EAGAIN is 35, and FreeBSD, which has no ETIME, still gives `RATIO_ETIME` = 62. Results and errors are always negated: -`RATIO_EBADF`.

- A backend translates every native error it returns, its own and the OS's in op results (a RECV's reset connection is -`RATIO_ECONNRESET` everywhere). A native error with no row in the table becomes -`RATIO_EIO`.
- [uring]: the identity. `uring.c` checks at compile time that each value equals Linux's `<errno.h>`, so kernel results pass through as they are. It does not narrow them: a Linux error outside the table (say -EFAULT) may reach a binding, which treats any unknown negative result as `RATIO_EIO`. On a Linux port whose numbers differ (alpha, MIPS, SPARC, PA-RISC), the check fails the build until the backend translates.
- Adding a row is a minor version; a value never changes.

The set, by who gives it:

| Error | Value | Given by |
|---|---|---|
| `RATIO_EPERM` | 1 | open (the OS forbids the backend). [ratio]: also ratio's own "submitted off a worker" |
| `RATIO_ENOENT` | 2 | take (no data held); CANCEL's result (no such op) |
| `RATIO_EINTR` | 4 | wait (a signal) |
| `RATIO_EIO` | 5 | any op result or call, for a native error with no row here |
| `RATIO_EBADF` | 9 | every driver call on a bad handle; push on a driver's fd; ops on a bad fd; ratio_close |
| `RATIO_EAGAIN` | 11 | ACCEPT with no connection waiting; wait (OS short of resources); other ops that would block on a non-blocking fd |
| `RATIO_ENOMEM` | 12 | open, push; any op the OS runs out of memory for |
| `RATIO_EBUSY` | 16 | push (queue full), take (not reaped yet), wait (completion queue full) |
| `RATIO_EEXIST` | 17 | push (the user's slot holds data) |
| `RATIO_EINVAL` | 22 | open (entries), push (opcode, sizes, reserved users); ops with bad arguments |
| `RATIO_EMFILE` | 24 | open (1024 drivers, fds at or above 2^20, out of fds); ACCEPT, socket helpers |
| `RATIO_ENOSYS` | 38 | open (no usable backend) |
| `RATIO_ETIME` | 62 | TIMEOUT, when it fires |
| `RATIO_EALREADY` | 114 | CANCEL's result (the target is running) |
| `RATIO_ECANCELED` | 125 | any op's result, once cancelled |
| `RATIO_EACCES`, `RATIO_EISDIR`, `RATIO_ENFILE`, `RATIO_EFBIG`, `RATIO_ENOSPC`, `RATIO_ESPIPE`, `RATIO_EROFS` | 13, 21, 23, 27, 28, 29, 30 | READ, WRITE, CLOSE and file op results, socket helpers |
| `RATIO_ENOTDIR`, `RATIO_ENAMETOOLONG`, `RATIO_ELOOP` | 20, 36, 40 | OPENAT's result (2.5) |
| `RATIO_EPIPE` | 32 | SEND, WRITE on a closed peer or pipe |
| `RATIO_EAFNOSUPPORT` | 97 | push (an address whose family is no `RATIO_AF_*`); socket helpers (that, or a family the OS lacks: Unix datagrams on Windows) |
| `RATIO_EDESTADDRREQ` | 89 | SENDMSG to family NONE on a socket with no peer (Linux, Windows); 2.3 |
| `RATIO_ENOPROTOOPT` | 92 | `ratio_set_option` (an option the socket's protocol lacks); 2.3 |
| `RATIO_ENOTSOCK`, `RATIO_EMSGSIZE`, `RATIO_EOPNOTSUPP`, `RATIO_EADDRINUSE`, `RATIO_EADDRNOTAVAIL`, `RATIO_ENETDOWN`, `RATIO_ENETUNREACH`, `RATIO_ECONNABORTED`, `RATIO_ECONNRESET`, `RATIO_ENOBUFS`, `RATIO_EISCONN`, `RATIO_ENOTCONN`, `RATIO_ETIMEDOUT`, `RATIO_ECONNREFUSED`, `RATIO_EHOSTUNREACH`, `RATIO_EINPROGRESS` | 88, 90, 95, 98 to 101, 103 to 107, 110, 111, 113, 115 | socket op results (ACCEPT, CONNECT, RECV, SEND, SENDTO, RECVFROM, RECV_DGRAM, SEND_ZC, READABLE, SENDMSG, RECVMSG) and socket helpers; -EOPNOTSUPP also push of a SENDMSG and `ratio_set_option` |

The per-call tables in [§9](#9-functions) list each call's own errors; op results may be any row.

[ratio]: `src/sys.rt`'s `EAGAIN`, `EIO`, `EBUSY` and `EPERM` are these constants. Its `check` hands the value to `io::Error::from_raw_os_error`, whose meaning is the host's: right on Linux, and a binding on another OS translates `RATIO_E*` back to the host's number first.
