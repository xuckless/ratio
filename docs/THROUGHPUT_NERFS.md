# Throughput nerfs

Every place where ratio gives up speed on purpose, to be memory safe, correct or provable. These are choices, not bugs. Each one is listed with the single place to change, so a port to C, Zig or another language can take any one back knowingly.

How to read the costs:

- Numbers come from `bench/PROFILE.md` (one worker, 64 connections × 16 KB, `perf` on user cycles) and `bench/README.md` (MB/s). "% user" is a share of ratio's user-space cycles. At the profiled point user time was about 27% of ratio's total CPU, so multiply by about 0.27 for a share of all CPU; the kernel side is the rest and is not touched by anything here.
- "est." marks an estimate, with how it was made. Nothing labelled est. was measured on its own.
- File and line references are at ceacc68. `sys/uring.c` is cited by function name, since its lines move.

Groups:

- **M, memory safety.** Never reverse lightly: undoing one hands the invariant to the caller, and getting it wrong is use-after-free, a kernel write into freed memory, or a write into someone else's fd.
- **C, correctness or liveness.** Undoing one is memory safe, but can hang a task, lose a wakeup, or lose a connection.
- **P, provability only.** Exists because Rattle can prove this shape and not the faster one. Safe to reverse in a language without proofs, if the stated invariant is kept by hand.

## Summary, by cost

| # | group | what | cost | where |
|---:|:-:|---|---|---|
| 1 | C | A busy worker's last task can be stolen | −16–18% MB/s at 28 workers, 0 at 1 (measured) | `src/steal.rt:420` `kept` |
| 2 | P | A lock (`KeyedMutex`) per op and per task transition, not atomics | est. 8–24% user | `src/op.rt:55`, `src/task.rt:115` |
| 3 | M | Driver owns all kernel-visible memory: one copy per op | 10–13% user (measured) | `ratio_driver_push`, `ratio_driver_take` |
| 4 | C | No-lost-wakeup parking: `Idle` lock and SeqCst fences | est. ~7% user at 1 connection | `src/runtime.rt:397` `park`, `:260` `wake_one` |
| 5 | M | Op state in a heap cell shared by the future and the slab | est. 1–2% user, plus refcounts | `src/op.rt:187`, `:102` |
| 6 | M | Reads fill an initialized `Vec`, so short reads re-zero | 3.8% user before 7f90772, 0.2% after (measured) | `src/net.rt:331` `read` |
| 7 | M | Completions keyed by slab slot + generation, not by pointer | est. 1–3% user | `src/slab.rt`, `src/runtime.rt:562` `submit` |
| 8 | P | `Queued` holds its own `Arc` of the lifecycle | est. <2% user | `src/task.rt:128` |
| 9 | C | ACCEPT never waits; READABLE waits instead | 3 ops per idle accept; 0 in steady state (not measured) | `src/net.rt:305` `accept` |
| 10 | M | fd bitmap; CLOSE and `ratio_close` checked under the global lock | one global lock per close; 0 in steady state (not measured) | `ratio_driver_push`, `ratio_close` |
| 11 | M | Driver handles are generation-checked integers, owner thread only | est. <1% user | `owned` in `sys/uring.c` |
| 12 | M | Tagged users for ops with data; reserved users refused | est. ~0 | `TAGGED`, `ratio_driver_push`, `ratio_driver_reap` |
| 13 | M | `notify` under the global `table_lock` | ±0.5% MB/s (measured, lock-free variant) | `ratio_driver_notify` |
| 14 | P | `Weak<Local>` upgraded per submit, schedule, cancel, spawn | ~0 (measured) | `src/runtime.rt:208`, `:212` `try_current` |
| 15 | P | `try_borrow_mut` that refuses, instead of `borrow_mut` | ~0 (est.) | `src/runtime.rt:302`, `:566`, `:589` |
| 16 | M | Size caps and clamps: `RATIO_MAX_DATA`, `sys::count` | ~0 (est.) | `sys/driver.h`, `src/sys.rt:486` |
| 17 | P | Push before insert (`Slab::vacancy`) | ~0 (est.) | `src/runtime.rt:568` |
| 18 | P | `prove!`s, `expect`s and ghost turns | 0: ghost state takes no room | `src/op.rt`, `src/task.rt` |
| 19 | M | Windows: the IOCP router takes the global `table_lock` per batch of completions | one lock per batch of up to 64 on every completion's path (not measured) | `route` in `sys/iocp.c` |
| 20 | M | Datagram ops hold a 256-byte head (the peer's `sockaddr`, the `msghdr`) in the driver's buffer | a larger size class and an address conversion per SENDTO or RECVFROM (not measured) | `ratio_driver_push`, `ratio_driver_take_msg` |
| 21 | C | `Datagram::recv` is a RECVFROM, so truncation is reported | a sender's address written and decoded per datagram it didn't need (not measured) | `src/net.rt` `recv` |
| 22 | P | `send_to` and `recv_from` append their address to the buffer and `split_off` it back | one or two allocations per datagram (not measured) | `src/net.rt` `transfer_with` |

Checked and not a nerf: copying only the bytes that arrived (`src/op.rt:199`) saves work; at most one searching worker (`Idle::searching`) and the fairness interval are tokio's throughput choices, and were part of the scheduler fix that made 28 workers 5.8× faster; cancels going to the submitting ring are required by io_uring.

## Memory safety

### 3. Driver-owned buffers, copied in and out

- **What:** `push` copies a send's bytes into a driver buffer and the SQE points there; `take` copies a receive's bytes out after the completion is reaped. One `memcpy` per op with data.
- **Protects against:** the kernel writing into, or reading from, memory that was freed or moved after its future was dropped or its `Vec` reallocated. Also what makes a proof possible: Rattle takes an FFI call as touching its arguments only during the call (`docs/VERIFICATION.md`, "What shapes the plan"), and io_uring writes later.
- **Cost:** 10–13% user cycles (`bench/PROFILE.md`, hotspot 3: `__memmove_avx_unaligned_erms` 9.6%, 10.4% after the lock work). The `malloc` per op is gone (size-class pool, `bench/README.md`, +2–5% at 1 worker).
- **Where:** `ratio_driver_push` (`memcpy(bytes, data, len)`, `sqe->addr = bytes`) and `ratio_driver_take` (`memcpy(out, held->bytes, n)`).
- **To reverse:** set `sqe->addr` to the caller's buffer. The caller must then keep that buffer alive and unmoved until the completion is reaped, even if its future is dropped first. ratio is close already: the op's `Inner.bytes` lives in a cell that the worker's slab keeps until the completion (#5), and nothing touches `bytes` before `Finished`. So point the SQE at `Inner.bytes`, never resize it while the kernel holds it, and delete the `held` table (#12 goes with it). The ring's close must then wait for or cancel every op before the cell can go, or leak the cells, as the driver leaks buffers today (`sys/driver.h`).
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

### 19. Windows: the IOCP router under the table lock

- **What:** every completion on Windows passes the router thread (`sys/CONTRACT.md`, "IOCP"), which takes the process-wide `table_lock` for each batch of up to 64 packets it dequeues from the shared port, to look up each op's driver and repost to its port. Every worker's open, close, notify, CLOSE and `ratio_close` contend for the same lock.
- **Protects against:** reposting to a driver's port that a close is freeing, freeing a record its driver still links, and missing a packet at close: `backend_close` runs under the lock, so it sees every packet already reposted to its port and every record on its pending stack, and the router sees the driver gone before it touches it.
- **Cost:** not measured: a lock and unlock per batch, on the single router thread that every worker's completions share, plus waits behind other holders.
- **Where:** `route` in `sys/iocp.c` (`lock_table()` around the batch).
- **To reverse:** look drivers up without the lock (an entry per driver with an atomic serial or a reference count), and make close wait out the router (a router-side epoch the close waits for, or a per-driver count of packets in transit) before it frees the port and the records. Must hold: no repost to a freed port, no free of a record still linked, no packet left behind at close.
- **In other languages:** the same with any shared-port design; per-driver ports avoid the router but break moving sockets between workers.

### 20. Datagram ops carry their peer in the driver's buffer

- **What:** SENDTO and RECVFROM hold a 256-byte head before their bytes (`struct head`, `sys/common.h`): the peer as the OS's `sockaddr`, its length, the flags, and the backend's `msghdr` and `iovec`. Push converts SENDTO's `struct ratio_addr` into it; take_msg converts RECVFROM's sender back.
- **Protects against:** the kernel reading a `msghdr` or `sockaddr`, or writing the sender, into memory freed or moved after push returned: io_uring reads the `msghdr` when the op runs, and IOCP writes the sender at completion. The same rule as #3, for the address. Also keeps every OS's `sockaddr` layout out of the bindings.
- **Cost:** not measured: each datagram op's buffer is 256 bytes larger (a size class up for small ones), plus a `sockaddr` conversion at push or take, and a payload limit 256 bytes under `RATIO_MAX_DATA`.
- **Where:** `ratio_driver_push` (the `IN_MSG`/`OUT_MSG` arms), `ratio_driver_take_msg`, `to_sockaddr`/`from_sockaddr` in `sys/socket.c`.
- **To reverse:** point the `msghdr` at the caller's `sockaddr` and buffer, which then must stay put until the completion is reaped, as #3 describes. A connected socket's SEND and RECV need no address at all.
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
- **In other languages:** language-independent.

### 21. `recv` reports truncation

- **What:** `Datagram::recv`, for a connected socket, is a RECVFROM whose sender it drops, so that a datagram longer than the buffer gives `Err(EMSGSIZE)` instead of a short count that looks whole.
- **Protects against:** silently cut datagrams: a RECV truncates with no sign on every OS (Linux only reports it with `MSG_TRUNC` asked for, which macOS lacks).
- **Cost:** not measured: the head (#20), a 128-byte `ratio_msg` tail on the buffer (#22) and a sender written and decoded per datagram.
- **Where:** `src/net.rt` `Datagram::recv`.
- **To reverse:** `transfer(sys::RECV, ...)`, as `Stream::read` is. Must hold: the caller's buffer fits every datagram, or it accepts losing tails unseen.
- **In other languages:** Rust's `UdpSocket::recv` truncates silently; Go's `ReadMsgUDP` reports `MSG_TRUNC` in its flags.

## Provability only

### 2. A lock per op and task transition

- **What:** a task's state and future sit in a `KeyedMutex<Lifecycle>`, and an op's in a `KeyedMutex<Inner>`. The ghost turns that prove "no lost wakeup" and "only the kernel's completion frees an op" are invariants of those locks (`docs/VERIFICATION.md`, stage 4).
- **Protects against:** nothing an atomic state machine couldn't; Rattle can say nothing about a plain atomic's value (`docs/VERIFICATION.md`, "What shapes the plan"), so the proofs need the lock. ratio once held the task state in an atomic byte.
- **Cost:** est. 8–24% user. These are 7 of the 11 lock pairs per op (`Queued::run` 2, `wake_by_ref` 1, `Op::poll` 2, `complete` 1, `Drop for Op` 1), and locks are 37% of user cycles (`bench/PROFILE.md`, after the lock work): 24% if every pair costs the same. An atomic design still pays a locked CAS per transition, so the win is perhaps half; the profile's own estimate for the op's lock alone is 8–10% (fix 2).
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
