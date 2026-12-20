<p align="center"><img src="assets/brand/wordmark.svg" alt="ratio" height="44"></p>
<p align="center"><a href="https://github.com/xuckless/ratio/actions/workflows/driver.yml"><img src="https://github.com/xuckless/ratio/actions/workflows/driver.yml/badge.svg" alt="driver CI"></a> <a href="https://github.com/xuckless/ratio/actions/workflows/rattle.yml"><img src="https://github.com/xuckless/ratio/actions/workflows/rattle.yml/badge.svg" alt="Rattle CI"></a> <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-blue" alt="Apache-2.0"></a> <a href="https://github.com/anthropics/rattle"><img src="https://img.shields.io/badge/built%20with-Rattle-555" alt="Built with Rattle"></a></p>

**An async I/O runtime, proved in stages.** ratio is written in [Rattle](https://github.com/anthropics/rattle):
io_uring underneath, stackless tasks on work-stealing workers above, in the spirit of tokio and zio. Its C driver is
a standalone library for any language, with io_uring, kqueue and IOCP backends. Every speed it gives up for safety or
for proofs is measured and listed in **[THROUGHPUT_NERFS.md](THROUGHPUT_NERFS.md)**, with the one change that takes
each back.

Rattle is Anthropic's research-preview, dependently typed systems language. ratio is an independent experiment in it,
not an Anthropic project.

```rattle
async fn echo(stream: TcpStream) {
    let mut buffer = vec![0u8; 16384];
    loop {
        let (read, filled) = stream.read(buffer).await;   // the buffer is the op's until the kernel is done
        let Ok(count) = read else { return };
        if count == 0 { return; }
        let mut reply = filled;
        reply.truncate(count);
        let (written, mut sent) = stream.write_all(reply).await;
        if written.is_err() { return; }
        sent.resize(16384, 0);
        buffer = sent;                                    // the same allocation serves the next read
    }
}

ratio::run(workers, async {
    let listener = TcpListener::bind(&SocketAddr::V4([127, 0, 0, 1], 7007))?;
    loop {
        let stream = listener.accept().await?;
        drop(ratio::spawn(echo(stream)));
    }
});
```

The whole server, with a zero-copy variant over a `Lease`, is [examples/echo](examples/echo/src/main.rt).

## What you get

- **Cancellation that can't corrupt memory.** Dropping a future mid-read never frees memory the kernel may still
  write: the op lives in its worker's slab until the kernel's completion arrives, and that is proved.
- **No lost wakeups, proved.** A task's lifecycle is one state moved by one transition table. A wake on a live task
  always leaves it queued or marked, and only one thread polls it at a time.
- **Memory safe under the driver's axioms.** Every module is proved free of undefined behaviour, with every stated
  clause holding, and much of the runtime is proved never to panic. What isn't, and why, is [below](#what-is-proved).
- **A driver for any language.** `sys/` is `libratio_driver`, a completion API (`push`, `wait`, `reap`, `take`,
  `notify`) where the driver owns every byte the kernel touches, so a binding never keeps a buffer alive under the
  kernel. io_uring on Linux, kqueue on macOS and FreeBSD, IOCP on Windows, all held to one
  [contract](sys/CONTRACT.md). On Linux, where io_uring is refused (Docker's default seccomp profile,
  `kernel.io_uring_disabled`), the same library falls back to epoll; `RATIO_BACKEND=epoll` forces it.
- **Zero copy when you want it.** A `Lease` is a buffer the driver lent: reads land in it and writes go from it, on
  narrow axioms ([stage 6](docs/VERIFICATION.md)). It frees itself on whatever thread drops it (driver 2.4).
- **Channels, proved.** `sync::oneshot` carries one value: a receiver gets at most one, only its own sender's,
  and an error if that sender was dropped. `sync::mpsc` is bounded and multi-producer: a send waits for room, the
  queue never holds more than its capacity, messages come out in the order they went in, none is duplicated or lost
  while the receiver lives, and `recv` gives `None` only once the channel is shut and empty. A `JoinHandle` is a
  oneshot's receiver.
- **Files.** `fs::File` (driver 2.5): `open` with `OpenOptions`, `read_at`, `write_at`, `write_all_at`, `sync_all`,
  `sync_data`, `len`, `set_len`, and a close on drop. Native io_uring ops; on epoll and kqueue the blocking call,
  inline ([nerf 31](THROUGHPUT_NERFS.md)); not yet on Windows. A 1 GiB file goes at 4.6 GB/s written and 7.0 GB/s read
  in 1 MiB blocks, warm ([bench/README.md](bench/README.md), "Files"; `examples/files`).
- **Thread per core and work stealing in one build.** `run` steals as before; `Builder::new().shards(n).pool(m)`
  pins `n` workers to CPUs, each serving its own connections with tasks that never move, beside `m` workers that
  steal, where a shard sends CPU-heavy steps with `spawn`. It is proved that a pinned task is polled only on its
  worker and that `steal` never takes one. Under skew the hybrid gave cold connections a p99 of 697 µs where every
  per-core runtime measured gave 1457–1563 ([docs/HYBRID.md](docs/HYBRID.md), [bench/README.md](bench/README.md)).
- **TCP, UDP and Unix sockets** over IPv4, IPv6 or a path, and `sleep` and `timeout` on a timing wheel per worker.
- **Datagrams for QUIC.** The driver (2.3) sends many datagrams in one GSO call and receives GRO's coalesced
  buffers, carries the ECN bits and each datagram's local address both ways, and on epoll hands neighbouring datagram
  ops to the kernel in one `sendmmsg` or `recvmmsg`: 1200-byte datagrams at 6.6 M/s sent and 7.0 M/s received on one
  core ([bench/README.md](bench/README.md), "QUIC-sized datagrams"). In Rattle, `send_msg` and `recv_msg` take and
  give a `DgramMeta`, with `set_option` for the socket options (`examples/udp_echo`; in C, `examples/dgram_echo`).
- **Ordinary Rust, too.** Rattle reads a `.rs` file as Rust. One client source builds with both rustc and Rattle,
  and the echo server runs from a `.rs` root.
- **An honest account.** Benchmarks against epoll, tokio and monoio with per-connection fairness, every deliberate
  cost priced, and the mistakes made along the way left in, corrected ([the journey](docs/JOURNEY.md)).

## Design

Written in the [caveman-code](https://github.com/xuckless/caveman-code) style: behaviour as tables (opcodes, lifecycle transitions), every lifecycle one explicit state moved by one proved transition function (`src/lifecycle.rt`), and table-driven tests. It suits Rattle, since a table is also the easiest thing to specify and prove.

| Layer | File | What it does |
|---|---|---|
| Driver API | `sys/driver.h` | Completion-based: `push` an op with its input bytes, `wait`, `reap` completions, `take` an op's output, `notify` from any thread. The driver owns all memory the kernel touches, drivers are integer handles, and every call is safe at any arguments on any thread, so Rattle can take these functions as true axioms. Specified in [sys/CONTRACT.md](sys/CONTRACT.md); version 2.5. |
| io_uring | `sys/uring.c` | Raw syscalls, no liburing. Opcodes map by table. An eventfd read in the ring lets other threads wake a parked worker. |
| kqueue | `sys/kqueue.c` | macOS and FreeBSD. Completions emulated on readiness: each op tries its syscall at once and, if it would block, again when its fd's filter fires. |
| IOCP | `sys/iocp.c` | Windows. One completion port for the process; a router thread reposts each completion to its driver's port. |
| Shared | `sys/common.c`, `sys/posix.c` | Handles, held data, the buffer pool, lent buffers and push's checks, for every backend. |
| Ops | `src/op.rt`, `src/lifecycle.rt` | An op is a future over its own bytes. The submitting worker's slab (`src/slab.rt`) keeps it under a key with a generation, which is the kernel's `user_data`. A dropped op becomes `Abandoned` and lives until its completion; a stale completion finds nothing. |
| Tasks | `src/task.rt`, `src/lifecycle.rt` | One `State` behind a lock, moved only by the proved `lifecycle::next` (`Idle`, `Scheduled`, `Running`, `Notified`, `Done`). Entering `Scheduled` is the only way into a queue. |
| Channels | `src/sync/oneshot.rt`, `src/sync/mpsc.rt`, `src/lifecycle.rt` | A oneshot's value waits in a slot keyed by a ghost id that only its two ends hold, moved by `lifecycle::join_next`; a `JoinHandle` is one's receiver. A bounded channel is one locked queue, moved by `lifecycle::chan_next` (`Open`, `Shut`, `Deserted`). |
| Workers | `src/runtime.rt`, `src/steal.rt` | One ring and one run queue per worker, plus a global injector. An idle worker reaps its ring, steals the back half of another's queue, then parks in its ring. A woken task runs again at most 4 times in a row, for fairness. |
| Thread per core | `src/lifecycle.rt` (`lane`, `row`), `src/runtime.rt` | A task roams (`spawn`) or is pinned to a worker (`spawn_local`, `spawn_on`): a pinned one waits in its worker's own deque, with no lock and no thief woken, or in its inbox when woken elsewhere. A worker is a Shard (pinned to a CPU, never steals or is stolen from) or a Pool worker, by one table; `Builder::new().shards(n).pool(m)` mixes them, and a shard's `spawn` sends work to the pool. `TcpListener::bind_shard` gives each shard its own SO_REUSEPORT listener ([docs/HYBRID.md](docs/HYBRID.md)). |
| Timers | `src/wheel.rt`, `src/time.rt` | A hierarchical timing wheel per worker, no ring op per timer. A worker with timers sleeps to 50 µs past the earliest deadline. |
| API | `src/net.rt`, `src/time.rt` | `TcpListener`, `TcpStream`, `UnixStream`, `UdpSocket`, `UnixDatagram`, `ConnectedUdp`, with owned buffers in and out; datagram metadata (`send_msg`, `recv_msg`, `DgramMeta`, `set_option`); `sleep`, `timeout`. |

Why stackless: Rattle's `asm fn` must restore `rsp` and can't call out, and its FFI forbids foreign code jumping past
Rattle frames, so zio-style stack switching isn't sound in Rattle today ([ISSUES.md](ISSUES.md), 2). Rattle's own
`async` and `Waker` are the light coroutines.

## What is proved

`bazel build //:ratio` is the proof check. The plan and each stage's detail, with the mutants each proof caught, are
in [docs/VERIFICATION.md](docs/VERIFICATION.md).

| | What |
|---|---|
| **Proved** | The task lifecycle: no lost wakeup, Done is final, one poller per queue entry. Thread per core: a pinned task is polled only on its home worker, `steal` never returns one and steals nothing on a worker whose role doesn't, and every task is queued by the one placement table. The op lifecycle: only the kernel's completion releases an op's memory, and a dropped op waits for it. A new fd nobody will take is closed: an ACCEPT's or OPENAT's fd whose future was dropped in flight (Abandoned, then reaped) or before it read its output (Completed, then dropped), and no other fd. The steal arithmetic and the slab's keys. A spawned task's output: it moves Empty → Filled → Taken, or Dropped if its handle goes first, and Taken and Dropped are final, so a `JoinHandle` gives the output at most once, never before its task filled it, and only from its own task's slot (a ghost id each, which the task and the handle share and the slot is keyed by). A worker's ring at shutdown: it drains before it closes, and is Closed (so freed) only once its slab holds no op and the driver's drain left nothing held, else Leaked. The whole crate free of undefined behaviour, every stated clause holding. What the futures give: `read` and `write` give back a buffer of the length they took and a count at most that; `write_all` gives its buffer back whole and ends a zero write with an error, and so do a `File`'s `read_at`, `write_at` and `write_all_at`; `File::open` refuses an empty path, one of 4096 bytes or more and one with a NUL before the driver sees it, and `len` is at most `i64::MAX`; a datagram's sender and local address are valid, and `recv_msg` and `send_msg` give back their buffer whole with a count at most its length; `timeout` gives only its own future's output. Leases: their lengths, and that the kernel never holds a lease the program can touch. Channels: a oneshot moves through the same table as a task's output, plus Unsent when its sender goes first, so its receiver gets a value at most once and only its own sender's; a bounded channel moves Open → Shut → Deserted through its own table and never reopens, a send is taken only while it is open and has room, its queue stays within its capacity, a send appends and a receive takes the front (so FIFO, and per sender), a receive ends with `None` only once it is shut and empty, and the receiver's drop hands every queued message out to be dropped. |
| **Proved never to panic** | Task, op and output transitions (whoever acts holds a ghost turn that shows the state), the slab, the queues, the thread local, `submit`, `cancel`, `schedule` and so a task's `wake_by_ref`, `lease` and a `Lease`'s drop, the file path's encoding and `OpenOptions`, the timer wheel's `arm` and `disarm`, and the driver wrappers. `run` gets the root's output by construction. |
| **Assumed** | The C driver's imports are safe at any arguments on any thread and touch only what they're given, during the call; C code can't raise a Rattle panic; a lent buffer's bytes are valid while its `Lease` is borrowed, and giving one back spends its id. `sys/driver.h` is written to make these true, `driver_test.c` checks them under ASan, UBSan and TSan, and `driver_fuzz.c` at random. Frama-C/WP proves part of the driver: handle and lease-id checks and the held and lent tables in `sys/common.c` ([docs/DRIVER_PROOFS.md](docs/DRIVER_PROOFS.md)); the rest is under way. |
| **Blocked on Rattle** | That the worker loop and the ops' polls never panic: a `Waker`'s wake, clone and drop carry no contract a caller can see ([ISSUES.md](ISSUES.md), 13). That a `JoinHandle`'s output *is* the value its task finished with: inside the slot it is (`fill` keeps it, `claim` gives what the slot held), but ghost state holds only numbers, so the handle's clause can't name a value its task makes later (14). A channel's futures: what they hand over is stated of the locked channel, not of the `Send` and `Recv` futures, and how many `Sender`s live is counted, not proved (18). Liveness, such as "a wake leads to a poll", can't be stated yet. |

The Rattle problems met along the way, with repros and workarounds, are in [ISSUES.md](ISSUES.md). One problem was
the kernel's, reported as [axboe/liburing#1704](https://github.com/axboe/liburing/issues/1704).

## Performance

One session, 1 worker, 16 KB reads, MB/s, median of 5 interleaved rounds ([bench/README.md](bench/README.md)):

| point | ratio | ratio, lease | epoll | tokio | monoio |
|---|---:|---:|---:|---:|---:|
| 64 × 16 KB | 3486 | 3635 | 5068 | **5222** | 3639 |
| 512 × 200 KB | 2328 | 2448 | **4842** | 4266 | 2238 |

**Read it with fairness.** At 512 connections × 200 KB, epoll and tokio lead partly by starving connections: in the
same window one connection gets 40.8× (epoll) and 53.3× (tokio) the bytes of another. ratio, monoio and the driver's
own C echo stay within 1.10×. An epoll capped like ratio, 4 reads per turn and spread 1.06, is the fair floor, and
ratio's gap to it splits in two:

- **io_uring against epoll at equal fairness: 4–5% more CPU per MB** (`driver_echo le8` against `epoll-r4`).
- **The runtime's per-op work: about 0.045 ms per MB**, all of it chosen: the driver's copies, a lock per op and task
  transition, the run queue's lock, a waker per run. Each is an entry in
  **[THROUGHPUT_NERFS.md](THROUGHPUT_NERFS.md)** with what it protects, what it costs and how to reverse it.

At 28 workers ratio moves 82–85% of epoll's bytes. Leases save 27–39% of one worker's user cycles per MB. Multishot
receive over a provided-buffer ring was built in the driver and measured, and not landed: where it was fair it cost
19–49% more CPU per MB, and where it was cheaper it starved connections ([bench/PROFILE.md](bench/PROFILE.md)). On the
driver's epoll backend ratio costs what it does on io_uring, within 1% CPU per MB at 1 worker, and both stay 20–30%
above a fair plain epoll loop ([bench/README.md](bench/README.md), "The driver's epoll backend").

## Build and run

You need Linux 6.10 or later for io_uring (for `IORING_ACCEPT_DONTWAIT`; tested on 7.3; an older kernel runs on epoll), a C compiler,
[Bazelisk](https://github.com/bazelbuild/bazelisk) as `bazel`, and the Rattle compiler built from source:

```sh
git clone https://github.com/anthropics/rattle ~/src/rattle
(cd ~/src/rattle/rattle && ./bootstrap.sh)      # about 70 minutes on 28 cores
git clone https://github.com/xuckless/ratio && cd ratio
ln -s ~/src/rattle/rattle .rattle               # MODULE.bazel finds Rattle here
```

```sh
bazel build //:ratio                  # the proof check
bazel run //:ratio.dev                # the proof loop: prints open goals, or "passes its trial"
bazel test //:driver_test             # the C driver, alone
bazel test //:ratio_test              # the runtime
bazel run //examples/echo -- 7007     # then: nc 127.0.0.1 7007; add `lease` for zero copy
bazel run //examples/udp_echo -- 7007 # then: nc -u 127.0.0.1 7007; GRO, GSO, ECN, local addresses
bazel run //examples/dgram_echo -- 7007 # the same in C on the driver
bazel run //examples/pipeline -- 1000 4 # producers, a squaring stage and a sum, joined by channels
```

The Rattle runtime targets x86-64 Linux only (`#![targets("x86_64-linux")]`), since that is Rattle's only target
([ISSUES.md](ISSUES.md), 5). The C driver runs on Linux, macOS, FreeBSD and Windows.

### The driver alone

`sys/` builds with no Rattle and no Bazel (GNU make and a C11 compiler; mingw-w64 on Windows):

```sh
make -C sys                     # sys/build/libratio_driver.a and libratio_driver.so
make -C sys test                # driver_test: the contract, on this OS's backend
make -C sys fuzz FUZZ_TIME=60   # libFuzzer, ASan and UBSan; needs clang
```

With Bazel: `bazel build //sys:ratio_driver //sys:ratio_driver_shared`, and `//sys:driver` to link it into a C
target. `RATIO_DRIVER_VERSION_MAJOR`/`MINOR` and `ratio_driver_version()` let a binding check what it loaded. CI runs
the contract tests and the fuzzer on Linux, macOS, FreeBSD and Windows.

### From ordinary Rust

Rattle reads a `.rs` file as ordinary Rust (its Rust dialect: checked arithmetic, panics abort, no contracts) and
proves it memory safe. `bench/echo_load_rs`, a std-only echo load client, builds unchanged with
`rustc -O --edition 2024 src/main.rs` and with Rattle, where `:echo_load_rs_proved` proves it; the three builds load
the echo server within noise of each other. `examples/rust_echo` is `examples/echo` with a `.rs` root: the one line
dropped was `#[unconfined]`, which a `.rs` root implies ([ISSUES.md](ISSUES.md), 15). Numbers in
[bench/README.md](bench/README.md#rust-dialect-one-source-two-compilers).

```sh
bazel test //examples/rust_echo:rust_echo_test   # rust_echo served, echo_load_rs_proved loading it
```

## Docs

- **[THROUGHPUT_NERFS.md](THROUGHPUT_NERFS.md):** every deliberate cost: what it buys, what it costs, how to reverse it
- **[docs/JOURNEY.md](docs/JOURNEY.md):** what happened, in order, mistakes included
- [docs/VERIFICATION.md](docs/VERIFICATION.md): the proof plan, stage by stage
- [docs/DRIVER_PROOFS.md](docs/DRIVER_PROOFS.md): what Frama-C proves of the C driver, and how each proof was checked
- [sys/CONTRACT.md](sys/CONTRACT.md): the driver's specification, for bindings and new backends
- [bench/README.md](bench/README.md) and [bench/PROFILE.md](bench/PROFILE.md): the benchmarks, and where the CPU goes
- [ISSUES.md](ISSUES.md): Rattle and kernel problems met, with workarounds
- [docs/README.md](docs/README.md): the full map, with the surveys of C I/O libraries and recent algorithms

## Status

Experimental, no releases. All tests pass at 1, 2 and 8 workers, and pinned tasks, roles and shard listeners in five shapes from one shard to two shards beside two pool workers. The echo server returned 500 concurrent clients'
200 KB each, byte for byte, across 28 workers, and the UDP echo answered 200 clients × 200 datagrams of 0 to 8000
bytes, each checked against its sender. Every `JoinHandle` gives its own task's output, with 1009 handles awaited in shuffled order from tasks on other workers, stolen tasks and handles dropped before and after their task ends, on io_uring and epoll. Channels: up to 32 senders on other workers, 8 × 20000 messages through a capacity of 16, each sender's in order and each once; back-pressure at the capacity; every way a channel ends (closed with messages queued or a send waiting, senders dropped, the receiver dropped), with no message outliving it; and `examples/pipeline`, on io_uring and epoll. Files: 4 MiB written in 64 KiB chunks and read back, 64 tasks reading one file at their own offsets, every open that fails, and a dropped `File` closed on a worker or off one; `examples/files` copies and compares files of 0 bytes to 5 MB. The datagram metadata of driver 2.3 (GSO, GRO, ECN, local addresses) has a
Rattle API with proved length and address clauses, tested on io_uring and epoll. When `run`'s root future is done, each worker cancels its ops in flight and reaps them, so their memory and the
driver's comes back before its ring closes (`ratio_driver_drain` last); only a kernel that hasn't completed them
within a second leaves the ring Leaked, which keeps that memory rather than free it under the kernel. A lease dropped
on any thread while its driver is open goes straight back to it. One that user code still holds after its driver
closes stays valid and leaks, as close leaves LENT buffers.

Copyright 2026 xuckless. Code under Apache-2.0: [LICENSE](LICENSE), [NOTICE](NOTICE).
