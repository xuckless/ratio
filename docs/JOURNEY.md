# The journey

What happened in ratio, in order, with the commit for each step. The deep references hold the numbers and proofs;
this page says what was tried, what was kept, and what turned out wrong. Dates are 2026-12.

## 1. A C driver and a Rattle runtime (18th)

Rattle's library has no io_uring, `mmap` or raw syscalls, and its `asm fn`s can't switch stacks
([ISSUES.md](../ISSUES.md), 1 and 2). So ratio started as two halves: a C io_uring driver behind a small completion
API (184e634), and a Rattle runtime of stackless tasks, ops and work-stealing workers above it (3deffec), with a
staged plan for proving it written the same day (1f686e0, [VERIFICATION.md](VERIFICATION.md)).

The first compile needed only fixes the compiler's messages named (a3af23e; ISSUES.md 7–9). The first real bug was
the kernel's: an accept submitted while another accept on the same socket is cancelled can miss its wakeup and leave
a connection in the backlog. ratio's ACCEPT never waits since (99e10e1; nerf #9), and the race was reported as
[axboe/liburing#1704](https://github.com/axboe/liburing/issues/1704).

## 2. Proofs, stage by stage (18th)

- **Stage 1, pure transitions.** The task lifecycle (4e09459): no lost wakeup, Done is final. The op lifecycle and
  the steal arithmetic (5d4f163). The default tactic proves all of it.
- **Stage 2, safe restructuring.** Ops keyed by slab slot and generation instead of a raw pointer (edeed57), so a
  stale completion finds nothing instead of being undefined behaviour.
- **Stage 3, true axioms.** The driver came to own every byte the kernel touches, with integer handles and every call
  safe at any arguments (252b16d), so Rattle could take its imports as axioms that hold. Then `sys`, `op`, `net` and
  `time` proved (7c9e79a), then the whole crate (b3dc1d4): memory safe, no undefined behaviour.
- **Stage 4, panics.** A hand proof first showed a task's atomic state byte always decodes (2718a1f); moving the state
  under a mutex with ghost turns made it unnecessary and proved task and op transitions never panic (65e514f,
  0b8243e). `submit` and `cancel` now refuse instead of panicking (9f94c36).
- **Stage 5, wakers: blocked.** A `Waker`'s wake, clone and drop carry no contract in Rattle, so nothing that holds
  one can be proved panic-free (7d58285; ISSUES.md 13). Marking the whole crate `#![never_panics]` was tried and
  reverted: 37 opt-outs and counting, for one function proved (03692f8; ISSUES.md 12). What the futures give was
  stated and proved instead (f51bc08).

A mistake fixed on the way: the thread local held a leaked `&'static Local`, so each worker leaked its state once per
`run`, until it became a `Weak` (b6b8976; ISSUES.md 10).

## 3. Hardening the driver (18th)

Fuzzing the driver found five bugs, fixed together (1323cd0), among them `take` freeing bytes the kernel still held.
A CLOSE on the driver's own eventfd could let `notify` write into a stranger's socket; the driver now refuses ops and
closes on any live driver's fds (d2c9af6, cd8b571; nerf #10).

## 4. The first benchmarks, and the scheduler (18th)

Against a plain epoll echo (0778c86), ratio got slower with 28 workers than with one. Every schedule woke a parked
worker, which stole a queue's only task, so connections hopped between workers on nearly every op. Waking only for
stealable work, after tokio's scheduler, made 28 workers 5.8× faster (13bac6e;
[bench/README.md](../bench/README.md), "Fixed: idle workers spun").

That fix had a liveness bug: never stealing a queue's last task left a task queued behind a spinning poll unrun
forever. A busy worker's last task can be stolen now, at −16–18% throughput at 28 workers (48aac00). It is the first
entry in [THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md).

Then a profile (d734153) and six commits that cut the locks per op from 13 to 11, keeping every proof (595cf4a). One
of them, `write_all` giving its buffer back whole, changed a proved clause (7f90772), and the new clause caught a
`write_all` that answered `Ok` to a zero write; its step after each write is now proved to stop there (41abfd5).

## 5. Accounting for every cost (18th)

The comparison grew to tokio and monoio (ceacc68), and every speed given up on purpose went into
[THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md) (43aed26), each with its cost and the one change that reverses it.
Three kernel-side io_uring ideas (poll-first receives, fewer enters, multishot receive) were measured and none kept
(2b15d82).

## 6. One driver, three operating systems (18th–19th)

The driver became `libratev`, a C library with no Rattle in it (b6f0dfb), specified in
libratev's [CONTRACT.md](https://github.com/xuckless/libratev/blob/main/docs/CONTRACT.md) (1030e45) and tested in CI on its own (8499142). A kqueue backend for macOS and
FreeBSD (e02d8cc) and an IOCP backend for Windows (8b067b9) followed, passing the same contract tests. The Rattle
side stays on Linux: Rattle builds for x86-64 Linux only (1d6414e; ISSUES.md 5).

## 7. Submission order and the account (19th)

On a bare ring, serving the socket that just completed first was much faster than serving every socket once per
batch, but unbounded it let one connection hold the worker. ratio landed it with a cap of 4 runs in a row
(5fe50a0, `FRONT_RUNS`): 1-worker throughput +26–30%. A 1 KB array zeroed on every reap, newly hot after that change,
was found and fixed (98e8381). Then every slice of one worker's CPU was accounted against the nerfs, kernel included
(cbfff23; [The account](../THROUGHPUT_NERFS.md#the-account)). Two surveys followed:
[ALGORITHMS.md](ALGORITHMS.md) and [C_DRIVERS.md](https://github.com/xuckless/libratev/blob/main/docs/C_DRIVERS.md).

## 8. Datagrams, then driver 2.1 and leases (19th)

UDP and Unix sockets and IPv6 came to the driver (7c74f95) and the runtime, with proved output contracts (c6631d0).
Driver 2.1 added lent buffers (5b3c929): zero copy that keeps the driver's ownership. ratio wraps them as a linear
`Lease`, proved on two narrow axioms (2c8bf2d; [VERIFICATION.md](VERIFICATION.md), stage 6): about 6–7% less CPU per
MB at one worker. 2.1 also brought `RATEV_RECV_DGRAM`, opt-in `RATEV_SEND_ZC` (which did not pay on loopback), a
drain at close, and an IOCP router without the global lock per batch.

## 9. Fairness, and a correction (19th)

A six-server comparison (4e71b99) and a decomposition (96ea9cd) concluded that a bare ring served depth-first came
within 8% of epoll, and that service order explained ratio's gap. **That was wrong.** Once the load client printed
each connection's share (e5e441b), the depth-first servers turned out to serve 3–5 connections and starve the rest;
epoll itself was unfair too, and tokio as well. The fix to the method was a fair baseline: epoll capped at 4 reads
per turn (fe0e4f1). Against it ratio's gap splits into io_uring's 4–5% and the runtime's per-op work (2b9ce65;
[bench/PROFILE.md](../bench/PROFILE.md), "At fe0e4f1"). Both the wrong claim and its correction stay in the record.

A cap of 8 instead of 4 won at 512 connections and lost at 64, so 4 stayed (6d6c047). A waker without refcount
traffic removed two of three count pairs per op but gave no measurable gain, and was held back
([ALGORITHMS.md](ALGORITHMS.md), rank 3).

## 10. Timers (19th)

Driver 2.2 added `ratev_driver_wait_min`, a wait that gathers completions (303db43). Gathering in ratio's park bought
throughput at 28 workers but made low-load latency 3.5–15× worse, so the park still wakes at the first completion.
The call's time bound went to timers instead: a timing wheel per worker replaced a TIMEOUT op per timer (5ec9197),
then slept to the exact earliest deadline rather than the next millisecond, which had left timers about 1 ms late
(1e9883f). 50 µs of slack is nerf #27.

## 11. Rust, the thread local, multishot (20th)

- **Rust dialect.** One std-only client source builds with rustc and with Rattle, proved, and the echo server runs
  from a `.rs` root (8198876).
- **The thread local, proved.** ISSUES.md 12 was worked around with no Rattle change: the `thread_local!` macro
  written out with its contracts, and `Rc::into_inner` so dropping a worker's handle can't run its drop. `submit`,
  `schedule`, `cancel` and the rest now prove panic-free (5a4c685).
- **Multishot receive, built and not landed.** In the driver over a provided-buffer ring, it cost 19–49% more CPU per
  MB where it was fair, and at 512 connections its only gain came from starving connections (c5e89de;
  [bench/PROFILE.md](../bench/PROFILE.md)).
- **An epoll backend for the driver.** The same library picks epoll where io_uring is refused, so one binary runs in a
  default Docker container; the proved runtime is unchanged. At 1 worker it costs what io_uring does, within 1% CPU per
  MB: the emulation's extra syscalls weigh what io_uring's kernel path does ([bench/README.md](../bench/README.md);
  [THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md), 28).

## 12. Datagrams for QUIC (20th)

- **Driver 2.3: SENDMSG and RECVMSG** with a portable `struct ratev_dgram`: GSO and GRO on Linux, the TOS (ECN) and
  each datagram's local address and interface both ways, `ratev_set_option` for the socket options. Every backend
  meets the contract: kqueue carries the TOS and addresses but refuses GSO, IOCP refuses all metadata, each with a
  documented -EOPNOTSUPP. With 1200-byte datagrams on one core, GSO sends 16× the datagrams of one SENDMSG each at a
  tenth of the CPU per MB, and GRO receives 3.9× ([bench/README.md](../bench/README.md), "QUIC-sized datagrams").
- **Batches without a batch opcode.** The ABI already batches (push N, wait once): on io_uring that is one enter for
  N SQEs, all a sendmmsg-style op would be. The epoll backend gives neighbouring datagram ops to the kernel in one
  `sendmmsg` or `recvmmsg`.
- **An old kernel falls back to epoll at open**, found by probing io_uring's opcodes, instead of failing ACCEPT later.
- **The Rattle API for it.** `send_msg` and `recv_msg` on `Datagram` and `ConnectedDatagram` take and give a
  `DgramMeta` (local address, GSO/GRO segment, TOS, interface), and `set_option` takes a `SocketOption`. They ride
  on `transfer_with`, so their length clauses and the validity of every decoded address proved with no hand proof
  and no new axiom. `examples/udp_echo` now echoes with GRO in and GSO out, as `examples/dgram_echo` does in C.

## 13. A drain at shutdown (20th)

Since driver 2.1 `ratev_driver_drain` could close a ring without a leak, but the runtime never called it: `run`
dropped every op still in flight with its worker, and the close leaked their buffers by design. Now each worker
ends through a lifecycle of its own in `src/lifecycle.rt`, Serving → Draining → Closed, or Leaked past a one-second
deadline. Draining cancels every op in the slab and reaps until the slab is empty, so each op is released by its own
completion as before and an abandoned lent op's buffer goes home; the driver's drain then takes what the slab never
tracked. `ring_next` and `settled` are proved: Closed only after a drain that emptied both. A test per case checks
every ring Closed on both backends: reads pending on idle sockets (each ECANCELED), a timer armed, ops dropped in
flight, and leases held by tasks.

## 14. A ghost id for each task's output (20th)

A `JoinHandle` promised nothing: ghost state holds only numbers, so its clause couldn't name its task's future
(ISSUES.md, 14). But a task id is a number. Each spawned task now leaves its output in a `Slot` keyed by a ghost id,
two `Half` pairs whose turns the task's `Filler` and the handle hold, and the slot moves through a fifth table in
`src/lifecycle.rt`: Empty → Filled → Taken, or Dropped if the handle goes first, with Taken and Dropped final.
Proved: a handle takes only from its own task's slot, at most once, never before the fill, and its three transitions
never panic. Not yet: that what it takes is the value its task finished with, which needs a ghost that holds a `T`.
Tests: 1009 handles awaited in shuffled order from tasks on other workers, stolen tasks, handles dropped before and
after their task ends (the output is dropped either way), on io_uring and epoll.

## 15. Channels (20th)

ratio had no way for tasks to talk but a `JoinHandle`. Its slot was already a oneshot, so it moved to `sync::oneshot`
with one more phase, Unsent, for a sender dropped before sending, and a `JoinHandle` became a oneshot's receiver; every
clause of the handle's proof held unchanged. `sync::mpsc` is a bounded channel under one lock, moved through a sixth
table, Open → Shut → Deserted. Proved: a oneshot's receiver gets at most one value, only its own sender's; the bounded
queue never exceeds its capacity, a send appends and a receive takes the front, a send is taken only while the
channel is open, `None` comes only once it is shut and empty, and the receiver's drop hands every queued message out.
The mutant that found a gap: a slot that ended an Empty oneshot as if its sender had gone, which no clause named
until `claim` stated the phase each answer comes from. Not stated: that the futures give what the locked channel
gave (a ghost would have to hold a `T`), and that the sender count is right. Tests: up to 32 senders across workers,
a stress row of 160000 messages, back-pressure, every way a channel ends, and `examples/pipeline`.

## Files (driver 2.5)

`fs::File` on four new driver opcodes: OPENAT, FSYNC, STATX and FTRUNCATE. The driver owns the path as it owns every
byte the kernel reads, so push checks it: one NUL, at the end, 4096 bytes at most; the Rattle side checks the same
before it gets there, and proves it (`encode_path`, a loop invariant over the bytes). STATX gives a portable
`ratev_stat`: io_uring writes a `struct statx` into 256 bytes of held room after push returns, and reap writes the
8-byte answer over its start. No cursor reads or writes: a `File` is shared by `&self`, and a cursor would race
between tasks; `read_at` and `write_at` carry their offset, as `pread` does. `write_all_at` and `Stream::write_all`
now share one proved loop. No lifecycle row was added: file ops are copied ops, and a `File` drops through the same
unwatched-op path as a cancel. epoll and kqueue make the calls inline (nerf 31), which costs nothing with a warm cache;
Windows gives -EOPNOTSUPP until IOCP has an OPENAT. A dropped `open` future leaked its fd, as a dropped `accept` did.

## Fds nobody owns

An ACCEPT or OPENAT whose future is dropped still makes an fd if the kernel completes it before the cancel, and
nobody owned it: a timeout around `accept` leaked one fd per lost race. One more output of the op lifecycle fixes it:
`lifecycle::orphan` gives the fd to close on Abandoned × Reap and Completed × Discard (dropped after the completion
but before the poll read it, a leak the same way), when `gives_fd`, the table of fd-making opcodes, says so and the
result is an fd. The reap and the drop close it at once with `ratev_close`: nobody else knows the fd, so no op on the
ring needs cutting off, and a CLOSE pushed during a drain could miss the ring's close. Proved: closed only there, and
always there. Tested: the process's fd count after an accept or open dropped in flight, dropped unread, or awaited.

## Thread per core beside work stealing (driver 2.6)

The owner wanted ratio to show on busy servers and proxies, and a build where thread per core and work stealing live together. The design went first ([HYBRID.md](HYBRID.md)): a task is roaming or pinned, a worker is a Shard or a Pool worker by one table, and `lifecycle::lane` places every scheduled task. The seam was placement as data on the task, so the proved engine stayed one; a lock-free pinned engine would have been a second `task.rt`, since Rattle's one-thread `KeyedCell` has no `with` (ISSUES.md 19). The run gate is one check in `next_task`, which made "a pinned task runs only on its home" a clause, not an argument: `Queued`'s model became its `Home`, and `Queued::run(at)` requires it. Every new clause was mutation-checked on the first try.

The test of `bind_shard` failed at first, and was right to: all 32 connections went to one shard. Each shard's listener had SO_INCOMING_CPU, and the test's client ran on a shard, so on loopback every connection's packets were handled on that shard's CPU and Linux gave each to its listener. The test now asserts that steering, and the benchmark notes that on loopback with clients elsewhere the option is inert.

The numbers, in a noisy session (`bench/README.md`, "Thread per core"): all shards beat ratio's own stealing by 3–13% in throughput with less CPU per MB; the hybrid, sending heavy requests to its pool, gave cold connections a p99 of 697 µs under skew against 1457–1563 µs for every per-core runtime; and ratio still trails tokio, monoio and glommio per request, now by its per-op costs rather than its scheduler.

## The driver moves out

The C driver left `sys/` for its own repository, [libratev](https://github.com/xuckless/libratev), with its history, its CI, its proofs and its
docs, its prefix `ratio_` renamed `ratev_`. ratio takes it as a Bazel module pinned to a commit; nothing on the
Rattle side changed but the names.

## A lock-free run queue, tried and taken out

libratev's work-stealing deque took the place of each worker's locked queue, newest first and then oldest first with a
front slot, and lost: no difference with sockets at 8, 16 or 28 workers, and 22–35% more CPU per spawn in a burst. The
mutex came back ([HYBRID.md](HYBRID.md), "Run queue: the deque that lost").

## The driver since

The Frama-C proofs of the C driver, begun here, now cover libratev's `common.c` and `socket.c`, so most of what the
Rattle side assumes of the shared bookkeeping is proved ([DRIVER_PROOFS.md](https://github.com/xuckless/libratev/blob/main/docs/DRIVER_PROOFS.md)).
libratev has moved on to ABI 3.0; ratio stays on the 2.6 it pins until its binding is moved over.

## Corrected along the way

| What was believed | What was true | Where |
|---|---|---|
| A depth-first bare ring is within 8% of epoll; order explains the gap | It starved all but 3–5 connections; the fair floor is a capped epoll | [PROFILE.md](../bench/PROFILE.md), "At 4e71b99" |
| Never stealing a queue's last task is safe | A task behind a spinning poll never ran | 48aac00, nerf #1 |
| `write_all` handled a zero write | Its new clause caught it answering `Ok` to one | 7f90772, 41abfd5 |
| The driver's `take` freed only bytes the kernel was done with | With another op on the same user completing first, it freed bytes the kernel still held (the fuzzer) | 1323cd0 |
| A thread-local `&'static` per worker was harmless | It leaked each worker's state once per `run` | b6b8976 |
| A 1 ms timer wheel was precise enough | Timers fired about 1 ms late | 1e9883f |
| Multishot receive would save kernel work | It cost more where fair, and starved connections where cheaper | c5e89de |
