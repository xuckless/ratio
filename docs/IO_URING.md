# io_uring: every feature, and what the driver does with it

The inventory of io_uring up to the running kernel (Linux 7.3.9: `last_op` 64, every opcode supported, `features` 0x3ffff, all 20 setup flags known), each with a verdict: **used**, **measured and rejected**, **not tried** (with the bound that makes it not worth it yet) or **not applicable**, and why. So nobody has to redo this. Numbers are from `bench/decompose.py` (CPU per request or per MB, user, system and softirq split, syscalls) and `bench/notify_pingpong.c`, interleaved rounds, medians [min–max], on the i7-14700F of `bench/README.md` ("Machine"), with another agent's Frama-C job sharing it: compare within a block, not across.

A feature lands only if it wins on the same build switched on and off, or enables something real, and only if it keeps the driver's safety: the kernel never touches freed memory, no op reaches a closed or reused fd, handles stay generation-checked, CLOSE cancels its fd's ops. Every feature the driver takes has a startup fallback, and `RATIO_URING_OFF` (a comma-separated list of names, read at open) turns it off for an A/B. The ABI is untouched by all of them: no binding sees io_uring.

## Where the time goes first (2026-12-20)

Before features: HTTP keep-alive (`http_load`, 256 connections, one request in flight each), 8 workers on CPUs 0–7, µs of CPU per request (5 rounds, `decompose.py`, idle machine but for the Frama-C job):

| server | req/s | user | system | softirq | total | `io_uring_enter` per request | SQEs per request | user cycles (k) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| ratio tpc, at a4ac5ba | 691k | 1.55 | 5.73 | 4.31 | 11.58 [10.5–13.8] | 2.06 | 2.02 | 9.4 |
| ratio ws, at a4ac5ba | 545k | 2.17 | 6.64 | 4.90 | 13.72 | 2.02 | 1.98 | 12.2 |
| tokio per core | 932k | 0.34 | 4.17 | 3.96 | 8.47 | 0 (2.02 `recv`/`send`, 0.13 `epoll_wait`) | | 2.3 |
| monoio | 983k | 0.18 | 4.04 | 3.92 | 8.11 | 0.19 | 2.06 | 1.5 |
| glommio | 765k | 0.60 | 5.29 | 4.57 | 10.47 | 0.20 | 1.35 (+2.05 `recv`/`send`) | 3.9 |

So ratio's 40% over monoio is 1.4 µs of user time and 1.7 µs of system time, and the system part comes with **ten times the `io_uring_enter` calls**: one per task run that submitted. That is `FRONT_RUNS`' depth-first submit (`bench/README.md`, "io_uring features and submission order"), which pays when the op just submitted completes in the enter (an echo's receive with bytes already there), and in a request and reply exchange never does: the receive after the reply always waits. No io_uring feature changes that, so the first win was in the runtime, below.

User cycles at a4ac5ba, ratio tpc (`perf record -e cpu_core/cycles/u`, 2 s): locks 18% (`os::lock`, nerfs #2 and #32), the bench's own request parsing 16% (`windows().position()` compiled by Rattle; the same code is 1–2% in the Rust servers), op and task state machines 16%, the driver 13.5% (`push`, `owned`, `reap`, `take`, `submit`), run queue, slab and `poll_io` 13%, `Arc`/`Rc`/wakers 7%, allocation 4%, copies 3% (#3: requests are 40 bytes). Kernel time can't be split by symbol here (`perf_event_paranoid` 2; no `sudo`), so the kernel's share is split by experiment, as before.

## The runtime's submit policy (landed): enter at once until it misses

`runtime::work` now moves a `SubmitMode` through `lifecycle::submit_next` (proved table, `specs.submit_table`): after a task run that submitted, it enters at once (AtOnce) as before, but an enter at once that doesn't wake the task it ran for (Miss) switches to Batched: later task runs' ops wait for the next batch (the park's or the fair turn's poll), which switches back. Echo's inline receives keep depth-first; a request and reply exchange pays at most a miss per batch.

| block (5 rounds) | at a4ac5ba | all batched (no enter at once) | submit_next |
|---|---:|---:|---:|
| http, 1 worker (CPU 2), µs per request | 7.29 [4.19–7.41] | 5.69 (−22%) | 6.15 (−16%), req/s +16% |
| http, 8 workers, µs per request | 14.47 [13.1–14.6] | 12.0 (−17%) | 12.51 (−14%), req/s +15% |
| echo 64 × 16 KB, 1 worker, ms per MB | 0.305 | 0.353 (+14%, MB/s −13%) | 0.303 (=) |
| echo 64 × 16 KB, 8 workers, ms per MB | 0.896 | 0.878 | 0.885 (=) |

Enters per request fell from 2.1 to under 0.1, user cycles per request by 30–35% (the syscall's own cache and TLB cost lands in user time), system time by 1 µs. The fairness bound is untouched: Batched is FIFO, as before `FRONT_RUNS`.

## The inventory

### Setup flags

| flag | kernel | verdict | why |
|---|---|---|---|
| `SUBMIT_ALL`, `SINGLE_ISSUER`, `DEFER_TASKRUN` | 5.18, 6.0, 6.1 | **used** | Since driver 1. A worker owns its ring, and completions post only when it enters with GETEVENTS |
| `COOP_TASKRUN`, `TASKRUN_FLAG` | 5.19 | not applicable | `DEFER_TASKRUN` already runs task work only in the owner's enter. Skipping an enter on `IORING_SQ_TASKRUN` fired twice in 40000 enters (`bench/README.md`, "The kernel side") |
| `SQPOLL`, `SQ_AFF`, `ATTACH_WQ` | 5.1+ | **measured, rejected** | Bare ring (`uring_proto p`, the SQ thread pinned to its own P-core), 1 worker, 64 × 16 KB: CPU per MB 0.244 → 0.256 (+5%), MB/s 4106 → 3996 (−3%), and two cores busy where one was (iou-sqp at 72% of its core). The work only moves to the kernel thread. Excludes `DEFER_TASKRUN`. For thread per core with every core serving, there is no idle core to give it |
| `NO_SQARRAY` | 6.6 | **measured, rejected** | Built and switched (`RATIO_URING_OFF=no_sqarray` during the trial): http 13.04 → 13.27 µs per request off, echo 0.838 → 0.838 ms/MB, both inside a 15% spread; bare ring +0.8% (`bench/README.md`). One indirection per SQE against ~5 µs of kernel work per request |
| `NO_MMAP`, `REGISTERED_FD_ONLY`, mem regions (huge pages) | 6.5, 6.13 | not tried | The rings are small and `MAP_POPULATE`d; the driver's ring work is 1.1% of all CPU (THROUGHPUT_NERFS.md, "The account"), so a TLB win there is bounded by it |
| `CQSIZE`, `CLAMP` | 5.5 | not applicable | The CQ is twice the SQ, reaped every loop; past it the kernel queues (`FEAT_NODROP`) |
| `IOPOLL`, `HYBRID_IOPOLL` | 5.1, 6.13 | not applicable | Polled block I/O on O_DIRECT NVMe; refuses sockets |
| `R_DISABLED`, `REGISTER_RESTRICTIONS`, `REGISTER_BPF_FILTER` | 5.10, 7.x | not applicable | Sandboxing a ring handed to code that isn't trusted; the driver hands its ring to no one |
| `SQE128`, `CQE32`, `SQE_MIXED`, `CQE_MIXED` | 5.19, 6.18 | not applicable | Big entries for `URING_CMD` passthrough (NVMe) |
| `REGISTER_RESIZE_RINGS` | 6.13 | not applicable | The queue's size is part of push's contract (-EBUSY when full, `entries` at open) |

### Entering and waiting

| feature | kernel | verdict | why |
|---|---|---|---|
| `IORING_ENTER_EXT_ARG`, min-wait (`min_wait_usec`, `FEAT_MIN_TIMEOUT`) | 5.11, 6.12 | **used** | `wait_min` (driver 2.2): gather completions with a bound |
| Registered ring fd (`REGISTER_RING_FDS`, `ENTER_REGISTERED_RING`) | 5.18 | **measured, rejected** | Built and switched: http 13.04 → 13.12 µs per request off (spread 12–13.6), echo 0.838 → 0.820 ms/MB, the notify ping-pong −4% system time on (within its spread); bare ring −1% (`bench/README.md`). It saves the ring fd's `fdget` per enter, and since submit_next ratio enters under 0.1 times per request. It would also tie the ring to the registering thread, which a close must unregister |
| `ENTER_ABS_TIMER`, `REGISTER_CLOCK` | 6.12 | not applicable | The wheel gives a relative bound (`max_ns`); TIMEOUT and waits count on CLOCK_MONOTONIC, which is `ratio_clock_ns` (BOOTTIME matters only across a suspend) |
| `ENTER_EXT_ARG_REG` (registered wait args) | 6.13 | not applicable | Saves copying 24 bytes per wait |
| `ENTER_NO_IOWAIT` | 6.15 | not tried | Changes iowait accounting, which some CPU governors boost on; no throughput effect expected |
| `SQ_WAIT`, `SQ_WAKEUP` | 5.x | not applicable | SQPOLL only |

### Files and descriptors

| feature | kernel | verdict | why |
|---|---|---|---|
| Registered files (`REGISTER_FILES(_SPARSE)`, `FILES_UPDATE`, `IOSQE_FIXED_FILE`) | 5.1+ | **rejected (measured on the bare ring; unsafe without an ABI change)** | Bare ring +0.5% (`bench/README.md`). The gain is an `fget`/`fput` pair, two atomics, per op: under 0.5% of a 8–13 µs request. And the driver can't do it behind the ABI: an fd is the caller's integer, not the driver's (`driver.h`), and a caller may close it with `ratio_close` or `close(2)`. A registered slot keeps the old file alive and open, and the fd number, reused by the next socket, would send ops to the old file. That is use after close, which the driver must never allow |
| Direct descriptors (`FILE_INDEX_ALLOC`, direct ACCEPT, SOCKET, OPENAT, `REGISTER_FILE_ALLOC_RANGE`, `FIXED_FD_INSTALL`, `ASYNC_CANCEL_FD_FIXED`) | 5.15–6.8 | **rejected for now** | They would be safe as a second handle space (a slot and a generation, like driver handles, CLOSE freeing the slot), but every binding would carry two kinds of fd, and every other backend emulate one. For the bound above, not worth an ABI major. Reconsider for an accept-heavy load, where direct ACCEPT also saves the fd table insert |
| `OPENAT`, `FSYNC`, `STATX`, `FTRUNCATE` | 5.6, 6.9 | **used** | Driver 2.5 |
| `OPENAT2`, `RENAMEAT`, `UNLINKAT`, `MKDIRAT`, `SYMLINKAT`, `LINKAT`, xattrs, `FALLOCATE`, `FADVISE`, `MADVISE`, `SYNC_FILE_RANGE`, `SPLICE`, `TEE`, `PIPE` | 5.6–6.16 | not applicable yet | File-system ops a general runtime will want. Each is a row in `OPCODES` and `OPS`, the blocking POSIX call on epoll and kqueue, -EOPNOTSUPP on IOCP |
| `REGISTER_IOWQ_AFF`, `IOWQ_MAX_WORKERS` | 5.14, 5.15 | not tried | The kernel's blocking workers (files) pinned to the shard's CPUs, or capped. Matters only for disk-bound file work on a thread-per-core server |

### Buffers

| feature | kernel | verdict | why |
|---|---|---|---|
| Driver-owned buffers, and lent buffers (`Lease`) | — | **used** | Nerf #3: the kernel only touches the driver's memory. A `Lease` lends that memory out: no copy either way. Now in the bench servers' echo and proxy (`bench/README.md`, "Leases in the thread-per-core servers") |
| Registered buffers (`REGISTER_BUFFERS(2)`, `BUFFERS_UPDATE`, `READ_FIXED`, `WRITE_FIXED`, `IORING_RECVSEND_FIXED_BUF`, `READV_FIXED`, `CLONE_BUFFERS`) | 5.1–6.15 | **measured, rejected** | Bare ring within noise at 64 × 16 KB and slightly worse at 512 (`bench/README.md`); with SEND_ZC on loopback no change. The pool would need one registered arena, capped by `RLIMIT_MEMLOCK` (8 MB here). Revisit with SEND_ZC on a real NIC, where pinning per op costs more |
| Provided buffer rings (`REGISTER_PBUF_RING`, `IOSQE_BUFFER_SELECT`, `PROVIDE_BUFFERS`), multishot RECV | 5.19, 6.0 | **measured, rejected** | Bare ring −15–27%; in the driver (ABI 2.3 branch) +19–49% CPU per MB at equal fairness (`bench/PROFILE.md`, "Multishot receive"): it reads ahead of the sends, and a ring big enough not to run dry falls out of cache |
| Bundles (`IORING_RECVSEND_BUNDLE`), incremental consumption (`IOU_PBUF_RING_INC`) | 6.10, 6.12 | not tried | Bundles cut CQEs per read-ahead; incremental rings let small messages share a big buffer (HTTP's 40-byte requests). Neither touches why multishot lost (read-ahead, cold buffers), and the copy out of the ring stays (#3). Bound: monoio, with one RECV SQE per request and no multishot, is already 30% cheaper than ratio at equal SQEs. `FEAT_RECVSEND_BUNDLE` is only the driver's marker for `IORING_ACCEPT_DONTWAIT` (both 6.10) |
| `SEND_ZC`, `SENDMSG_ZC`, `IORING_SEND_ZC_REPORT_USAGE` | 6.0, 6.2 | **used, opt-in** | `RATIO_SEND_ZC` (2.1). On loopback it costs 2–11% more CPU per MB (nerf #26); unchanged here. `REPORT_USAGE` would let `RATIO_MSG_COPIED` say when the kernel copied anyway; not used yet |
| Zero-copy receive (`REGISTER_ZCRX_IFQ`, `RECV_ZC`, `ZCRX_CTRL`) | 6.15 | not testable here | Needs a NIC with header split and flow steering; loopback has neither. The ABI could carry it as it is: a RECV_ZC's completion lends out a buffer of the zcrx area (`take_buf` gives a lent id), and its free returns the buffer to the refill ring, the LENT → UNLENT step of §6. Design only |

### Networking ops

| feature | kernel | verdict | why |
|---|---|---|---|
| `ACCEPT` with `IORING_ACCEPT_DONTWAIT`, READABLE (`POLL_ADD`) | 6.10 | **used** | Nerf #9: liburing#1704, an ACCEPT armed while another on the socket is cancelled loses its wakeup. Still open, and it reproduces on 7.3.9 (ISSUES.md, kernel 1) |
| Multishot ACCEPT (`IORING_ACCEPT_MULTISHOT`), `ACCEPT_POLL_FIRST` | 5.19, 6.10 | not applicable yet | Same exclusive wait as #9, and the benchmarks accept once per connection lifetime: zero in steady state. For short connections it saves an SQE per accept; it needs an op with several completions in the ABI |
| `RECV`, `SEND`, `CONNECT`, `SENDMSG`, `RECVMSG`, `CLOSE` (with a hard-linked fd cancel), `ASYNC_CANCEL`, `TIMEOUT` | 5.1–5.6 | **used** | Since driver 1 |
| `IORING_RECVSEND_POLL_FIRST` | 5.19 | **measured, rejected** | −1 to −4% on RECV, −10% with SEND too: 99.9% of an echo's RECVs complete inline (`bench/README.md`, "The kernel side") |
| `IORING_CQE_F_SOCK_NONEMPTY` | 5.19 | not tried | Would tell the runtime more bytes wait; submit_next already lets the next RECV go in at once when it completes inline |
| `SOCKET`, `BIND`, `LISTEN` | 5.19, 6.11 | not applicable | Socket setup is blocking in the ABI (no I/O wait); one call each |
| `URING_CMD` socket commands (`GETSOCKOPT`, `SETSOCKOPT`, `SIOCINQ`, `SIOCOUTQ`, `GETSOCKNAME`, `TX_TIMESTAMP`) | 6.7–6.18 | not applicable | `ratio_set_option` and `ratio_local_addr` never wait; TX timestamps would be a QUIC feature, a row of `ratio_dgram` when asked for |
| `SHUTDOWN` | 5.11 | not applicable yet | Half-close, which a proxy wants. One row when a binding asks |
| NAPI busy poll (`REGISTER_NAPI`) | 6.9 | not testable here | Real NICs only; a per-driver setter when one can be measured |

### Waking, timers and the rest

| feature | kernel | verdict | why |
|---|---|---|---|
| **MSG_RING notify** (`REGISTER_SEND_MSG_RING`) | 6.13 | **used (landed)** | `ratio_driver_notify` posts a CQE into the owner's ring from any thread, instead of writing an eventfd whose READ every wait re-arms. Cross-thread wake, `notify_pingpong` (two drivers on CPUs 2 and 4, 200k round trips, 8 rounds each, interleaved): 267k [228k–465k] round trips/s on, 222k [202k–426k] off; CPU (user + system) per round trip 3.3 on, 4.6 off (−27%; in the fastest rounds of each, −10%). In the HTTP servers wakes are rare (0.003 per request in ws) and it measured equal (ws 9.88 / 9.79 µs, hybrid 7.57 / 7.55). Notifies coalesce (a 3-state machine, model-checked: `sys/proof/genmc/wake.c`), so they can't pile up CQEs; a kernel that refuses it falls back to the eventfd at the first notify; `RATIO_URING_OFF=msg_ring` forces that |
| `MSG_RING` between rings (`IORING_MSG_DATA`, `MSG_SEND_FD`) | 5.18 | not applicable yet | A mailbox between drivers: a completion `{user, result}` posted into another driver's ring, one syscall, no lock. The natural ABI is `ratio_driver_post(driver, user, result)` from any thread; epoll and kqueue would emulate it with a locked queue and a notify, IOCP has it natively (`PostQueuedCompletionStatus`). Worth it when a runtime moves work between shards through it; ratio's inbox is a locked queue plus a notify, which is now the MSG_RING wake above |
| `FUTEX_WAIT`, `FUTEX_WAKE`, `FUTEX_WAITV` | 6.7 | not applicable | A worker parks in its own ring already; a futex op would let it also wait on a user-space lock, which ratio's runtime never blocks on |
| `WAITID` | 6.7 | not applicable yet | Child processes; a row when a binding wants them |
| `EPOLL_CTL`, `EPOLL_WAIT` | 5.6, 6.15 | not applicable | Bridging a foreign epoll set; READABLE covers one fd |
| `LINK_TIMEOUT`, `TIMEOUT_REMOVE`, `TIMEOUT_MULTISHOT` | 5.5–6.4 | not applicable | Runtime timers are a wheel per worker bounding the wait (`bench/README.md`, "Timers"); an op's deadline is a timer and a CANCEL |
| `IOSQE_IO_HARDLINK` | 5.5 | **used** | CLOSE's fd cancel runs first, whatever it finds |
| `IOSQE_CQE_SKIP_SUCCESS` | 5.17 | not tried | Could skip the CLOSE cancel's CQE, which reap drops anyway: one CQE per close |
| `IOSQE_IO_DRAIN`, `IOSQE_ASYNC`, `POLL_ADD_MULTI`, `READ_MULTISHOT`, `REGISTER_EVENTFD`, `PERSONALITY`, `SYNC_CANCEL`, `REGISTER_QUERY` | — | not applicable | Ordering barriers, forced worker offload, readiness multishot, CQ notification to another loop, credentials, blocking cancel; `QUERY` (6.18) could replace the version markers in the open probe once the oldest supported kernel has it |

## What is left, by size

1. The runtime's user work: 0.9 µs per request against monoio's 0.2 after submit_next. Locks (#2, #32) are the biggest named part; a single-thread engine for pinned tasks waits on Rattle (ISSUES.md 19).
2. System time: 4.8 µs per request against monoio's 4.2 at equal SQEs and fewer enters. Not split further without kernel samples; candidates are the driver's buffers (a 16 KB pool buffer per RECV where monoio reads into the connection's own) and cache footprint.
3. The features above marked *not tried*, each bounded below 1–2% by the numbers cited.
