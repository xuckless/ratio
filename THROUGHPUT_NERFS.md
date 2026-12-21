# Throughput nerfs

Every place where ratio gives up speed on purpose, to be memory safe, correct or provable. These are choices, not bugs. Each is listed with what it buys, what it costs and the one change that takes it back, so a port to C, Zig or another language can reverse any of them knowingly.

**The short version.** At one worker, 64 connections × 16 KB, about three quarters of ratio's CPU is kernel work that any io_uring server pays ([The account](#the-account)). The largest chosen costs are the fairness cap's 11% (#23), the driver's copies' 7% (#3, reversible today with a `Lease`) and the locks' 3.6% (#2, #24). Against an epoll server held to the same fairness, io_uring itself costs 4–5% more CPU per MB; the driver's own epoll backend costs what its io_uring one does, within 1% (#28); the rest of ratio's gap is the runtime's per-op work in this list. epoll and tokio go faster at one worker partly by starving connections (`bench/README.md`, "Fairness").

## At a glance

Groups: **M** memory safety, **C** correctness or liveness, **P** provability only, **L** latency for CPU, **N** an io_uring feature not used. What each group means for reversing it is under [How to read the costs](#how-to-read-the-costs).

| # | | nerf | what it buys | what it costs | how to reverse it |
|---:|:-:|---|---|---|---|
| [1](#1-a-busy-workers-last-task-can-be-stolen) | C | A busy worker's last task can be stolen | A task queued behind a long or blocking poll still runs | −16–18% MB/s at 28 workers, 0 at 1 (measured) | `kept(len, _) = len - len / 2`, no wake when a poll starts; then no task may block |
| [2](#2-a-lock-per-op-and-task-transition) | P | A lock per op and per task transition, not atomics | The ghost turns that prove no lost wakeup and that only a completion frees an op | est. 8–24% user; 2.8% of all CPU in the account | A CAS loop on an atomic state word, applying the same proved tables |
| [3](#3-driver-owned-buffers-copied-in-and-out) | M | The driver owns all kernel-visible memory: one copy per op | The kernel never touches freed or moved memory; makes the FFI axioms true | 10–13% user (measured); 7% of all CPU in the account | **Reversed, opt-in: `Lease`** (driver 2.1 lent buffers): −6–7% CPU per MB at 1 worker; −13% at 8 per-core workers (the bench servers' echo and proxy) |
| [4](#4-no-lost-wakeup-parking) | C | No-lost-wakeup parking: `Idle` lock and SeqCst fences | A worker never sleeps while stealable work waits | est. ~7% user at 1 connection | Park with a timeout and accept a bounded delay |
| [5](#5-op-state-in-a-shared-heap-cell) | M | Op state in a heap cell shared by the future and the slab | A completion for a dropped future never touches freed state | est. 1–2% user, plus refcounts | An intrusive op whose drop blocks until its completion |
| [6](#6-reads-need-an-initialized-buffer) | M | Reads fill an initialized `Vec` | No read of uninitialized bytes | 0.2% user since 7f90772 (3.8% before) | Read into spare capacity and `set_len`, once the proofs accept it |
| [7](#7-generation-checked-slab-keys) | M | Completions keyed by slab slot and generation, not pointer | A stale or duplicate completion finds nothing | est. 1–3% user | `user_data` as a pointer; then exactly one completion per submission |
| [8](#8-queued-holds-its-own-arc-of-the-lifecycle) | P | `Queued` holds its own `Arc` of the lifecycle | A clause can reach the lifecycle (ISSUES.md 11) | est. <2% user | Reach it through the task |
| [9](#9-accept-never-waits) | C | ACCEPT never waits; READABLE waits instead | A kernel race can't strand a connection in the backlog (liburing#1704) | 3 ops per idle accept; 0 in steady state | A plain waiting ACCEPT, on a fixed kernel |
| [10](#10-fd-bitmap-and-checked-closes) | M | fd bitmap; closes checked under the global lock | `notify` can't write into a stranger's reused fd | one global lock per close; 0 in steady state | Plain `close`, if no caller ever touches a runtime fd |
| [11](#11-integer-driver-handles) | M | Generation-checked integer driver handles, owner thread only | No use after close, made-up handle or second thread on a ring | est. <1% user | Pass a pointer; in Rust, a `!Send` driver |
| [12](#12-tagged-users-and-reserved-users) | M | Tagged users for ops with data; reserved users refused | `take` can't free bytes the kernel holds; the notify read can't be swallowed | est. ~0 | Goes with #3 |
| [13](#13-notify-under-the-table-lock) | M | `notify` under the global `table_lock` | A notify racing a close can't write a reused fd | ±0.5% MB/s (measured) | Not worth it |
| [14](#14-weaklocal-per-call) | P | `Weak<Local>` upgraded per submit, schedule, cancel, spawn | The thread local proves panic-free at thread exit | ~0 (measured) | A plain pointer in the thread local |
| [15](#15-try_borrow_mut-that-refuses) | P | `try_borrow_mut` that refuses, not `borrow_mut` | No unprovable panic | ~0 (est.) | `borrow_mut` |
| [16](#16-size-caps-and-clamps) | M | Size caps and clamps | No truncated length, huge allocation or out-of-bounds count | ~0 (est.) | Raise the cap; keep the clamps |
| [17](#17-push-before-insert) | P | Push before insert (`Slab::vacancy`) | A refused op keeps its proof turn | ~0 (est.) | Insert first, take back on refusal |
| [18](#18-proves-expects-and-ghost-turns) | P | `prove!`s, `expect`s and ghost turns | Nothing at run time | 0: ghost state takes no room | Nothing to gain |
| [19](#19-windows-the-iocp-router-under-the-table-lock-reversed) | M | Windows: the IOCP router took the global lock per batch | No repost to a port a close is freeing | one lock per batch (not measured) | **Reversed (driver 2.1):** an epoch that close waits on |
| [20](#20-datagram-ops-carry-their-peer-in-the-drivers-buffer) | M | Datagram ops hold a 256-byte head in the driver's buffer | The kernel never reads a `msghdr` or address from freed memory; no OS `sockaddr` in bindings | a size class up and a conversion per datagram (not measured) | **Reversible for a connected socket** (`RATIO_RECV_DGRAM`) |
| [21](#21-recv-reports-truncation) | C | `recv` reports truncation | No silently cut datagram | a sender written and decoded per datagram | **Reversed (driver 2.1, `RATIO_RECV_DGRAM`)**, truncation still reported: user cycles per MB −10% and −19% |
| [22](#22-the-address-rides-on-the-buffer-and-is-split-off) | P | `send_to` and `recv_from` carry the address on the buffer | Their length clauses prove with no hand proof | one or two allocations per datagram (not measured) | A fixed array in the op, and a hand proof |
| [23](#23-a-woken-task-runs-again-at-most-4-times-in-a-row) | C | A woken task runs again at most 4 times in a row (`FRONT_RUNS`) | One busy connection can't hold the worker: spread at most 1.10 | 14% CPU per MB against a cap of 16 (64 × 16 KB), 33% against none (512 × 200 KB); 11% of all CPU in the account (measured) | Raise `FRONT_RUNS`; keep some bound |
| [24](#24-a-run-queue-under-a-lock) | P | Each run queue is a `Mutex<VecDeque>` | The queue's contents are proved through the mutex | about 5% user plus 2% queue work (measured share) | An owner-only deque with a stealable end (Chase-Lev) |
| [25](#25-a-new-waker-per-run) | P | A new `Waker` per task run | Nothing at run time: Rattle's `Waker::new` takes an owned task | 2% user, plus part of the 4% `Arc` drops (measured) | A waker borrowed for the poll, as tokio's `waker_ref` |
| [26](#26-no-zero-copy-send) | N | No zero-copy send (`SEND_ZC`) | A buffer is never reused while the kernel holds it | on the bare ring −35–53% CPU per MB with 64 KB sends, but −13% MB/s at 64 connections, unusable at 16 KB (measured) | **Reversible (driver 2.1, `RATIO_SEND_ZC`)**; through the driver on loopback it cost +2–11% CPU per MB |
| [27](#27-timer-slack) | L | Timer slack: wake 50 µs past the earliest deadline | Buys CPU: timers due close together share one wake-up | `sleep` p50 lateness 21–61 µs against 8–16 µs with none; with none, 1.2–3.3× the CPU per timer op (measured) | `SLACK = 0` |
| [28](#28-epoll-backend-completions-emulated-on-readiness) | C | epoll backend: completions emulated on readiness, an fd armed one-shot per op that would block | Same contract where io_uring is refused (Docker's seccomp, `io_uring_disabled`); a reused fd number never left unarmed | user cycles per MB ×2 on the driver echo, total CPU per MB within ±1% of io_uring (measured) | Edge-triggered, registered once per fd, if every close is seen |
| [29](#29-datagram-metadata-ops-copy-and-carry-a-512-byte-head) | M | SENDMSG and RECVMSG copy their payload and carry a 512-byte head | The kernel reads its `msghdr`, address and control messages only from driver memory; no OS `cmsg` in bindings | a copy per op and a size class up; at 1200-byte GSO bursts 0.09 ms CPU per MB in all (not split out) | A lent buffer with room for the head, as #3's leases |
| [30](#30-channels-a-lock-per-message-and-every-waiting-sender-woken) | C | Channels: a lock per send and receive; every waiting sender woken per receive | The queue's bounds, order and phase are proved through the lock; a woken sender that is dropped can't strand the others | not measured: a lock pair per message, and with n senders waiting, n wakes per receive | A lock-free ring with one waker handed on per slot freed |
| [31](#31-epoll-and-kqueue-file-ops-block-the-worker) | C | epoll and kqueue: OPENAT, FSYNC, STATX, FTRUNCATE (and file READ, WRITE) are the blocking call, made by the worker | One contract for files on every backend, with no thread pool outside what the driver's tests check | 0 with a warm cache (measured: 1 GiB in 1 MiB blocks within 2% of io_uring); a cold read, a disk-bound write or an `fsync` stops the worker for its whole latency (not measured) | A blocking pool in the driver: a thread, a queue and a wake per op. io_uring, the Linux default, already runs them in kernel workers |
| [32](#32-a-pinned-task-keeps-the-shared-engine) | P | A pinned task keeps the shared engine: a lock per transition, an `Arc`, a waker per run | One proved task and op engine for both placements (ISSUES.md 19) | not measured alone; ratio-tpc still spends 42–52% more CPU per http request than tokio-tpc, monoio and glommio | A single-thread keyed cell with a `with`, and a second engine over it |
| [33](#33-shards-dont-balance) | C | Shards don't balance: a pinned task never moves, and a shard beside a pool takes no roaming work | A connection's task, ops and buffers stay on one core; no `wake_one` or `Idle` lock for its wakes | under CPU noise on 2 of 8 CPUs, per-connection spread 7.4 (echo) against 1.45 with stealing; with no skew the hybrid's 2 pool workers idle: −11–24% against all shards (measured) | `spawn` instead of `spawn_local` for what should roam; `pool(0)` when nothing is offloaded |

## How to read the costs

- Numbers come from `bench/PROFILE.md` (one worker, 64 connections × 16 KB, `perf` on user cycles) and `bench/README.md` (MB/s). "% user" is a share of ratio's user-space cycles. At the profiled point user time was about 27% of ratio's total CPU, so multiply by about 0.27 for a share of all CPU; the kernel side is the rest and is not touched by anything here.
- "est." marks an estimate, with how it was made. Nothing labelled est. was measured on its own.
- [The account](#the-account), at the end, sums every slice of one worker's CPU (kernel included) against these entries, at 98e8381. Its shares are of all of ratio's CPU, from `bench/PROFILE.md` ("At 98e8381").
- File and line references are at ceacc68. `sys/uring.c` is cited by function name, since its lines move.

Groups:

- **M, memory safety.** Never reverse lightly: undoing one hands the invariant to the caller, and getting it wrong is use-after-free, a kernel write into freed memory, or a write into someone else's fd.
- **C, correctness or liveness.** Undoing one is memory safe, but can hang a task, lose a wakeup, or lose a connection.
- **P, provability only.** Exists because Rattle can prove this shape and not the faster one. Safe to reverse in a language without proofs, if the stated invariant is kept by hand.
- **L, latency for CPU.** Gives up timing precision to save CPU. Safe to reverse; costs CPU.
- **N, not used.** An io_uring feature ratio doesn't use. Measured on the bare ring (`bench/uring_proto.c`), since ratio has no switch for it.

## Checked and not a nerf

Checked and not a nerf, measured on the bare ring (`bench/PROFILE.md`, "What the kernel's share can still lose"): registered buffers (`IORING_REGISTER_BUFFERS` with READ_FIXED and WRITE_FIXED), within noise and slightly worse at 512 connections; registered files, a registered ring fd and no SQ array, within 1% (`bench/README.md`); the ring fd and no SQ array built into the driver too and switched on the same build (2026-12-20), within noise on HTTP, echo and a cross-thread wake (`docs/IO_URING.md`, which lists every io_uring feature with its verdict); SQPOLL, +5% CPU per MB and a second core busy; multishot receive over a provided-buffer ring, 15–27% slower. Built into the driver (a local branch, ABI 2.3, 2026-12-20) and measured at equal fairness, multishot cost 19–49% more CPU per MB at 64 × 16 KB, and at 512 × 200 KB its only gain came from starving connections; not landed (`bench/PROFILE.md`, "Multishot recv"). Reading 64 KB instead of 16 KB saves 4–10% of kernel CPU per MB on both epoll and io_uring, but the read size is the caller's (`examples/echo`), not ratio's.

Checked and not a nerf: a parked worker waking at its first completion, not gathering several (`ratio_driver_wait_min`, driver 2.2). Gathering 8 completions or 50–250 µs on every park gave +6–9% MB/s at 28 workers but +8–34% CPU per MB, 2–6× the context switches per MB and 3.5–15× the p50 of an 8-connection ping-pong; gathering only after a park that reaped 4 or more was within noise at every point (`bench/README.md`, "Gathering completions").

Found and fixed, not a nerf: `poll_io` zeroed its 1 KB completion array on every call, and since 5fe50a0 it runs about once per op: 2.6% of user cycles. 98e8381 keeps the array in the worker (−8% user instructions per MB at both points).

Checked and not a nerf: copying only the bytes that arrived (`src/op.rt:199`) saves work; at most one searching worker (`Idle::searching`) and the fairness interval are tokio's throughput choices, and were part of the scheduler fix that made 28 workers 5.8× faster; cancels going to the submitting ring are required by io_uring.

## Memory safety

### 3. Driver-owned buffers, copied in and out

- **What:** `push` copies a send's bytes into a driver buffer and the SQE points there; `take` copies a receive's bytes out after the completion is reaped. One `memcpy` per op with data.
- **Protects against:** the kernel writing into, or reading from, memory that was freed or moved after its future was dropped or its `Vec` reallocated. Also what makes a proof possible: Rattle takes an FFI call as touching its arguments only during the call (`docs/VERIFICATION.md`, "What shapes the plan"), and io_uring writes later.
- **Cost:** 10–13% user cycles (`bench/PROFILE.md`, hotspot 3: `__memmove_avx_unaligned_erms` 9.6%, 10.4% after the lock work). The `malloc` per op is gone (size-class pool, `bench/README.md`, +2–5% at 1 worker). At 98e8381: 36.9% of user cycles, about 6% of all CPU, plus 1.3% of all CPU in kernel time for the extra buffers in cache ("The account").
- **Where:** `ratio_driver_push` (`memcpy(bytes, data, len)`, `sqe->addr = bytes`) and `ratio_driver_take` (`memcpy(out, held->bytes, n)`).
- **To reverse:** set `sqe->addr` to the caller's buffer. The caller must then keep that buffer alive and unmoved until the completion is reaped, even if its future is dropped first. ratio is close already: the op's `Inner.bytes` lives in a cell that the worker's slab keeps until the completion (#5), and nothing touches `bytes` before `Finished`. So point the SQE at `Inner.bytes`, never resize it while the kernel holds it, and delete the `held` table (#12 goes with it). The ring's close must then wait for or cancel every op before the cell can go, or leak the cells: a worker already drains its ring before closing it (`runtime::work`, `RingPhase::Draining`), and leaks only when its drain's deadline passes (`Leaked`).
- **Reversible since driver 2.1, without giving up the driver's ownership:** lent buffers (`ratio_buf_alloc`, `ratio_driver_push_buf`, `ratio_driver_take_buf`, `ratio_buf_free`; `sys/CONTRACT.md` §6, "Lent buffers"). The driver lends its own pooled buffer; the op runs on it in place; take_buf hands it back. The OS still only ever touches driver memory, and a lent buffer can't be freed or reused while an op has it (-EBUSY), so a dropped future or a close is still safe. The caller's one rule: don't touch a buffer between push_buf and take_buf. Measured on `bench/driver_echo.c` (one thread on the driver, no runtime; `c` copies as ratio does, `l` lends), server on CPU 2, `echo_load` with 8 threads on 16–27, 5 interleaved rounds, 36 s of every CPU spinning before each, `perf stat` over 2.5 s, medians [min–max], machine loaded by other work:

  | | MB/s | server CPU ms per MB | user Mcycles per MB |
  |---|---|---|---|
  | copy, 64 × 16 KB | 3145 [2661–3195] | 0.318 [0.313–0.376] | 0.211 |
  | lent, 64 × 16 KB | 3556 [2103–3640] | 0.281 [0.275–0.476] | 0.018 |
  | copy, 512 × 200 KB | 1461 [1214–1864] | 0.685 [0.537–0.824] | 0.506 |
  | lent, 512 × 200 KB | 1942 [1535–2097] | 0.515 [0.477–0.652] | 0.023 |

  The copies were 92–96% of the driver's user cycles; CPU per MB falls 12% and 25%, more than the account's 7% at 64 × 16 KB since this server has no runtime around the driver.
- **Reversed in ratio, opt-in: `ratio::Lease`** (`src/sys.rt`; `read_lease`, `write_lease`, `write_all_lease` on streams, `send_lease`, `recv_lease` on connected datagrams). Rattle's proofs take a C call as touching its arguments only during the call (`docs/C_DRIVERS.md` §4), so this rests on two narrow axioms: `ratio_buf_bytes` gives a lease's bytes as a slice valid while the lease is borrowed, true because a `Lease` is linear and the driver never touches or frees a LENT buffer (`docs/VERIFICATION.md`, stage 6). The copying ops stay, and stay the default. A dropped future's lease stays the driver's until its completion. A lease used on another worker than the one that lent it is copied once there (its task moved). Since driver 2.4 it is freed where it is dropped, on any thread (`ratio_buf_return`), not sent home as an errand. At 28 workers in ping-pong that took lease's p99 from 1017 to 443 µs, ratio's level, and its CPU per MB down 18% (`bench/README.md`, "Leases freed where they drop"). `examples/echo` takes `lease` to echo through one lease per connection, the read's lease going straight into the write. Measured against the copying echo (the same binary, `bench/results-leases.csv`), 1 worker on CPU 2 and `echo_load` with 8 threads on 16–27, 28 workers unpinned; 5 interleaved rounds per point after 40 s of every CPU spinning, `/proc` CPU time and `perf stat` user cycles over the 2 s window, medians [min–max], machine loaded by other work:

  | point | MB/s copy | MB/s lease | CPU ms per MB copy | CPU ms per MB lease | change per round | user kcycles per MB copy → lease |
  |---|---|---|---|---|---|---|
  | 1 worker, 64 × 16 KB | 3647 [3511–3723] | 3852 [3574–3879] | 0.208 [0.204–0.212] | 0.192 [0.191–0.208] | −7.3% [−9.3–0.0] | 328 → 241 |
  | 1 worker, 512 × 200 KB | 2414 [2408–2425] | 2510 [2507–2521] | 0.325 [0.323–0.326] | 0.306 [0.305–0.309] | −5.7% [−6.2–−4.8] | 438 → 265 |
  | 28 workers, 64 × 16 KB | 8118 [7576–8291] | 8338 [8249–8501] | 0.618 [0.600–0.693] | 0.578 [0.564–0.601] | −5.5% [−16.6–−1.4] | 1470 → 1203 |
  | 28 workers, 512 × 200 KB | 10689 [10406–10898] | 10703 [10494–10849] | 0.445 [0.432–0.452] | 0.465 [0.435–0.487] | +4.6% [−0.7–9.0] | 905 → 854 |
  | 8 per-core shards (`bench/ratio_tpc`), 64 × 16 KB, 2026-12-20 | 7288 [7250–7370] | 7332 [7280–7670] | 0.788 [0.736–0.830] | 0.688 [0.654–0.723] | −13% | 742 → 529 |
  | 1 shard, the same | 2475 [2370–2510] | 2624 [2600–2680] | 0.404 [0.398–0.423] | 0.381 [0.373–0.385] | −6% | 377 → 266 |

  A shard's lease never moves, so it keeps the whole gain at 8 workers. HTTP's 40-byte requests gained nothing (10.0 against 10.4 µs per request, within the spread), so the bench's http server keeps its copies (`bench/README.md`, "Leases in the thread-per-core servers").

  At 1 worker the copies' user cycles go (−27% and −39% of them) and CPU per MB falls 6–7%, close to the account's 7% for #3 (5.9% user plus 1.3% kernel). At 28 workers the kernel's share dominates and stolen tasks copy their leases once, so the gain shrinks to nothing at 512 × 200 KB. The copy stays; the errand that freed a stolen lease at home went in driver 2.4.
- **In other languages:** C and Zig allow it with no check; the rule above is on you. Rust can do it soundly only with owned buffers moved into the op (tokio-uring's and monoio's `IoBuf`), not with `&mut [u8]`, since a dropped future ends the borrow while the kernel still writes. A provided-buffer ring (`IORING_REGISTER_PBUF_RING`) removes the receive copy differently: the kernel picks a driver-owned buffer and the runtime lends it out.

### 5. Op state in a shared heap cell

- **What:** each op's state is an `Arc<KeyedMutex<Inner>>`, allocated in `Op::new`; the worker's slab holds a clone (`Submitted`) from submit until the completion.
- **Protects against:** a completion for a dropped future reading or writing freed op state, or waking a freed waker. A dropped in-flight op becomes `Abandoned` and lives until the kernel lets go (`src/lifecycle.rt`, proved).
- **Cost:** est. 1–2% user (`bench/PROFILE.md`, fix 6: the allocation is 0.6%, the rest is the `Arc` header), plus part of the 11% spent on reference counts.
- **Where:** `src/op.rt:187` (`Arc::new`), `src/op.rt:102` (`cell.clone()` into the slab).
- **To reverse:** keep the op in the task's own memory (an intrusive node) and put its address in `user_data`. Then dropping a future with an op in flight must block until that op's completion arrives (cancel, then wait for the CQE), or the completion writes into freed memory.
- **In other languages:** C and Zig usually embed the op in the caller's frame and require it to outlive the completion. tokio-uring keeps the same shape as ratio (a slab entry outlives the dropped future).

### 6. Reads need an initialized buffer

- **What:** `TcpStream::read` takes a `Vec<u8>` whose length is the read size, so the caller fills it before each read; an echo that truncates to the count re-zeroes the tail with `resize`.
- **Protects against:** reading uninitialized bytes, which is undefined behaviour in Rattle (and Rust).
- **Cost:** 3.8% user before 7f90772 (`rattle_copy`, `slots::fill`, `resize` in `bench/PROFILE.md`), 0.2% after, when `write_all` began handing the buffer back whole. Still paid after every short read.
- **Where:** `src/net.rt:331` `read`; `Op::new` takes its length from `bytes.len()` (`src/op.rt:185`).
- **To reverse:** read into the `Vec`'s spare capacity and `set_len` to the count; `sys::count` already clamps it to the buffer. Must hold: only the first `count` bytes are exposed. Needs a `set_len` the proofs accept.
- **In other languages:** free in C and Zig: no rule against uninitialized memory.

### 7. Generation-checked slab keys

- **What:** the kernel's `user_data` is a slab index with a generation (`src/slab.rt`), not a pointer.
- **Protects against:** a stale or duplicate completion (a CANCEL racing its target, a reused slot) turning a dangling pointer into an op: with keys it finds nothing (`docs/VERIFICATION.md`, stage 2).
- **Cost:** est. 1–3% user: "scheduler and slab about 8%" in `bench/PROFILE.md`, not split further.
- **Where:** `src/slab.rt` (`key`, `vacancy`, `insert`, `take`), used in `runtime::submit` (`:562`) and `Local::poll_io` (`:312`).
- **To reverse:** `user_data` = the cell's pointer (`Arc::into_raw`), and the completion turns it back. Must hold: exactly one completion per submission (no multishot, no duplicate CQE), and the pointer stays valid until that completion. Generations can also go while keeping the slab: then a stale key can hit a reused slot.
- **In other languages:** C ports usually use the pointer. tokio-uring uses a slab, without generations.

### 10. fd bitmap and checked closes

- **What:** a bitmap marks every live driver's ring and eventfd. `push` refuses any op on the driver's own fds, a CLOSE on any live driver's fds (checked under the global `table_lock`), and `ratio_close` (every `TcpStream` drop) closes only under that lock.
- **Protects against:** a CLOSE on a driver's eventfd, after which a socket reuses the number and `notify` writes 8 bytes into a stranger's connection (d2c9af6, cd8b571).
- **Cost:** not measured. A compare per push, and a process-wide mutex per CLOSE op and per connection close; nothing in the steady-state benchmarks. est.: matters only under heavy connection churn across many workers.
- **Where:** `ratio_driver_push` (the `driver_fd` and `any_driver_fd` checks), `ratio_close`.
- **To reverse:** plain `close(fd)` and no fd checks in `push`. Must hold: no caller ever closes or operates on a runtime fd.
- **In other languages:** no language gives this. A C or Zig runtime that never exposes its own fds can drop it.

### 11. Integer driver handles

- **What:** a driver is a `generation << 32 | slot` handle; every call checks the slot, the generation and that the caller is the opening thread (`owned`).
- **Protects against:** use after close, made-up handles, and a second thread touching a ring's SQ, which is single-producer.
- **Cost:** est. <1% user: an atomic load and two compares on each push and take, and each wait and reap; the driver's own C is about 7% of user cycles in all.
- **Where:** `owned` in `sys/uring.c`.
- **To reverse:** pass `struct ratio_driver *`. Must hold: only the owning thread uses it, never after close.
- **In other languages:** Rust can make the driver `!Send` and borrow it, and the check vanishes. In C and Zig it is discipline.

### 12. Tagged users and reserved users

- **What:** ops with data reach the kernel with bit 31 set in `user_data`; `push` refuses `UINT64_MAX` (the notify read), tagged users, and data on user 0; `take` frees only after its own completion was reaped.
- **Protects against:** another op with the same user completing first, letting `take` free bytes the kernel still holds (the fuzzer found it, 1323cd0); the notify read's completion being swallowed; an UNWATCHED op holding slot 0 and failing a live read (f543464).
- **Cost:** est. ~0: a few compares per push and reap.
- **Where:** `TAGGED`, `NOTIFY_USER`, `ratio_driver_push`, `ratio_driver_reap`, `ratio_driver_take`.
- **To reverse:** goes away with #3; until then, keep it.
- **In other languages:** none.

### 13. `notify` under the table lock

- **What:** `ratio_driver_notify` takes the global `table_lock` and checks the generation before writing the eventfd.
- **Protects against:** a notify racing a close and writing into a closed, then reused, fd.
- **Cost:** measured ~0: a lock-free CAS version was within ±0.5% at every point (`bench/README.md`, "Driver per-op costs").
- **Where:** `ratio_driver_notify`.
- **To reverse:** write the stored eventfd with no lock. Must hold: no notifier outlives its driver (close a ring only after every other worker has stopped notifying it).
- **In other languages:** none; not worth reversing.

### 16. Size caps and clamps

- **What:** `RATIO_MAX_DATA` (64 MB) per op; `take` copies at most the smaller length; `sys::count` clamps every count the driver returns to its buffer.
- **Protects against:** a truncated `sqe->len` (32 bits), a huge `malloc`, and an out-of-bounds slice from a bad count.
- **Cost:** est. ~0: compares. Larger transfers take several ops.
- **Where:** `sys/driver.h` (`RATIO_MAX_DATA`), `ratio_driver_push`, `src/sys.rt:486` `count`.
- **To reverse:** raise the cap up to `UINT32_MAX`; keep the clamps.
- **In other languages:** a slice-checked language does the clamp anyway.

### 19. Windows: the IOCP router under the table lock (reversed)

- **What:** every completion on Windows passes the router thread (`sys/CONTRACT.md`, "IOCP"), which takes the process-wide `table_lock` for each batch of up to 64 packets it dequeues from the shared port, to look up each op's driver and repost to its port. Every worker's open, close, notify, CLOSE and `ratio_close` contend for the same lock.
- **Protects against:** reposting to a driver's port that a close is freeing, freeing a record its driver still links, and missing a packet at close: `backend_close` runs under the lock, so it sees every packet already reposted to its port and every record on its pending stack, and the router sees the driver gone before it touches it.
- **Cost:** not measured: a lock and unlock per batch, on the single router thread that every worker's completions share, plus waits behind other holders.
- **Where:** `route` in `sys/iocp.c` (`lock_table()` around the batch).
- **Reversed since driver 2.1:** the router takes no lock for a batch. `ports` holds atomic driver pointers, and an io's serial is checked against its driver's; the router makes a counter, `routing`, odd for each batch and even after it (seq_cst). Close stores NULL in its entry, reads `routing`, and if a batch is running waits for that one batch to end; a later batch loads NULL, or a newer driver whose serial isn't the io's, and frees the record. Then it drains its port and `pending` as before. The protocol is a table in `sys/iocp.c` above `routing`. The router takes the lock only for a ROUTER_STOP, between batches, so close's wait, under the lock, can't wait on it. Not measured (Windows only): CI's timing at most; driver_test's `close_races_router` opens and closes drivers on 4 threads while their READABLEs complete.
- **In other languages:** the same with any shared-port design; per-driver ports avoid the router but break moving sockets between workers.

### 20. Datagram ops carry their peer in the driver's buffer

- **What:** SENDTO and RECVFROM hold a 256-byte head before their bytes (`struct head`, `sys/common.h`): the peer as the OS's `sockaddr`, its length, the flags, and the backend's `msghdr` and `iovec`. Push converts SENDTO's `struct ratio_addr` into it; take_msg converts RECVFROM's sender back.
- **Protects against:** the kernel reading a `msghdr` or `sockaddr`, or writing the sender, into memory freed or moved after push returned: io_uring reads the `msghdr` when the op runs, and IOCP writes the sender at completion. The same rule as #3, for the address. Also keeps every OS's `sockaddr` layout out of the bindings.
- **Cost:** not measured: each datagram op's buffer is 256 bytes larger (a size class up for small ones), plus a `sockaddr` conversion at push or take, and a payload limit 256 bytes under `RATIO_MAX_DATA`.
- **Where:** `ratio_driver_push` (the `IN_MSG`/`OUT_MSG` arms), `ratio_driver_take_msg`, `to_sockaddr`/`from_sockaddr` in `sys/socket.c`.
- **To reverse:** point the `msghdr` at the caller's `sockaddr` and buffer, which then must stay put until the completion is reaped, as #3 describes. A connected socket's SEND and RECV need no address at all; since driver 2.1 `RATIO_RECV_DGRAM` receives one there with its truncation flag and no head (#21).
- **In other languages:** C and Zig pass a `msghdr` on the stack of a frame that outlives the op; Rust's io_uring runtimes own it in the op, as here.

## Correctness and liveness

### 1. A busy worker's last task can be stolen

- **What:** while a worker polls (`Remote::activity` is `POLLING`), a thief may take even its queue's only task, and a worker that starts polling with tasks queued wakes a sleeper.
- **Protects against:** a task queued behind a long or blocking poll never running: at 2 workers, a root that spins on a flag its child sets never finishes (48aac00).
- **Cost:** −16–18% MB/s at 28 workers (`bench/README.md`, "Liveness fix": 5069 → 4267 and 4553 → 3720); 1 worker unchanged. Mostly the extra wakes and their `Idle` lock.
- **Where:** `src/steal.rt:420` `kept` (the `busy` arm), and `src/runtime.rt:462-467` (the wake when polling starts).
- **To reverse:** `kept(len, _) = len - len / 2`, and drop the wake at the start of a poll. Must hold: no task blocks or spins; a long poll delays the one task behind it.
- **In other languages:** tokio has the same choice and tells users not to block. Language-independent.

### 4. No-lost-wakeup parking

- **What:** a worker registers in `Idle` under its lock, fences, rechecks for work, then blocks; `wake_one` fences and takes the `Idle` lock when anyone sleeps; every notify happens under that lock. The proof of no lost wakeup is the comment at the top of `src/runtime.rt`.
- **Protects against:** a worker asleep in its ring while stealable work waits.
- **Cost:** est. ~7% user at 1 connection: `park` is 2 of the 11 lock pairs per op (`bench/PROFILE.md`, after the lock work), and locks are 37% of user cycles. Less at 64 connections, where workers park less often. The fences are not measured.
- **Where:** `src/runtime.rt:397` `park`, `:260` `wake_one`.
- **To reverse:** with one worker, skip registration (no one could notify it). In general: park with a timeout and tolerate a delay instead of a lost wake. Must hold: something wakes a sleeper within a bound.
- **In other languages:** language-independent.

### 9. ACCEPT never waits

- **What:** ACCEPT is sent with `IORING_ACCEPT_DONTWAIT`; on `-EAGAIN` the task waits on READABLE (a non-exclusive `POLL_ADD`) and tries again.
- **Protects against:** a kernel bug where an accept being cancelled swallows the wakeup of the next one (ISSUES.md, kernel 1; liburing#1704), leaving a connection in the backlog.
- **Cost:** not measured: three ops and three wakes per accept that finds no connection, instead of one, and every READABLE waiter wakes on a connection. Zero for the benchmarks, which accept once.
- **Where:** `src/net.rt:305` `accept`, and the ACCEPT row of `OPS` in `sys/uring.c`.
- **To reverse:** a plain waiting ACCEPT. Must hold: never cancel an accept while another on the same socket is in flight, or a kernel with the fix.
- **Re-checked 2026-12-20:** liburing#1704 is still open with no reply, and the running kernel, 7.3.9, is the one it was found on; multishot ACCEPT arms the same exclusive wait. Stays.
- **In other languages:** language-independent.

### 21. `recv` reports truncation

- **What:** `ConnectedDatagram::recv`, for a connected socket, is a RECVFROM whose sender it drops, so that a datagram longer than the buffer gives `Err(EMSGSIZE)` instead of a short count that looks whole.
- **Protects against:** silently cut datagrams: a RECV truncates with no sign on every OS (Linux only reports it with `MSG_TRUNC` asked for, which macOS lacks).
- **Cost:** the head (#20), a 128-byte `ratio_msg` tail on the buffer (#22) and a sender written and decoded per datagram.
- **Reversed since driver 2.1**, truncation still reported: `recv` is a `RATIO_RECV_DGRAM` (`sys/CONTRACT.md` §8), which asks the OS for one datagram and its truncation and for no sender: io_uring's RECV with `MSG_TRUNC`, whose result, the datagram's whole length, reap cuts and flags; `recvmsg` with no name on kqueue; `WSARecv` on IOCP. It keeps the `ratio_msg` tail (#22) for the flag. Measured with `bench/driver_udp.c`: one driver thread with 64 receives in flight on a connected UDP socket, taking each with `take_msg` as the runtime does, against two sender threads; 5 interleaved rounds, medians [min–max]:

  | | MB/s | CPU ms per MB | user Mcycles per MB |
  |---|---|---|---|
  | RECVFROM, 1400 B | 371 [317–442] | 2.66 [2.24–3.10] | 0.312 [0.306–0.358] |
  | RECV_DGRAM, 1400 B | 322 [301–371] | 3.05 [2.63–3.25] | 0.281 [0.266–0.285] |
  | RECVFROM, 64 B | 17.3 [16.0–19.8] | 56.9 [49.6–61.8] | 5.65 [5.41–5.73] |
  | RECV_DGRAM, 64 B | 14.8 [11.7–18.8] | 66.4 [52.3–84.1] | 4.58 [4.53–5.05] |

  The user cycles fall as expected (−10%, −19%: no `from_sockaddr`, no head). They are 2–8% of the receiver's time, which is the kernel's per datagram, and the receiver ran saturated, so CPU per MB is 1000 / MB/s: the totals overlap and their medians lean the other way, which this noisy machine can't settle. Read it as: the user-side cost is gone; the kernel cost of a datagram is unchanged.
- **Where:** `src/net.rt` `ConnectedDatagram::recv`.
- **To reverse further:** `transfer(sys::RECV, ...)`, as `Stream::read` is, which drops the `ratio_msg` tail too. Must hold: the caller's buffer fits every datagram, or it accepts losing tails unseen.
- **In other languages:** Rust's `UdpSocket::recv` truncates silently; Go's `ReadMsgUDP` reports `MSG_TRUNC` in its flags.

### 23. A woken task runs again at most 4 times in a row

- **What:** after a task run that submitted ops, the worker enters the ring at once, and if that wakes the same task it goes to the front of the queue, up to `FRONT_RUNS` (4) runs in a row; the next goes to the back. Before 5fe50a0 every woken task went to the back (FIFO), and the ring was entered only when the queue ran dry, so each socket was touched once per batch of about 60 others.
- **Protects against:** one busy connection holding the worker. Per-connection bytes, max/min, 64 / 512 connections: FIFO 1.07 / 1.09, cap 4 1.05 / 1.14, cap 16 1.15 / 1.50, no cap starved connections outright (`bench/README.md`, "io_uring features and submission order").
- **Cost:** FIFO, now **reversed in ratio (cap 4, 5fe50a0)**, cost 21–23% CPU per MB, nearly all of it kernel time: cold sockets, and TCP traffic FIFO makes (receive queues held full, zero-window advertisements, a window update and a client wake per message, all softirq on the server's core, which `/proc` doesn't count; `bench/PROFILE.md`, "At 4e71b99"): on the bare ring, FIFO spends 0.187–0.202 ms of kernel time per MB at 64 × 16 KB and 0.329 at 512 × 200 KB, depth-first 0.150 and 0.129, against epoll's 0.139–0.161 and 0.163–0.168 (`bench/PROFILE.md`). What the cap of 4 still costs, ratio against itself, interleaved: CPU per MB 0.92 → 0.79 ms at 64 × 16 KB with a cap of 16 (−14%), 1.06 → 0.88 (−17%) and 0.71 (−33%, no cap) at 512 × 200 KB; at 64 × 16 KB no cap is no better than 16. One more `io_uring_enter` per task run that submitted, and about −5% throughput in the ping-pong latency workload.
- **Cap 8, measured and not kept** (`bench/README.md`, "Cap 8"): −7% CPU per MB at 512 × 200 KB (spread 1.10 → 1.15), but +3% at 64 × 16 KB (lease's beyond noise), nothing at 28 workers or in latency.
- **Where:** `src/runtime.rt` `FRONT_RUNS`, `Local::poll_io`'s `first`, `Queue::append`.
- **To reverse:** raise `FRONT_RUNS`. Must hold: some bound, or a connection that always has data starves the rest.
- **In other languages:** language-independent. epoll servers get the locality for free by reading one socket until it would block, and pay the same unfairness (one connection 3.6 MB, another 141 MB, in one 512 × 200 KB run).

### 30. Channels: a lock per message, and every waiting sender woken

- **What:** `sync::mpsc` keeps its queue, phase and wakers in one `Mutex<Chan>`: each send, receive, clone and drop takes it. A receive that frees room wakes every sender waiting for it, which race to fill it; the losers wait again. A oneshot takes its slot's lock once per send, poll and drop.
- **Protects against:** a lost wakeup. Woken one at a time, a sender dropped after its wake would take the wake with it, and with the receiver waiting on an empty queue and the others waiting for room, nothing would run. The lock is also what the proofs see through: the queue's bound, its order and the phase table are invariants of the locked `Chan` (P).
- **Cost:** not measured; no benchmark uses channels yet. One lock pair per message, plus a clone of the waker per poll that waits; with n senders waiting on a full queue, n wakes per receive and n − 1 of them wasted.
- **Where:** `src/sync/mpsc.rt` `Chan::take` (it takes all of `waiting`), `Send::poll`.
- **To reverse:** wake one sender per freed slot, and have a `Send` dropped after its wake pass the wake on; or a lock-free ring (as tokio's bounded channel, a semaphore over a block list). Must hold: a freed slot always reaches a waiting sender.
- **In other languages:** tokio's bounded `mpsc` wakes one waiter per permit and hands a dropped waiter's permit on; Go's channels take a lock per operation.

### 31. epoll and kqueue file ops block the worker

- **What:** readiness APIs have no file operations and call a regular file always ready, so on epoll and kqueue the driver's `wait` makes OPENAT's `open`, FSYNC's `fsync`/`fdatasync`, STATX's `fstat` and FTRUNCATE's `ftruncate` itself as it starts each op (driver 2.5), as READ and WRITE on a file already did. io_uring runs all of them in its kernel workers.
- **Protects against:** nothing unsafe; it buys simplicity. One contract and one Rattle `File` on every backend, with no thread pool in the driver for the tests, the fuzzer and a later Frama-C proof to cover.
- **Cost:** with the file in the page cache, none: 1 GiB written and read in 1 MiB blocks ran within 2% of io_uring, epoll ahead (`bench/README.md`, "Files"). Where a call blocks, the worker stops for its whole latency and its other tasks wait (thieves can take them, nerf #1): a cold read, a disk-bound write, an `fsync`, an NFS server. Not measured: tmpfs has no cold case, and dropping the cache needs root.
- **Where:** `sys/epoll.c` and `sys/kqueue.c` `attempt` (the file arms), `sys/posix.c` `file_op`.
- **To reverse:** a pool of blocking threads in `epoll.c` and `kqueue.c` that runs the call and posts the completion with a notify. Must hold: the op's held buffer stays the driver's until the pool's call returns, and CLOSE and cancel wait for it.
- **In other languages:** tokio runs every file op on its blocking pool on every backend; Go parks the goroutine and blocks an OS thread.

## Provability only

### 2. A lock per op and task transition

- **What:** a task's state and future sit in a `KeyedMutex<Lifecycle>`, and an op's in a `KeyedMutex<Inner>`. The ghost turns that prove "no lost wakeup" and "only the kernel's completion frees an op" are invariants of those locks (`docs/VERIFICATION.md`, stage 4).
- **Protects against:** nothing an atomic state machine couldn't; Rattle can say nothing about a plain atomic's value (`docs/VERIFICATION.md`, "What shapes the plan"), so the proofs need the lock. ratio once held the task state in an atomic byte.
- **Cost:** est. 8–24% user. These are 7 of the 11 lock pairs per op (`Queued::run` 2, `wake_by_ref` 1, `Op::poll` 2, `complete` 1, `Drop for Op` 1), and locks are 37% of user cycles (`bench/PROFILE.md`, after the lock work): 24% if every pair costs the same. An atomic design still pays a locked CAS per transition, so the win is perhaps half; the profile's own estimate for the op's lock alone is 8–10% (fix 2). At 98e8381 locks are 22.7% of user cycles and 9 pairs per op, 7 of them this entry's: about 2.8% of all CPU ("The account").
- **Where:** `src/op.rt:55` (`type Cell = KeyedMutex<Inner>`), `src/task.rt:115` (`life: Arc<KeyedMutex<Lifecycle>>`).
- **To reverse:** keep `lifecycle::next` and `op_next` as the transition tables and apply them with a CAS loop on an atomic state word; keep the waker in an `AtomicWaker`-style slot. Must hold: only the CAS into `Running` hands out the future, so one poller at a time; a wake during `Running` sets `Notified`, never a second queue entry; an op's buffer and cell are freed only after the `Reap` transition.
- **In other languages:** tokio does exactly this in Rust. C and Zig have the atomics; the proof becomes testing (loom, TSan).

### 8. `Queued` holds its own `Arc` of the lifecycle

- **What:** a queued task carries a second `Arc` to its lifecycle besides the one inside `Task`.
- **Protects against:** nothing at run time; a clause can't project through `Task`'s `Arc` cycle (ISSUES.md 11).
- **Cost:** est. <2% user: one more refcount increment and decrement per schedule, inside `wake_by_ref`'s 2.7–3.5%.
- **Where:** `src/task.rt:128`, and the `life.clone()` in `wake_by_ref` (`:197`).
- **To reverse:** reach the lifecycle through `task.0.life`.
- **In other languages:** free everywhere else.

### 14. `Weak<Local>` per call

- **What:** the thread-local holds a `Weak<Local>`; `try_current` upgrades it on every submit, schedule, cancel and spawn.
- **Protects against:** an unprovable panic at thread exit: a thread-local `Rc<Local>` reaches wakers, whose drop has no contract (ISSUES.md 10).
- **Cost:** measured ~0: the echo stress test's median is 0.28 s over 10 runs either way (b6b8976).
- **Where:** `src/runtime.rt:208` (`CURRENT`), `:212` (`try_current`).
- **To reverse:** a raw pointer or `&Local` in the thread-local, set by `work` and cleared before `Local` drops.
- **In other languages:** a plain thread-local pointer.

### 15. `try_borrow_mut` that refuses

- **What:** `submit`, `cancel` and `poll_io` take the slab and driver with `try_borrow_mut` and refuse (EBUSY), fall back, or skip the reap if either is taken.
- **Protects against:** a panic that couldn't be proved absent; the `RefCell` itself guards against aliased `&mut`.
- **Cost:** est. ~0: a flag check.
- **Where:** `src/runtime.rt:302-303`, `:566-567`, `:589`.
- **To reverse:** `borrow_mut`, or no cell at all in C. Must hold: nothing reached from a completion calls `submit`.
- **In other languages:** C and Zig have no cell; reentrancy is ruled out by structure.

### 17. Push before insert

- **What:** `submit` asks `Slab::vacancy` for the next key, pushes, and inserts only once the driver accepted.
- **Protects against:** a refused op losing its proof turn (stage 4).
- **Cost:** est. ~0: `insert` computes the vacancy again.
- **Where:** `src/runtime.rt:568-578`.
- **To reverse:** insert first and take the entry back on refusal.
- **In other languages:** either order works.

### 18. `prove!`s, `expect`s and ghost turns

- **What:** ghost counts (`Half`), `prove!` blocks, and `expect`s on transitions the proofs show can't fail.
- **Protects against:** nothing at run time.
- **Cost:** 0 for ghost state ("It takes no room, and its functions do nothing", Rattle `core/src/algebra.rt`) and `prove!`; a never-taken branch per `expect`.
- **Where:** `src/op.rt`, `src/task.rt`.
- **To reverse:** delete them; there is nothing to gain.

### 22. The address rides on the buffer and is split off

- **What:** `send_to` appends the encoded destination (120 bytes) to the caller's buffer, and `recv_from` 128 zero bytes for the sender; after the op, `split_off` gives the tail back as a new `Vec`. So each datagram allocates the encoded address or the room for it, and the split-off tail, and the caller's buffer may grow once to fit the tail.
- **Protects against:** nothing at run time. `split_off` states the buffer's length outright, so `send_to` and `recv_from` prove their length clause with no hand proof, and push takes one byte slice, as for every op.
- **Cost:** not measured: one or two small allocations and a 120- or 128-byte copy per datagram.
- **Where:** `src/net.rt` `transfer_with`; `op::complete` splits the op's bytes at its `len` for `take`.
- **To reverse:** keep the address in a fixed array in the op (`op::Inner`) and have `complete` take the sender into it, and `truncate` the buffer rather than split it, with a hand proof of the length like `transfer`'s (`proofs/Net.antt`).
- **In other languages:** pass the address beside the buffer; nothing to prove.

### 24. A run queue under a lock

- **What:** each worker's queue (and the injector) is a `Mutex<VecDeque<Queued>>` with an atomic length; the owner's pop and the reap's append each take the lock, as a thief's steal does.
- **Protects against:** nothing an owner-only deque with a lock-free steal end (Chase-Lev, as tokio's) couldn't; Rattle can't state what a plain atomic holds, so the queue's contents are proved through the mutex.
- **Cost:** 2 of the 9 lock pairs per op at one connection (`Queue::pop` 1, `poll_io`'s append 1): about 5% of user cycles if every pair costs the same, plus 2% for the `VecDeque` work itself (1-worker profile, `bench/PROFILE.md`).
- **Where:** `src/runtime.rt` `Queue` (`push`, `pop`, `append`, `drain`).
- **To reverse:** a ring buffer the owner pushes and pops with plain loads and stores, and thieves take from with a CAS on its head. Must hold: a task is taken by exactly one of the owner and the thieves.
- **In other languages:** tokio, Go and most work-stealing runtimes do this; C and Zig have the atomics, and the proof becomes testing.

### 25. A new waker per run

- **What:** `Queued::run` makes a `Waker` from a cloned `TaskRef` (an `Arc` increment) for each poll and drops it after (a decrement); an op's first pending poll stores a clone of it (`Inner::poll`), dropped when the completion wakes it.
- **Protects against:** nothing at run time. Rattle's `Waker::new` takes an owned task; there is no waker borrowed from the task for the length of a poll, as tokio's `waker_ref`.
- **Cost:** 2.1% of user cycles in `TaskRef::waker` and the waker's drop, plus part of the 4.1% in `Arc` drops (which #5 and #8 share) (1-worker profile, `bench/PROFILE.md`).
- **Where:** `src/task.rt` `Queued::run` (`Waker::new(task.clone())`), `src/op.rt` `Inner::poll` (`waker.clone()`).
- **To reverse:** a waker that borrows the queued task's reference for the poll and clones only when kept (`ManuallyDrop` over the task's own `Arc`, as tokio's `waker_ref`). Must hold: a kept waker owns its reference; the borrowed one never outlives the poll.
- **In other languages:** Rust's `Waker` API allows it (`std::task::Waker::from_raw` with a non-owning vtable); C and Zig have no wakers to count.

### 32. A pinned task keeps the shared engine

- **What:** a task pinned to one worker (`spawn_local`, `spawn_on`, docs/HYBRID.md) is only ever touched by that worker's thread, yet it keeps the lifecycle in an `Arc<KeyedMutex<..>>`, takes that lock per transition, its ops take theirs, and each run makes a `Waker`.
- **Protects against:** a second task engine. The lifecycle's ghost turns are proved through `KeyedMutex::with`; Rattle's one-thread `KeyedCell` has no `with` (ISSUES.md 19), so a lock-free pinned engine would be a second `task.rt` and `op.rt` with their proofs.
- **What a pinned task does avoid:** #1 and #4's wakes (a pinned task is never stealable, so queueing one never calls `wake_one`), #24's lock for a same-worker wake (its deque is a `RefCell`), and cache drift between cores.
- **Cost:** not measured alone. The locks are uncontended, a few tens of ns each. At 8 workers ratio-tpc moves 3–13% more than ratio-ws and spends 8% less CPU per echoed MB, and still 42–52% more per http request than the Rust per-core runtimes (`bench/README.md`, "Thread per core").
- **Where:** `src/task.rt` (`Task`, `Lifecycle`), `src/op.rt`, `src/runtime.rt` (`Local::pinned`).
- **To reverse:** a `KeyedCell::with`, or a `KeyedRefCell`, and the task and op engines generic over the cell. Must hold: only the home thread ever touches a pinned task's state, which `next_task` and `Queued::run` already prove.
- **In other languages:** glommio and monoio use `Rc` and `RefCell` for their tasks; a Rust port would do the same.

### 33. Shards don't balance

- **What:** a Shard (docs/HYBRID.md) runs its pinned tasks and never steals or lends; beside a pool it sends every roaming task there and takes none. A pinned task never moves, even when its shard is busy and another is idle.
- **Protects against:** nothing; it is the choice that thread per core is. It buys locality (a connection's task, ops, buffers and completions stay on one core) and no stealing traffic.
- **Cost:** with spinning noise on 2 of 8 CPUs, echo's per-connection spread was 7.4 on ratio-tpc against 1.45 on ratio-ws, the noisy shards' connections served late (it is 13–14 on tokio-tpc and monoio). With no heavy steps to send away, the hybrid's 2 pool workers mostly park: it moved 11–24% less than all shards. With heavy steps it wins: cold p99 697 µs against 1558 for all shards (`bench/README.md`).
- **Where:** `src/lifecycle.rt` (`row`, `lane`), `src/runtime.rt` (`next_task`, `steal`).
- **To reverse:** per task: `spawn` what should roam. Per runtime: more pool, fewer shards, or `run` for all pool.
- **In other languages:** the same trade in glommio, monoio and per-core tokio; tokio's multi-thread runtime takes the other side.

## Not used

### 26. No zero-copy send

- **What:** every SEND copies the caller's bytes into a kernel socket buffer (and, before that, into the driver's buffer, #3). `IORING_OP_SEND_ZC` would let the kernel send from the buffer itself.
- **Protects against:** a buffer reused while the kernel still holds it. A zero-copy send gives two completions: its result, and later a notification once the kernel is done with the pages, which over TCP means once the peer has ACKed them. The buffer must outlive both.
- **Cost:** on the bare ring (`bench/uring_proto.c`, flag `z`, two buffers per connection so a read never waits for a notification it needn't), 1 worker, interleaved, 5 rounds: with 64 KB reads, server CPU per MB 0.182 → 0.119 ms (−35%) at 64 × 16 KB and 0.310 → 0.146 (−53%) at 512 × 200 KB, but MB/s 3640 → 3160 (−13%) and 2310 → 2790 (+21%). With 16 KB reads it is unusable: 155 MB/s, because a send under one loopback MSS (64 KB) is ACKed late (delayed ACK), and its notification with it; with `TCP_QUICKACK` at the client the same run gives 2400 MB/s. On loopback the copy it saves is the server's; the client still copies out. Registered buffers on top changed nothing measurable.
- **Where:** `ratio_driver_push` and the SEND row of `OPS` in `sys/uring.c`.
- **To reverse:** in the driver, send from the pooled buffer with SEND_ZC and free that buffer only on the notification, so the contract (`sys/CONTRACT.md`) doesn't change. Must hold: the buffer outlives the notification, and a completion with `IORING_CQE_F_MORE` isn't the end of the op. Worth it only for large sends (64 KB and up) to a peer that ACKs promptly; kqueue and IOCP have no equivalent, so it would be io_uring only.
- **Reversible since driver 2.1:** `RATIO_SEND_ZC`, an opt-in opcode (`sys/CONTRACT.md` §8). io_uring's first CQE completes the op; take, and a lent buffer's free or reuse, give -EBUSY until the notification CQE, so the buffer outlives the kernel's use as above. kqueue and IOCP send it as SEND. It combines with lent buffers (#3), which removes the driver's copy too. Measured on `bench/driver_echo.c` with 64 KB reads (`-DSZ=65536`), 32 connections, same method as #3 (5 interleaved rounds, medians [min–max]):

  | | MB/s | server CPU ms per MB |
  |---|---|---|
  | lent, 32 × 200 KB | 3059 [2800–3380] | 0.327 [0.296–0.357] |
  | lent + SEND_ZC, 32 × 200 KB | 2757 [2498–2867] | 0.363 [0.349–0.400] |
  | copy, 32 × 200 KB | 2449 [2097–2815] | 0.408 [0.355–0.476] |
  | copy + SEND_ZC, 32 × 200 KB | 2405 [1896–2636] | 0.416 [0.380–0.528] |
  | lent, 32 × 16 KB | 3950 [3115–4208] | 0.253 [0.238–0.321] |
  | lent + SEND_ZC, 32 × 16 KB | 3515 [1149–3925] | 0.285 [0.255–0.870] |

  So on loopback it did not pay through the driver: +11% CPU per MB with lent buffers, +2% with copies, and fewer MB/s. With 16 KB reads it stalls as on the bare ring (69–504 MB/s against 4000–4500, three runs each). Two things differ from the bare-ring rows above: 32 connections, not 64 or 512, since io_uring charges the pages a zero-copy send pins to `RLIMIT_MEMLOCK` (8 MB here, hard), and past it SEND_ZC failed with -ENOMEM (512 connections did, and the echo reset them; since then the driver sends such a SEND_ZC again as a plain SEND from the same buffer, flagged `RATIO_MSG_COPIED`, so it costs a copy, not the connection); and the bare ring was measured in a quieter block. The kernel's 6.10 notes put the win above about 3 KB on real NICs, where the receiver isn't this machine copying the pages out again: measure there before turning it on.
- **In other languages:** the same in every language; tokio-uring and monoio expose it as a separate call.

## Latency for CPU

### 27. Timer slack

- **What:** `sleep` and `timeout` sit in their worker's timing wheel (`src/wheel.rt`), and a worker with timers sleeps in its ring until `SLACK` (50 µs) past the earliest timer's deadline (`ratio_driver_wait_min`'s `max_ns`), then fires every timer due by then. So timers due within 50 µs of each other cost one wake-up, and each fires up to 50 µs late, never early.
- **Protects against:** nothing; it buys CPU. Without slack the worker wakes once per distinct deadline. Measured with `examples/timers` (`bench/README.md`, "Timers"), CPU per timer op, slack 0 → 50 µs: 0.80 → 0.29 µs (sleep, 1 worker), 0.46 → 0.21 (timeout, 1 worker), 2.57 → 1.83 (sleep, 16 workers), 1.31 → 1.08 (timeout, 16 workers); p50 lateness 8–16 → 21–61 µs. 100 µs of slack would give 1.27 and 0.80 µs at 16 workers for p50 44–118 µs; 1 ms ticks with no exact bound (5ec9197) gave 0.17–0.76 µs for 1.0–1.3 ms.
- **Where:** `src/wheel.rt` `SLACK`, `Wheel::bound`.
- **To reverse:** `SLACK = 0`. On IOCP the wait is in milliseconds anyway, so there a timer is up to 1 ms late whatever the slack. Must hold: a timer fires only at or after its deadline, by the clock (`lifecycle::expiry`).
- **In other languages:** Linux's timer slack is 50 µs by default for the same reason; tokio rounds to 1 ms.

### 28. epoll backend: completions emulated on readiness

- **What:** where io_uring is refused, or with `RATIO_BACKEND=epoll`, the driver runs on `sys/epoll.c`: each op is tried at once; one that would block (`EAGAIN`) joins its fd's list and the fd is armed `EPOLLONESHOT` (`epoll_ctl`), then tried again when it fires. So an op that would block costs a failed syscall and an `epoll_ctl` beyond the one that succeeds, and the driver keeps its own lists and completion queue.
- **Protects against:** an fd that fires for nobody (one-shot: a socket with no op waiting stays quiet), and a reused fd number: every arm is an `epoll_ctl` on the file the number names now, so a closed file's registration is never mistaken for the new one's (CONTRACT.md §14, "epoll").
- **Cost:** measured (`bench/README.md`, "The driver's epoll backend against io_uring"), 1 worker: the driver echo's user cycles per MB 22 → 46k (64 × 16 KB) and 28 → 56k (512 × 200 KB), its CPU per MB +1%; ratio's CPU per MB +1% and −1%, within noise. io_uring's kernel path costs as much as the emulation's extra syscalls. A fair plain epoll loop (`epoll-r4`) is 20–30% cheaper than either backend.
- **Where:** `sys/epoll.c` `watch`, `arm`, `ready`.
- **To reverse:** register each fd once, edge-triggered for both directions, and drop the arm per op; it needs every close of a watched fd to be seen (ratio's own CLOSE is; `ratio_close` and `close(2)` aren't), or a reused number can hang. Must hold: an op that would block is never left without a wake.
- **In other languages:** mio and tokio register once, edge-triggered, and own every close of a registered fd through their types.

### 29. Datagram metadata ops copy and carry a 512-byte head

- **What:** `RATIO_SENDMSG` and `RATIO_RECVMSG` (driver 2.3) copy their payload into and out of a driver buffer, as #3 did before leases, behind a 512-byte head: the OS `sockaddr`, the `msghdr` and `iovec`, and 240 bytes of control messages (GSO segment, TOS, packet info). The caller passes and gets a portable `struct ratio_dgram`, which push and take translate.
- **Protects against:** the kernel reading a `msghdr`, address or control message from memory the caller freed or moved; and every binding building OS `cmsg`s by hand (CONTRACT.md §8, "Datagram metadata").
- **Cost:** a copy per op, the head's 512 bytes moving a 1200-byte datagram up a size class, and a translation per op. Not measured apart: at 1200-byte datagrams the whole path costs 0.09 ms CPU per MB with GSO or GRO, 0.9 ms without (`bench/README.md`, "QUIC-sized datagrams"); the per-datagram UDP path dominates.
- **Where:** `sys/common.c` `push`, `write_msg`; `sys/socket.c` `to_control`, `from_control`.
- **To reverse:** let a lent buffer carry a head in front of its payload, so GSO bursts go out of and GRO buffers land in caller-visible memory with no copy. Must hold: the head stays driver-owned while the kernel holds the op.
- **The Rattle layer** (`send_msg`, `recv_msg` in `src/net.rt`) adds #22's cost on top: it appends the 256-byte `ratio_dgram` (encoded, or zeroed room) to the caller's buffer and `split_off`s it back, so one or two more allocations per op, and the buffer may grow once to fit the head. Not measured apart; a GSO or GRO op carries up to 64 KB, so per byte it is small.

## The account

Where one worker's CPU goes at 64 × 16 KB, at 98e8381 (main, cap 4), as shares of all of ratio's CPU, so that every share is either inherent or on this list. Sources, all in `bench/PROFILE.md` ("At 98e8381"): user against kernel time and the kernel's split from interleaved runs of ratio, its own variants and the bare ring, in one session (`/proc` ticks, 5 rounds, medians); the user split from a `perf record` of user cycles (13.9k samples). The session's machine was loaded (other builds), which shifts work to the kernel: on a quiet machine user time is 20–22% of ratio's CPU, not 16%, and the user rows scale up by about 1.3.

| share | slice | entry |
|---:|---|---|
| 74% | kernel: TCP over loopback and io_uring for the same bytes and ops on a bare ring that runs depth-first (`uring_proto e`); epoll's whole kernel time is 69% of ratio's CPU here | inherent |
| 11% | kernel: what the cap of 4 leaves cold (cap 4 → cap 16: 0.764 → 0.662 ms/MB of kernel time) | #23 |
| 1.3% | kernel: the copies' buffers in cache (bare depth-first ring with and without ratio's copies: 0.671 → 0.683) | #3 |
| −2.3% | kernel: medians don't add (the three above are 86.3% against a measured 84%; cap 16's kernel time came out below the bare ring's) | |
| 5.9% | user: the driver's two `memcpy`s and its buffer pool (36.9% of user cycles) | #3 |
| 2.8% | user: 7 of the 9 lock pairs per op, on task and op state (`Queued::run` 2, `Op::poll` 2, `wake_by_ref` 1, `complete` 1, `Drop for Op` 1); locks are 22.7% of user cycles | #2 |
| 0.8% | user: the other 2 lock pairs, the run queue's | #24 |
| 0.3% | user: the run queue's `VecDeque` work | #24 |
| 0.3% | user: `TaskRef::waker` and the waker's drop | #25 |
| 0.7% | user: `Arc` drops and `Rc`/`Weak` traffic: op cells, `Queued`'s second `Arc`, wakers, `try_current` | #5, #8, #25, #14 |
| 0.3% | user: `wake_by_ref`'s own work, besides its lock | #2, #8 |
| 0.3% | user: `wake_one`'s SeqCst fence, even with no sleeper | #4 |
| 0.3% | user: slab `insert`, `vacancy`, `take` | #7, #17 |
| 0.2% | user: `owned`, the driver handle check | #11 |
| 0.1% | user: the op cell's allocation | #5 |
| 0.1% | user: `rattle_copy`, the echo's zero fill after a short read | #6 |
| 1.2% | user: op and task state machines (`Inner::poll`, `Queued::run`, `complete`, `Op::new`, `Drop for Op`, besides their locks) | inherent: any async runtime keeps per-op state |
| 1.1% | user: the driver's ring work (SQE fill, reap, `io_uring_enter` wrapper) | inherent |
| 0.7% | user: the program's futures (echo, `read`, `write_all`, `transfer`, the spawn wrapper) | inherent |
| 0.4% | user: `poll_io`'s loop, `work`, tail under 0.15% each | inherent |
| 0.3% | user: samples landing on kernel addresses (skid) | inherent |
| **≈ 100%** | 84% kernel + 16% user (the rows: 84.0 + 15.8) | |

So, at this point: about 75% is inherent (74% kernel less the rounding row, 3.7% user), and the rest is on the list. The biggest open costs are the cap's 11% (#23, a fairness choice), the copies' 7% (#3), and the locks' 3.6% (#2, #24). Reversing every user-side entry would leave about 4% of user work; the kernel side then decides, and a bare depth-first ring is within 10% of epoll there.

**Softirq time, left out above (4e71b99).** The table's "kernel" is `/proc`'s system time, which leaves out the softirq time spent on the worker's core; on loopback that is the receiving side's TCP work, which runs in the sender's softirq. Measured with `task-clock` against `schedstat` (`bench/PROFILE.md`, "At 4e71b99"), ratio's core at 64 × 16 KB is 18% user, 57% system and 24% softirq (0.049 + 0.156 + 0.066 ms/MB). Against a bare depth-first ring (0.005 + 0.137 + 0.033) its excess is user 0.044, system 0.019 and softirq 0.033 ms/MB: so with softirq counted, the inherent kernel share is 62% of the core, not 74%, and what order (#23) and the copies' cache (#3) leave in the kernel is 19% (0.052 ms/MB), not 12%. The driver's own C echo served FIFO costs as much as ratio (0.255–0.276 ms/MB) and served depth-first less than epoll (0.185–0.188 against 0.187–0.197, but see the correction below): the driver's bookkeeping is under 5% of it, and the rest of ratio's gap is order and the runtime's user work.

**Correction (4e71b99): the bare depth-first ring is no fair baseline.** It, and `driver_echo le`, serve 3–5 connections and starve the rest (`bench/PROFILE.md`, "At 4e71b99": per-connection spread inf at 64 and 512 connections, every round; a connection whose receives complete inline keeps the top of the stack with no bound). So the "inherent" rows above, taken from it, are a floor for a few connections streaming alone, not for a server that is fair. Measured fairness, 64 × 16 KB / 512 × 200 KB: ratio (cap 4) 1.07 / 1.09, FIFO ring 1.07 / 1.06, epoll 1.95 / 38.5. **The fair floor** (`bench/README.md`, "Fairness"): epoll capped at 4 reads per readiness event, then round-robin (`epoll_echo PORT 1 4`), spread 1.05 / 1.06, costs 0.231 / 0.331 ms/MB of the core against ratio's 0.290 / 0.431 and plain epoll's 0.196 / 0.207 (spread 1.83 / 40.8). So of ratio's gap to plain epoll at 1 worker, about 37% (64 × 16 KB) and 55% (512 × 200 KB) is fairness that any server pays, and the rest is ratio's. That rest splits (`bench/PROFILE.md`, "At fe0e4f1") into io_uring against epoll at equal fairness, 4–5% per MB (`driver_echo le8` against `epoll-r4`), and the runtime's per-op user work, 0.045 ms/MB at both points (ratio against `driver_echo le4`, the same policy): not the cap's policy, whose kernel time and enters per MB match `le4`'s.
