# ratio docs

Start with the [README](../README.md). This page maps the rest: what each document covers and when to read it. The
facts live in one place each; the others link to them.

## Read first

| Doc | Covers |
|---|---|
| [THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md) | Every speed given up on purpose: one table of what each buys, what it costs and how to reverse it, then the details and the account of one worker's CPU |
| [JOURNEY.md](JOURNEY.md) | What happened, in order: the driver, the proofs, the scheduler, three OSes, leases, fairness, timers, Rust, and the claims that were corrected |
| [VERIFICATION.md](VERIFICATION.md) | The proof plan by stage: what is proved, on which axioms, which mutants each proof caught, and what waits on Rattle |

## The driver

ratio's C driver is [libratev](https://github.com/xuckless/libratev), its own repository; these docs live there.

| Doc | Covers |
|---|---|
| libratev's [CONTRACT.md](https://github.com/xuckless/libratev/blob/main/docs/CONTRACT.md) | The specification every backend meets and every binding relies on: threads, buffer ownership, lent buffers, opcodes, datagram metadata (GSO, GRO, ECN, local addresses), errors, completion, cancel, close, and how epoll, kqueue and IOCP emulate io_uring |
| libratev's [DRIVER_PROOFS.md](https://github.com/xuckless/libratev/blob/main/docs/DRIVER_PROOFS.md) | What Frama-C/WP proves of `common.c`, what it assumes, the vacuity and mutant checks behind each claim, and what is left; and the lock-free code (return stack, notify, io_uring's ring indices, IOCP's router epoch) model-checked with GenMC |
| libratev's [IO_URING.md](https://github.com/xuckless/libratev/blob/main/docs/IO_URING.md) | Every io_uring feature up to Linux 7.3, each used, measured and rejected, not tried or not applicable, with the numbers; and where ratio's HTTP time goes against tokio and monoio |
| libratev's [C_DRIVERS.md](https://github.com/xuckless/libratev/blob/main/docs/C_DRIVERS.md) | A survey of liburing, libuv, libxev, libevent, Seastar, nginx and others, against ratio's driver, and what it could borrow |

## Performance

| Doc | Covers |
|---|---|
| [bench/README.md](../bench/README.md) | Echo benchmarks against epoll, tokio and monoio, with per-connection fairness; leases; the Rust dialect; QUIC-sized datagrams (single, batched, GSO/GRO); every experiment, kept or not, and how to reproduce it |
| [bench/PROFILE.md](../bench/PROFILE.md) | Where the CPU goes, newest first: multishot receive, the fair gap split, the kernel's share and softirq time, the user-cycle profiles |
| [ALGORITHMS.md](ALGORITHMS.md) | Recent work that could speed ratio up (2022–2026), ranked, each with its status |

## Rattle

| Doc | Covers |
|---|---|
| [ISSUES.md](../ISSUES.md) | Rattle limits and surprises met while building ratio, with repros and workarounds; the kernel bug and proof tool issues point to libratev |

## Names used across the docs

- **Spread:** the most bytes one connection got echoed in a window over the fewest. 1.00 is even; inf means a
  connection got nothing.
- **The fair floor:** `epoll_echo` capped at 4 reads per readiness event (`epoll-r4`), the cheapest server measured
  that is as fair as ratio.
- **Nerf #n:** an entry in [THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md).
- **Stage n:** a stage of [VERIFICATION.md](VERIFICATION.md).
- **`driver_echo` modes:** a one-thread C echo straight on the driver (libratev's `bench/driver_echo.c`): `c` copies, `l` lends,
  `z` sends zero-copy, `e` serves depth-first and `eN` caps a connection at N completions in a row, `m` is multishot;
  without `e`, each batch is served oldest first (FIFO).
