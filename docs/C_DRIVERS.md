# How the fast C I/O libraries behave, against ratio's driver

A survey of the fastest and most capable C (and C-ABI) I/O libraries, to compare with `sys/` and borrow from. Written 2026-12. Read with `sys/CONTRACT.md` and `THROUGHPUT_NERFS.md`.

Each claim carries a mark:

- **[V]** verified in a primary source read for this note: the library's source, its official docs, or the author's own text (linked).
- **[R]** recalled from earlier reading of the source or docs; not re-read here.
- **[I]** inferred: an argument, not a reading.

What ratio costs today, so the ideas below can be weighed (from `THROUGHPUT_NERFS.md`, "The account", 64 × 16 KB, one worker): 74% of CPU is kernel work any io_uring server pays; the driver's two `memcpy`s and its pool are 5.9% (#3); locks 3.6% (#2, #24); the fairness cap leaves 11% of kernel time on cold sockets (#23). Already measured on the bare ring and **not** a win there: registered buffers, registered files, a registered ring fd, no SQ array (all within 1%), and multishot receive over a provided-buffer ring (15–27% slower).

## 1. The libraries, one by one

### liburing (axboe) and its examples

| Topic | Behaviour |
|---|---|
| Buffers | Caller-owned by default: the SQE holds the caller's pointer, which must stay valid until the CQE [V, `examples/send-zerocopy.c`]. Three driver/kernel-owned alternatives: **provided-buffer rings** (`io_uring_register_buf_ring`, 5.19; "vastly more efficient" than the 5.7 `PROVIDE_BUFFERS` op): the kernel picks a buffer from a group at receive time and names it in the CQE; an empty group gives `-ENOBUFS`, which is not fatal [V, [networking 2023](https://github.com/axboe/liburing/wiki/io_uring-and-networking-in-2023)]. **Incremental consumption** (`IOU_PBUF_RING_INC`, 6.12): a receive takes only the bytes it needs from a large buffer, and `IORING_CQE_F_BUF_MORE` says the buffer comes back at the next offset [V, [6.11/6.12](https://github.com/axboe/liburing/wiki/What's-new-with-io_uring-in-6.11-and-6.12)]. **Registered (fixed) buffers** (`io_uring_register_buffers`, `*_FIXED` ops): pinned once, no per-op page lookup [V, `send-zerocopy.c` `cfg_fixed_buf`]. **zcrx** (zero-copy receive): payloads land in an app-owned area, returned through a refill ring; needs NIC header split and flow steering, and `SINGLE_ISSUER` + `DEFER_TASKRUN` [V, [kernel docs](https://docs.kernel.org/networking/iou-zcrx.html)]. |
| Bundles | One recv fills several provided buffers in one trip through the stack; send bundles send from a ring of provided buffers and remove the need to serialise sends on a socket (6.10) [V, [6.10](https://github.com/axboe/liburing/wiki/What's-new-with-io_uring-in-6.10)]. Numbers: proxying 32-byte packets across three machines on 10 G, send ring alone 3462 ms / 1183 Mbit, with bundles 844 ms / 4853 Mbit (4.1×) [V, [RFC cover letter, LWN](https://lwn.net/Articles/964960/)]. |
| Batching | `io_uring_submit_and_wait`: reap, prep, then submit and wait in one syscall [V, networking 2023]. `examples/proxy.c` loops `io_uring_submit_and_wait_timeout(ring, &cqe, wait_batch, ts)`, walks every CQE with `io_uring_for_each_cqe`, and advances the CQ head once per batch (`io_uring_cq_advance`), "more efficient" than `io_uring_cqe_seen` per CQE. With `DEFER_TASKRUN`, waiting for N CQEs "can provide a substantial reduction in context switch rate"; `-w8 -t250` returns after 8 events or 250 µs [V, `proxy.c` `__event_loop`]. Min-timeout waits (6.12): return after `n` events, or after `t` with at least one [V, 6.11/6.12]. |
| Threading | A ring per thread; sharing a ring is discouraged. `SINGLE_ISSUER` (one submitter) and `DEFER_TASKRUN` (6.1: task work runs only when the app waits, so it controls batching; needs `SINGLE_ISSUER`) are the recommended setup; `COOP_TASKRUN` (5.19) is the fallback, avoiding the IPI on task work [V, networking 2023]. Cross-ring messages and wakeups: `IORING_OP_MSG_RING` (5.18; fds from 6.0) [V, networking 2023]. No work stealing: the library has no scheduler. |
| Cancel / close | `io_uring_prep_cancel_fd` per connection, then a `shutdown` linked to `close` [V, `proxy.c` `queue_cancel`, `queue_shutdown_close`]. Freeing memory the kernel still holds is the caller's bug; nothing protects it [V, by absence in the API]. Exiting the ring cancels asynchronously [R]. |
| Partial writes, backpressure | A short send is the caller's to resubmit. `proxy.c` serialises sends per socket (a two-vec swap for `sendmsg`) to avoid reordering, and counts `snd_shrt`, `snd_enobufs`, `snd_busy` [V]. Bundles with a send ring replace that serialisation [V, 6.10]. Backpressure: provided-buffer exhaustion (`-ENOBUFS`) is the receive-side signal; `proxy.c` re-arms after replenishing [V, `recv_enobufs`]. |
| Timers | Kernel `IORING_OP_TIMEOUT`, `LINK_TIMEOUT`, and timeouts on the wait itself; absolute timeouts and clock choice in 6.12 [V, 6.11/6.12]. |
| Portability | None: Linux only. |
| Numbers | SEND_ZC beats plain send above roughly 3000-byte packets on 6.10 [V, 6.10]. Bundles above. |

`examples/io_uring-udp.c`: one multishot `recvmsg` (`io_uring_prep_recvmsg_multishot` with `MSG_TRUNC`) over a provided-buffer ring of 4 KB buffers; the kernel writes an `io_uring_recvmsg_out` header (name length, payload length, flags) at the front of the chosen buffer, the buffer goes back to the ring after the reply is sent; setup `SUBMIT_ALL | COOP_TASKRUN | CQSIZE`, loop `io_uring_submit_and_wait(ring, 1)` [V].

### libuv

| Topic | Behaviour |
|---|---|
| Buffers | Reads: `alloc_cb` lets the caller hand a buffer per read; "the callee is responsible for freeing the buffer, libuv does not reuse it". Writes: "the memory pointed to by the buffers must remain valid until the callback gets called" (caller-owned, held) [V, [stream docs](https://docs.libuv.org/en/v1.x/stream.html)]. |
| Batching | Network I/O is readiness (epoll, kqueue, event ports) or IOCP [V, [design](https://docs.libuv.org/en/v1.x/design.html)]. On Linux, io_uring is used for file ops and to batch `epoll_ctl` calls, not for sockets; SQPOLL is off by default; disabled on old or buggy kernels, ppc64, 32-bit ARM, Android; `UV_USE_IO_URING` overrides [V, `src/unix/linux.c` `uv__use_io_uring`; [ChangeLog](https://github.com/libuv/libuv/blob/v1.x/ChangeLog)]. |
| Threading | One loop per thread, not thread-safe; `uv_async_send` is the cross-thread wake [V design; R for async]. One global thread pool for files, DNS and `uv_queue_work` [V]. No work stealing. |
| Cancel / close | `uv_close(handle, cb)`: in-progress requests (`uv_write_t`, `uv_connect_t`) are cancelled and their callbacks run with `UV_ECANCELED`; `close_cb` runs asynchronously, afterwards; "the memory can only be released in close_cb or after it has returned" [V, [handle docs](https://docs.libuv.org/en/v1.x/handle.html)]. |
| Partial writes | `uv_write` queues and completes whole; `uv_try_write` writes what it can now, possibly fewer bytes, or `UV_EAGAIN` [V]. `write_queue_size` exposes queued bytes, the caller's backpressure signal [V]. |
| Timers | A binary min-heap (`heap-inl.h`) [R]. The loop runs due timers before and after polling; poll timeout is the nearest timer [V design]. |
| Portability | Readiness on Unix, completion on Windows, unified at the callback level (`uv_read_cb`, `uv_write_cb`); the Windows TCP path uses AFD polling for some cases, as ratio's `iocp.c` does [R]. |

### libxev (Zig, C ABI)

| Topic | Behaviour |
|---|---|
| Buffers | Caller-owned: a `ReadBuffer`/`WriteBuffer` is a slice or a small inline array inside the `Completion`; the SQE points at it [V, `src/backend/io_uring.zig`]. "Zero runtime allocations": the caller owns every `Completion` [V, [README](https://github.com/mitchellh/libxev)]. |
| Batching | io_uring backend: if nothing is queued, one `submit_and_wait`; else a non-waiting submit, then `copy_cqes` into a 128-entry stack array [V, `io_uring.zig` `run`]. |
| Threading | A loop per thread [R]; a thread pool that "can be shared across multiple threads and event loops" for what a backend can't do async [V README]. |
| Cancel / close | `user_data` is the `Completion`'s address; a callback returns `.disarm` or `.rearm`. The completion must outlive the op: the caller's rule [V, `io_uring.zig`]. |
| Timers | io_uring: kernel timeouts; kqueue and epoll: an intrusive **pairing heap**, "instead of the EVFILT_TIMER because it avoids a lot of syscalls in the case where there are a LOT of timers" [V, `src/backend/kqueue.zig`, `src/heap.zig`]. |
| Portability | Proactor API on every backend (io_uring, epoll, kqueue, WASI); Windows "planned" in the README [V]. |
| Numbers | None published: "I won't post specific benchmark results until I have a better environment" [V]. |

### libevent and libev

| Topic | libevent | libev |
|---|---|---|
| Buffers | `evbuffer`: a library-owned chain of chunks. Copy avoidance by **lending**: `evbuffer_reserve_space` hands out writable library memory, `evbuffer_commit_space` publishes it; `evbuffer_peek` gives pointers into it without copying; `evbuffer_add_reference` takes caller memory with a free callback; `evbuffer_add_file` uses sendfile [V, [buffer.h](https://libevent.org/doc/buffer_8h.html)]. | None: readiness only, the caller does `read`/`write` [R]. |
| Batching | One `epoll_wait`/`kevent` per loop turn; changes batched into the next `kevent` [R]. | Same; fd changes coalesced per turn [R]. |
| Threading | One `event_base` per thread, or locked with `evthread_use_pthreads` [R]. | "One common way to use libev with threads is indeed to create one loop per thread"; `ev_async` wakes another loop [V, [ev.pod](https://metacpan.org/dist/EV/view/libev/ev.pod)]. |
| Partial writes, backpressure | `bufferevent` write and read **watermarks**: reading stops at the high mark, the write callback fires at the low mark [R]. | The caller's. |
| Timers | Min-heap, plus "common timeouts": timers of one duration in a FIFO list, O(1) [R]. | 4-ary heap with cached deadlines (`EV_USE_4HEAP`); the docs advise one list for timers of equal duration and lazy re-arming [R]. |
| io_uring | none [R]. | `EVBACKEND_IOURING` exists but "is slower than epoll, so it is not used by default" [V, ev.pod]. |

### Seastar (C++)

| Topic | Behaviour |
|---|---|
| Model | Shared-nothing: one reactor thread per core, memory per core, cross-core calls through SPSC message queues (`smp`), no locks on the fast path [R; the [networking page](https://seastar.io/networking/) names "zero-lock"]. |
| Backends | `linux-aio` (the default for files), `epoll`, `io_uring`, and an io_uring variant with SQPOLL (`IORING_SETUP_SQPOLL`, `SQ_AFF`, `ATTACH_WQ`) [V, `src/core/reactor_backend.cc`]. Networking: POSIX sockets, or a native user-space TCP stack over DPDK, "no data copying ever occurs" [V, networking page]. |
| Buffers | `temporary_buffer` with a deleter: reference-counted, library-owned, handed to the app without a copy [R]. |
| Batching | The reactor polls in a loop (pollers for I/O, SMP queues, timers) and submits once per turn; it busy-polls before sleeping [R]. |
| Timers | `timer_set`: buckets by exponent of time-to-expiry, "optimized for timer non-delivery by deferring sorting cost until expiry", since TCP timers are usually cancelled first [V, `include/seastar/core/timer-set.hh`]. |
| Backpressure | Futures plus I/O scheduler shares (`fair_queue`) for disk [R]. |

### nginx and h2o

| Topic | nginx | h2o |
|---|---|---|
| Loop | One single-threaded worker process per core; epoll edge-triggered, kqueue, IOCP (partial); `SO_REUSEPORT` per worker [R]. | One `h2o_evloop` per thread; epoll/kqueue [R]. io_uring is used only for `splice` when serving files, with `h2o_io_uring_batch_size` defaulting to 1 [V, `include/h2o/io_uring.h`, `lib/common/io_uring.c`]. |
| Buffers | Pool per request/connection, `ngx_chain_t` of buffers, sendfile for files [R]. | `h2o_buffer_t`, library-owned, with prototypes per size [R]. |
| Partial writes | `writev`/`sendfile` until `EAGAIN`, keep the rest of the chain, wait for writable [R]. | `h2o_socket_write` tries at once and queues the rest [R]. |
| Timers | Red-black tree (`ngx_event_timer_rbtree`) [R]. | Hierarchical **timer wheel**, 32 slots per wheel (`H2O_TIMERWHEEL_BITS_PER_WHEEL 5`), entries in linked lists with absolute deadlines [V, `include/h2o/timerwheel.h`]. |

### picoev

Flat array indexed by fd for callbacks; timeouts as a **ring of 128 bit vectors**, one per second, sliding every second (coarser beyond 128 s), on the premise that network timeouts needn't be precise; select, epoll, kqueue; claims faster than libevent and libev on libev's benchmark [V, [README](https://github.com/kazuho/picoev)].

### TechEmpower's C entries

The top plaintext and JSON entries in C (h2o, libreactor) and C++ (lithium, drogon) are epoll servers, one loop per core with `SO_REUSEPORT`, pipelining many responses into one `write` [R]. Their lesson is batching per syscall, not io_uring.

### DPDK and F-Stack (upper bound)

Kernel bypass: user-space TCP (F-Stack ports FreeBSD's) with an epoll/kqueue-like API; F-Stack claims "10 million concurrent connections, 5 million RPS, 1 million CPS" on a 40 GbE XL710 [V, [README](https://github.com/F-Stack/f-stack)]; DPDK aims at under 80 cycles per packet [V, Seastar networking page]. It removes the 74% kernel share that bounds ratio, at the price of owning the NIC and the stack. Out of scope for ratio.

## 2. Side by side

| | Buffers | Enters per loop | Per-thread | Close safety | Timers | Unifies readiness and completion? |
|---|---|---|---|---|---|---|
| **ratio** | driver-owned, copy in/out, size-class pool | one `io_uring_enter` (submit + GETEVENTS) per `wait` | yes, owner-checked | generation handles; in-flight buffers leaked, never freed under the OS | a hierarchical wheel per worker in the runtime; its earliest deadline, plus 50 µs of slack, bounds the wait (`wait_min`'s `max_ns`). The driver's TIMEOUT op stays for other bindings | yes: completion contract, kqueue emulates it |
| liburing | caller; pbuf rings; fixed; zcrx | one, `submit_and_wait[_timeout]` | yes | caller's rule | kernel | no (Linux) |
| libuv | caller (read via `alloc_cb`) | one poll per turn | yes | `uv_close` + `close_cb`, requests get `ECANCELED` | binary heap | yes, at the callback level |
| libxev | caller, `Completion` | one when nothing queued, else two | yes | caller's rule | kernel / pairing heap | yes, proactor everywhere |
| libevent | library chain, lending API | one | yes | refcounted bufferevents | heap + common timeouts | readiness only |
| Seastar | library, refcounted | per turn, busy-polls | per core, shared-nothing | futures keep buffers alive | bucketed `timer_set` | yes |
| h2o | library | one | yes | n/a | timer wheel | readiness only for sockets |

## 3. What ratio already does as well or better

1. **A written, tested contract across three OSes.** None of the others specifies completion semantics as tightly: exactly one completion per accepted push, cancel results (0, -ENOENT, -EALREADY), CLOSE cutting off the fd's ops on every backend, one errno table on every OS, a conformance test and a model-checked fuzzer (`CONTRACT.md` §10, §13). libuv is the nearest, and it is readiness on Linux; libxev has no Windows backend [V README]. [I, from the sources above]
2. **Memory safety by construction.** liburing and libxev put the caller's pointer in `user_data` and the SQE; libuv requires write buffers to live until the callback [V]. ratio never keeps a caller pointer: generation-checked handles, owner-thread checks, tagged users, the fd bitmap. A dropped future or a bad handle cannot make the kernel write into freed memory.
3. **Axboe's ring setup already.** `SUBMIT_ALL | SINGLE_ISSUER | DEFER_TASKRUN` with fallbacks (`uring.c` `SETUP_FLAGS`), submit and wait in one `io_uring_enter`, the CQ head advanced once per `reap` batch: what `proxy.c` does by hand [V, `uring.c`, `proxy.c`].
4. **CLOSE as a hard-linked cancel-all-on-fd then close**, which `proxy.c` does as separate cancel and shutdown+close SQEs [V].
5. **ACCEPT never waits**, around the cancelled-accept wakeup bug none of the others works around [V, `CONTRACT.md` §8; ISSUES.md].
6. **Truncation never silent** for datagrams on every OS, including Windows' `STATUS_BUFFER_OVERFLOW` [V, CONTRACT.md].
7. **Datagram metadata in one portable struct** (driver 2.3): GSO and GRO, the TOS (ECN) and each datagram's local address and interface, through `RATIO_SENDMSG`/`RECVMSG` and `struct ratio_dgram`, and socket options through `ratio_set_option`; a binding never builds a `cmsg`. On epoll, neighbouring datagram ops go to the kernel in one `sendmmsg` or `recvmmsg`. [CONTRACT.md §8; bench/README.md, "QUIC-sized datagrams"].
8. **Opcode probing at open**: `IORING_REGISTER_PROBE` for every opcode used, falling back to epoll on a kernel short of one.

## 4. What the fastest ones do that ratio doesn't

Ranked by expected benefit to ratio. "Fits" means it keeps "the driver owns every byte the kernel touches" (`CONTRACT.md` §6).

| # | Idea | Source | Expected benefit for ratio | Fits the safety rule? |
|---:|---|---|---|---|
| 1 | **Lend driver buffers instead of copying** (`take` that returns a read-only pointer to the held buffer, valid until a release call; `push` from a buffer the caller filled in a lent slot) | libevent `evbuffer_reserve_space`/`commit_space`/`peek` [V]; Seastar `temporary_buffer` [R]; zcrx's refill ring [V] | Removes #3's two `memcpy`s: up to 5.9% of all CPU at 64 × 16 KB, plus 1.3% kernel cache (`THROUGHPUT_NERFS.md`) [I from those numbers] | Yes for the kernel: the driver still owns and frees. **New axiom for Rattle**: the caller touches driver memory between calls, so "touches only during the call" no longer covers it; the lent region must be refused to the kernel until released (the held slot stays busy) [I] |
| 2 | **Wait for N completions or a minimum time** (`wait(min_complete, min_usec)`) | `proxy.c` `-w8 -t250` with `DEFER_TASKRUN` [V]; min-timeout waits, 6.12 [V] | Fewer context switches and larger reap batches under load; the gain is in the kernel's 74%, unmeasured for ratio [I]. **Taken (driver 2.2, `ratio_driver_wait_min`)**; ratio's own loop measured no gain from gathering and uses only its time bound, for timers (`bench/README.md`, "Gathering completions") | Yes: no buffer change |
| 3 | **Send bundles from a per-socket provided send ring** | 6.10 bundles, 4.1× on 32-byte proxying [V, LWN] | Many small writes become one trip through the stack; also ordering without the runtime serialising sends. Biggest for small-message workloads (RPC, chat), little at 16 KB [I] | Yes: the send ring is driver memory. io_uring only; kqueue/IOCP fall back to one SEND per buffer [I] |
| 4 | **Opt-in SEND_ZC with the buffer freed on the notification CQE** | `send-zerocopy.c` (`F_NOTIF`, `F_MORE`) [V]; faster above ~3 KB on 6.10 [V]; ratio's own bare-ring numbers, −35–53% CPU/MB at 64 KB sends (#26) | Server CPU per MB on large sends; useless under one MSS on loopback (#26) | Yes, if `take` stays -EBUSY until the notification. New opcode, plain SEND on kqueue/IOCP |
| 5 | **Provided-buffer rings for idle receives** (kernel picks the buffer at arrival) | networking 2023 [V]; `io_uring-udp.c` [V]; incremental consumption, 6.12 [V] | **Memory**, not speed: 10 k idle connections need no 16 KB buffer each. Ratio measured it 15–27% slower on throughput (#3, "Checked and not a nerf"), so opt-in for many-idle-connection servers [I] | Yes: the ring is driver memory; `take` copies (or lends, #1) from the chosen buffer. `-ENOBUFS` becomes a new op result to specify |
| 6 | **Drain on close** (cancel all, reap until held is empty, then close), as a call or as the contract's default | libuv `uv_close`: requests end with `UV_ECANCELED`, memory free only after `close_cb` [V] | No leak for processes that open and close workers; no throughput change | Yes: strictly safer |
| 7 | **A user-space timer structure with one kernel TIMEOUT for the earliest deadline** | libxev pairing heap "avoids a lot of syscalls ... a LOT of timers" [V]; h2o wheel [V]; Seastar `timer_set` [V]; picoev [V] | Per-connection idle timeouts cost an SQE and a cancel each today; mostly cancelled before firing (Seastar's premise). Matters with many timers; zero in the benchmarks [I] | Yes. Belongs in the runtime (`src/`), not the driver; IOCP already keeps a list. **Taken in ratio (`src/wheel.rt`)**, tokio's layout, with the wait's time bound (in ns) as the one kernel timer: CPU per timer op −27–86% (`bench/README.md`, "Timers") |
| 8 | **Connected-datagram RECV with truncation**: `recvmsg` with no name (or RECV with `MSG_TRUNC` on Linux, which returns the real length) | `io_uring-udp.c` uses `MSG_TRUNC` and reads flags from `io_uring_recvmsg_out` [V] | Drops #20/#21's 256-byte head and address conversion per datagram for connected sockets [I] | Yes |
| 9 | **COOP_TASKRUN (+ TASKRUN_FLAG) in the fallback chain** | networking 2023 [V]; `io_uring-udp.c` setup [V] | Kernels 5.19–6.0 skip an IPI per task-work item; `uring.c` falls from DEFER_TASKRUN straight to plain SUBMIT_ALL | Yes: a row in `SETUP_FLAGS` |
| 10 | **MSG_RING for worker-to-worker wakes** instead of the eventfd | networking 2023 [V] | Removes the armed eventfd read and its re-arm per wake; ratio measured notify's lock at ±0.5%, so small [I] | Yes if the target's ring fd is checked live under the table lock, as notify is now. Linux only; notify from a non-ring thread still needs the eventfd |

Not worth taking, per ratio's own measurements: registered buffers, registered files, a registered ring fd, `NO_SQARRAY` (all within 1%); multishot receive for throughput; SQPOLL (libuv disabled it by default as "all kinds of buggy" [V, `linux.c`]). Multishot ACCEPT conflicts with "ACCEPT never waits".

## 5. Behaviour the contract should copy

1. **libuv's close semantics** [V]: a close that ends every in-flight op with -ECANCELED and reports once all are done, after which memory is free. ratio has the parts (CLOSE cuts off the fd; `driver_fuzz`'s `drain`); a `ratio_driver_drain` or a drain step in `close` turns §11's leak into a guarantee.
2. **liburing's wait shape** [V]: `wait(min_complete, timeout)` returning after N or after the time, so the runtime chooses its batch, as `proxy.c` does.
3. **Backpressure made visible**: libuv's `write_queue_size` and libevent's watermarks [V/R]. The driver could report held bytes per driver (it already counts `spare_bytes`), letting the runtime stop pushing at a mark instead of at `-ENOMEM`.
4. **Provided-buffer exhaustion as a defined result** if #5 is taken: `-ENOBUFS` is "not fatal ... re-arm after replenishing" [V].
5. **Two-CQE ops** if #4 is taken: the op's result completes it for the caller; `take` stays -EBUSY until the kernel's notification. One rule, the same as `take`'s now.

## Sources

- liburing: [io_uring and networking in 2023](https://github.com/axboe/liburing/wiki/io_uring-and-networking-in-2023), [What's new in 6.10](https://github.com/axboe/liburing/wiki/What's-new-with-io_uring-in-6.10), [6.11 and 6.12](https://github.com/axboe/liburing/wiki/What's-new-with-io_uring-in-6.11-and-6.12), [examples/](https://github.com/axboe/liburing/tree/master/examples) (`proxy.c`, `io_uring-udp.c`, `send-zerocopy.c`, read in full or grepped), [bundles RFC on LWN](https://lwn.net/Articles/964960/), [zcrx kernel docs](https://docs.kernel.org/networking/iou-zcrx.html).
- libuv: [design](https://docs.libuv.org/en/v1.x/design.html), [handle](https://docs.libuv.org/en/v1.x/handle.html), [stream](https://docs.libuv.org/en/v1.x/stream.html), [src/unix/linux.c](https://github.com/libuv/libuv/blob/v1.x/src/unix/linux.c), [ChangeLog](https://github.com/libuv/libuv/blob/v1.x/ChangeLog).
- libxev: [README](https://github.com/mitchellh/libxev), `src/backend/io_uring.zig`, `src/backend/kqueue.zig`, `src/heap.zig`.
- libevent [buffer.h](https://libevent.org/doc/buffer_8h.html); libev [ev.pod](https://metacpan.org/dist/EV/view/libev/ev.pod).
- Seastar: [networking](https://seastar.io/networking/), [reactor_backend.cc](https://github.com/scylladb/seastar/blob/master/src/core/reactor_backend.cc), [timer-set.hh](https://github.com/scylladb/seastar/blob/master/include/seastar/core/timer-set.hh).
- h2o: [timerwheel.h](https://github.com/h2o/h2o/blob/master/include/h2o/timerwheel.h), [io_uring.h](https://github.com/h2o/h2o/blob/master/include/h2o/io_uring.h), [lib/common/io_uring.c](https://github.com/h2o/h2o/blob/master/lib/common/io_uring.c).
- [picoev](https://github.com/kazuho/picoev); [F-Stack](https://github.com/F-Stack/f-stack).
