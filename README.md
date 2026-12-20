# ratio

An async I/O runtime for [Rattle](https://github.com/anthropics/rattle): io_uring underneath, stackless tasks on work-stealing workers above. In the spirit of tokio and zio, and being proved in stages.

Rattle is Anthropic's research-preview, dependently typed systems language. ratio is an independent experiment in it, not an Anthropic project.

```rattle
ratio::run(workers, async {
    let listener = TcpListener::bind(&SocketAddr::V4([127, 0, 0, 1], 7007))?;
    loop {
        let stream = listener.accept().await?;
        drop(ratio::spawn(echo(stream)));
    }
});
```

## Design

| Layer | File | What it does |
|---|---|---|
| Driver ABI | `sys/driver.h` | Completion-based: `push` an op with its input bytes, `wait`, `reap` completions, `take` an op's output, `notify` from any thread. The driver owns all memory the kernel touches, drivers are integer handles, and every call is safe at any arguments on any thread, so Rattle can take these functions as true axioms. The only seam a new OS backend touches, specified in [sys/CONTRACT.md](sys/CONTRACT.md). |
| io_uring | `sys/uring.c` | The ABI on raw syscalls (no liburing). Opcodes map by table. An eventfd read in the ring lets other threads wake a parked worker. |
| kqueue | `sys/kqueue.c` | The ABI on macOS and FreeBSD, completions emulated on readiness: each op tries its syscall at once and, if it would block, again when its fd's filter fires. Timers are `EVFILT_TIMER`, wakes `EVFILT_USER`. Handles, held data and push's checks are every backend's, in `sys/common.c`. |
| Ops | `src/op.rt`, `src/lifecycle.rt` | An op is a future over its own bytes: input copied to the driver at submit, or room for output copied back after. The submitting worker's slab (`src/slab.rt`) keeps it alive under a key with a generation, and that key is the kernel's `user_data`. So dropping the future mid-flight marks it `Abandoned` and the memory lives until the completion arrives, and a stale completion finds nothing. A cancel goes to the ring that submitted it. |
| Tasks | `src/task.rt`, `src/lifecycle.rt` | A task's lifecycle is one `State` behind a lock, moved only by the proved `lifecycle::next` (`Idle`, `Scheduled`, `Running`, `Notified`, `Done`). Entering `SCHEDULED` is the only way into a queue, so a task is polled by one thread at a time. |
| Workers | `src/runtime.rt` | One ring and one run queue per worker, plus a global injector. An idle worker reaps its ring, steals the back half of another's queue (never its last task), then parks in its ring's wait. Only stealable work wakes a parked worker, and one searches at a time. Every 61 polls a worker reaps I/O and checks the injector first, for fairness. |
| API | `src/net.rt`, `src/time.rt` | `Listener` and `Stream` (TCP and Unix: `TcpListener`, `UnixStream`, ...) with owned buffers (`read`, `write`, `write_all`); `Datagram` (`UdpSocket`, `UnixDatagram`: `send_to`, `recv_from`, `connect`, which gives a `ConnectedDatagram` (`ConnectedUdp`) with `send` and `recv` only); all over IPv4, IPv6 or a Unix path as a `SocketAddr`, which the driver converts to the OS's own. `sleep`, `timeout`, on a timing wheel per worker (`src/wheel.rt`): no ring op per timer; a worker sleeps to 50 µs past the earliest deadline. |

Why stackless: Rattle's `asm fn` must restore `rsp` and can't call out, and its FFI forbids foreign code jumping past Rattle frames. So zio-style stack switching isn't sound in Rattle today. Rattle's own `async` and `Waker` are the light coroutines.

## Building

You need Linux 6.10 or later (for `IORING_ACCEPT_DONTWAIT`; tested on 7.3), a C compiler, [Bazelisk](https://github.com/bazelbuild/bazelisk) as `bazel`, and the Rattle compiler built from source:

```sh
git clone https://github.com/anthropics/rattle ~/src/rattle
(cd ~/src/rattle/rattle && ./bootstrap.sh)      # about 70 minutes on 28 cores
git clone https://github.com/xuckless/ratio && cd ratio
ln -s ~/src/rattle/rattle .rattle               # MODULE.bazel finds Rattle here
```

Then:

```sh
bazel test //:driver_test             # the C driver, alone
bazel test //:ratio_test              # the runtime
bazel run //examples/echo -- 7007     # then: nc 127.0.0.1 7007
bazel run //examples/udp_echo -- 7007 # then: nc -u 127.0.0.1 7007
```

### From ordinary Rust

Rattle reads a `.rs` file as ordinary Rust (its Rust dialect: checked arithmetic, panics abort, no contracts) and proves it memory safe. Two targets use that:

- `examples/rust_echo` is `examples/echo` with a `.rs` root, over ratio's API as it stands. The only change was dropping `#[unconfined]`, which a `.rs` file can't write and a `.rs` root implies. Unproved, like `examples/echo` (ISSUES.md, 16).
- `bench/echo_load_rs` is a std-only echo load client (two threads per connection, every byte checked). The same `src/main.rs` builds with `rustc -O --edition 2024 src/main.rs` and with Rattle, where `:echo_load_rs_proved` proves it.

```sh
bazel test //examples/rust_echo:rust_echo_test   # rust_echo served, echo_load_rs_proved loading it
```

On one session (2026-12-20, load average 1–3, server on CPU 2, clients on P-cores 4–15, 64 connections × 16 KB, 2 s windows, 5 interleaved rounds, median [min–max]): `echo` 3248 [3222–3327] MB/s and `rust_echo` 3291 [3258–3339] under `echo_load.c`, within noise. The client from rustc, Rattle unproved and Rattle proved drove `echo` at 2811 [2760–2837], 2837 [2757–2850] and 2798 [2770–2817] MB/s with the same client CPU (2.14–2.16 s), and within noise again with the client alone on CPU 2 and the server on 12 workers (4490, 4450, 4504). The client's sizes: rustc 4.6 MB (427 KB stripped, dynamic), Rattle 345 KB unproved and 366 KB proved (static-pie). `rust_echo` is 675 KB against `echo`'s 625 KB.

## The driver as a standalone library

`sys/` is also `libratio_driver`, a C library with no Rattle in it, for async runtimes in any language: a completion-based API (`push`, `wait`, `reap`, `take`, `notify`) where the driver owns every byte the kernel touches, so a binding never has to keep a buffer alive under the kernel.

- [sys/CONTRACT.md](sys/CONTRACT.md) is its specification: preconditions, thread rules, buffer ownership, handles, reserved users, opcodes and their data, every errno, completion, cancel and close, and what kqueue and IOCP backends must emulate.
- `sys/driver.h` is the API; `RATIO_DRIVER_VERSION_MAJOR`/`MINOR` and `ratio_driver_version()` let a binding check the library it loads.
- Sockets: TCP and UDP over IPv4 and IPv6, Unix streams and Unix datagrams, through one portable `struct ratio_addr` (family, port, IP bytes or a path): no OS `sockaddr` reaches a binding. Datagrams keep their boundaries, and RECVFROM reports truncation (`take_msg`). Windows has no Unix datagrams (-EAFNOSUPPORT).
- The backend is chosen by OS: `uring.c` on Linux (6.10+), `kqueue.c` on macOS and FreeBSD, `iocp.c` on Windows (mingw-w64: MSYS2's clang or gcc).
- `sys/driver_test.c` tests the contract, with io_uring's own choices in a marked section, and `sys/driver_fuzz.c` fuzzes it; both run unchanged on every backend. CI runs them on Linux, macOS, FreeBSD and Windows (`.github/workflows/driver.yml`).

Build it without Bazel (GNU make and a C11 compiler):

```sh
make -C sys                  # sys/build/libratio_driver.a and libratio_driver.so
make -C sys test             # driver_test
make -C sys fuzz FUZZ_TIME=60   # libFuzzer, ASan and UBSan; needs clang
```

or with Bazel: `bazel build //sys:ratio_driver //sys:ratio_driver_shared` (in `bazel-bin/sys/`), and `//sys:driver` to link it into a Bazel C target.

## Status

- Works: all tests pass at 1, 2 and 8 workers, and the echo server returned 500 concurrent clients' 200 KB each, byte for byte, across 28 workers. The UDP echo server answered 200 clients × 200 datagrams of 0 to 8000 bytes, each echo checked byte for byte with its sender.
- Proved, except for panics. `bazel build //:ratio` proves the task lifecycle (no lost wakeups, Done is final, one poller per queue entry), the op lifecycle (only the kernel's completion releases an op's memory; a dropped op waits for it), the steal arithmetic (in range, never self, no overflow), and slab keys. Every module is now proved, `runtime` and `task` included, over the C driver's contracts, which `driver_test.c` checks: memory safety, no undefined behaviour, and every stated clause. Task and op transitions are proved never to panic: whoever acts on a task or an op holds a ghost turn that shows its state. The runtime around them refuses an op off a worker or on a busy worker instead of panicking, its slab, its queue functions and the driver's `push`, `wait`, `reap`, `take` and `notify` and `wake_one` (on axioms that C can't panic) are proved never to panic, and so are the thread local's accessors, `submit`, `cancel`, `schedule` (so a task's `wake_by_ref`), `lease`, `release` (so a `Lease`'s drop), `arm` and `disarm`; `run` gets the root's output by construction. What else may panic is the worker loop and the ops' polls, which wake, clone and drop `Waker`s (stage 4 of [the plan](docs/VERIFICATION.md)). The futures state what they give: an op's output has as many bytes as it was made with, so `read` and `write` give back a buffer of the length they took with an `Ok` count at most that, as do `send`, `send_to`, `recv` and `recv_from`, whose sender is a valid address (a Unix path at most 108 bytes, whatever the driver wrote), `write_all` gives its buffer back whole, `Ok` or not, and ends a zero write with an error (`net::unsent`), and `timeout` gives `Some` only of an output its own future reached, dropping that future when it is dropped. A `JoinHandle` promises nothing yet (ISSUES.md 14). What is left waits on Rattle: a `Waker`'s wake, clone and drop carry no contract a caller can see (stage 5, ISSUES.md 13).
- Performance: slower than a plain C epoll echo server. One worker moves 38–56% of its bytes per second at 16 KB and 200 KB messages; 28 workers move 40–56% while using about 2.6× the CPU, and now beat one worker (64 connections at 16 KB: 4996 against 2156 MB/s). See [bench/README.md](bench/README.md).
- Deliberate costs: every speed given up for safety, correctness or proofs, with the one change that takes each back, is in [docs/THROUGHPUT_NERFS.md](docs/THROUGHPUT_NERFS.md).
- Platforms: the C driver runs on Linux (io_uring), macOS and FreeBSD (kqueue), and Windows (IOCP). The Rattle runtime above it targets Linux only (`#![targets("x86_64-linux")]`).
- When `run` returns, each worker's state is freed, but the driver's buffers for ops still in flight leak rather than be freed under the kernel. The ring's close cancels them.

The verification plan is in [docs/VERIFICATION.md](docs/VERIFICATION.md), and Rattle problems met along the way are in [ISSUES.md](ISSUES.md).

## License

Apache-2.0, copyright 2026 xuckless. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
