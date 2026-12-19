# Echo benchmark: ratio against a plain epoll server

ratio's `examples/echo` against `epoll_echo.c`, a C server with one SO_REUSEPORT listener and one level-triggered epoll loop per thread. Both read at most 4096 bytes per connection and write them all back before reading again, and neither sets `TCP_NODELAY`.

**Short version: ratio is slower almost everywhere that the server is the bottleneck.** With one worker it moves 38–56% of epoll's bytes per second at 16 KB and 200 KB messages, at the same CPU. With 28 workers it moves 8–30% of epoll's bytes while burning about 3× the CPU (21–23 cores against 7), and it scales *down*: 64 connections at 16 KB get 2149 MB/s from one ratio worker and 863 MB/s from 28. It ties epoll at 64-byte messages, where neither server is the bottleneck, and it is ahead in two single-connection cases (below). Latency follows throughput: with 64 or 512 connections at 16 KB and up, ratio's p50 is 2.3–13× epoll's.

## Machine

| | |
|---|---|
| CPU | Intel Core i7-14700F: 20 cores (8 P with hyper-threading, 12 E), 28 threads, governor `performance` |
| Memory | 32 GB |
| Kernel | `7.3.9-200.fc44.x86_64` (Fedora 44) |
| Compiler | gcc 16.2.1, `-O2`; ratio's echo built with `bazel build -c opt` at f51bc08 |
| Network | loopback, 127.0.0.1 |

## Method

- `echo_load.c` is the client: C, epoll, 8 threads, `TCP_NODELAY`, every echoed byte checked against what was sent. Each run warms up for 0.5 s and then measures 2 s.
  - **throughput**: each connection pipelines messages of the given size, one `write` each, with up to 16 unechoed. MB/s counts echoed bytes.
  - **latency**: each connection sends one message, waits for all of it to come back, and records the round trip. p50 and p99 are over all round trips in the window. The client sets `TCP_QUICKACK` after each read here (see Notes).
- Sweep: 1, 64 and 512 connections × 64 B, 16 KB (16384) and 200 KB (204800) messages, both workloads, both servers, 1 and 28 workers. Each point runs 5 times, alternating servers; the tables give medians. Every run is in `results.csv`.
- Placement: with 1 worker the server is pinned to CPU 2 (a P-core thread) and the client to CPUs 16–27 (the E-cores). With 28 workers neither is pinned, so server and client share all 28 threads.
- "server cores" is the server's user+system CPU time (from `/proc/PID/stat`) over the client's 2.5 s run, so a saturated single worker shows about 0.85, not 1.0 (the client's connect and exit are in the denominator). "client cores" is the client's own CPU time over the same span; it has 8 threads.

## Results

Each cell is ratio / epoll, medians of 5. Latency is in µs.

### 1 worker

| conns | size | throughput MB/s ratio / epoll | ratio/epoll | server cores ratio / epoll | client cores ratio / epoll | latency p50 µs ratio / epoll | p99 µs ratio / epoll |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 | 7 / 7 | 1.01 | 0.40 / 0.22 | 0.30 / 0.30 | 17 / 17 | 20 / 19 |
| 1 | 16384 | 1520 / 1317 | 1.15 | 0.89 / 0.38 | 0.43 / 0.46 | 29 / 28 | 45 / 33 |
| 1 | 204800 | 1533 / 3248 | 0.47 | 0.89 / 0.62 | 0.45 / 0.76 | 176 / 81 | 295 / 108 |
| 64 | 64 | 97 / 95 | 1.02 | 0.58 / 0.57 | 3.62 / 3.53 | 212 / 185 | 250 / 394 |
| 64 | 16384 | 2149 / 3872 | 0.56 | 0.82 / 0.81 | 0.83 / 1.44 | 989 / 387 | 1110 / 808 |
| 64 | 204800 | 1872 / 3725 | 0.50 | 0.81 / 0.83 | 0.77 / 0.99 | 13478 / 3384 | 14427 / 6741 |
| 512 | 64 | 97 / 99 | 0.98 | 0.54 / 0.53 | 3.51 / 3.66 | 2202 / 2025 | 2328 / 2139 |
| 512 | 16384 | 1476 / 3310 | 0.45 | 0.85 / 0.82 | 0.86 / 1.32 | 9055 / 3659 | 9883 / 3957 |
| 512 | 204800 | 1383 / 3625 | 0.38 | 0.83 / 0.83 | 1.00 / 1.22 | 139492 / 35374 | 161240 / 44765 |

### 28 workers

| conns | size | throughput MB/s ratio / epoll | ratio/epoll | server cores ratio / epoll | client cores ratio / epoll | latency p50 µs ratio / epoll | p99 µs ratio / epoll |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 | 20 / 14 | 1.43 | 1.05 / 0.44 | 0.47 / 0.27 | 12 / 10 | 19 / 21 |
| 1 | 16384 | 875 / 3167 | 0.28 | 1.10 / 0.79 | 0.18 / 0.59 | 31 / 16 | 78 / 33 |
| 1 | 204800 | 849 / 3287 | 0.26 | 1.09 / 0.74 | 0.18 / 0.59 | 319 / 66 | 613 / 124 |
| 64 | 64 | 81 / 84 | 0.97 | 15.49 / 4.16 | 3.62 / 3.29 | 260 / 106 | 1793 / 252 |
| 64 | 16384 | 863 / 9234 | 0.09 | 22.44 / 7.23 | 0.48 / 5.24 | 1221 / 164 | 3558 / 552 |
| 64 | 204800 | 849 / 10385 | 0.08 | 22.62 / 6.98 | 0.52 / 6.94 | 15913 / 1201 | 21499 / 2741 |
| 512 | 64 | 90 / 90 | 1.00 | 16.51 / 4.29 | 3.78 / 3.36 | 702 / 632 | 9935 / 1258 |
| 512 | 16384 | 2831 / 9483 | 0.30 | 21.36 / 7.32 | 1.94 / 5.68 | 3003 / 1332 | 16384 / 2694 |
| 512 | 204800 | 2786 / 10866 | 0.26 | 20.88 / 6.86 | 2.14 / 6.98 | 43665 / 10897 | 70063 / 13865 |

## Reading it

- **Where ratio ties.** 64-byte throughput, at every connection count and both worker counts. Neither server is saturated here (one worker uses about 0.55 of a core, the client about 3.6 of its 8 threads): the cost is in the kernel's per-packet loopback path, which runs mostly in the sender's system calls. This row measures the client and the kernel, not the servers.
- **Where ratio is ahead.** One connection, 1 worker, 16 KB: 1520 against 1317 MB/s, but ratio uses 0.89 of a core to epoll's 0.38. One connection, 28 workers, 64 B: 20 against 14 MB/s, again with ratio using more than twice the CPU. These are single-connection ping-pong cases where the server mostly waits on the client, and ratio's extra CPU doesn't hurt it; they don't show ratio being cheaper.
- **Where ratio is behind, 1 worker.** At 16 KB and 200 KB with 64 or 512 connections both servers saturate their one core, and ratio moves 38–56% of epoll's bytes. So ratio spends about twice epoll's CPU per byte echoed. This is not profiled (`perf` can't open events on this machine, `perf_event_paranoid` is 2), but per 4096-byte chunk ratio does several things epoll doesn't: the driver `malloc`s and `memcpy`s each send's bytes into its own buffer and copies each receive's bytes back out (`sys/uring.c`, `push` and `take`); `write_all` drains the sent prefix out of the `Vec` and the example resizes it back; and each read or write is a task wake-up through the run queue and its locks rather than a direct call.
- **Where ratio is far behind, 28 workers.** See the next section.
- **Latency.** Single connection: ratio's p50 is close to epoll's at 64 B and 16 KB (17 against 17 µs, 29 against 28 µs on 1 worker) but twice it at 200 KB (176 against 81 µs). With many connections, latency is queueing behind the slower server, and tracks throughput.
- **Caveat at 28 workers.** Server and client share the 28 hardware threads, and epoll's client uses up to 7 cores, so epoll's numbers there may be partly client-bound. That only understates the gap.

## Performance bug: idle workers spin and steal on every wake-up

With 28 workers ratio gets *slower* than with one, and burns most of the machine doing it:

| 64 connections, 16 KB throughput | MB/s | server cores |
|---|---:|---:|
| ratio, 1 worker | 2149 | 0.82 |
| ratio, 28 workers | 863 | 22.4 |
| epoll, 28 threads | 9234 | 7.2 |

A single connection also loses: 1520 MB/s on 1 worker, 875 on 28, with ratio using 1.1 cores for one connection.

In a separate run of the same point (both unpinned, 28 workers), sampling `/proc/PID/task/*/stat` over 2 s: ratio's threads used 44.9 s of user time and 3.5 s of system time (about 24 cores, 93% in user space); epoll's used 1.2 s user and 13.3 s system (7.3 cores, 92% in the kernel). So ratio's extra cores are spent in its own code, not in system calls.

The likely cause, from `src/runtime.rt` (not changed here):

1. `Shared::schedule` calls `wake_one` on **every** schedule, including a task woken by its own worker's I/O completion and pushed on that worker's own queue, which the worker is about to run itself. So every completion notifies a parked worker through its eventfd.
2. The woken worker's `steal` takes the back half of the first non-empty queue, and `steal::kept(1)` is 0, so a queue holding one task loses it. The connection's task moves to the thief, its next op is submitted on the thief's ring, and the next completion repeats this. Connections hop between workers on nearly every read and write, each hop an eventfd write, a wake-up and cross-core cache traffic.
3. `park` only waits when `has_work` is false, and `has_work` is true while *any* worker's queue is non-empty. Under load some queue nearly always is, so parked workers loop through `next_task`, `steal` and `has_work` instead of sleeping, taking every worker's queue lock and the global `injector` and `parked` locks each time. That is the user-time spin.

Obvious remedies to try: don't wake another worker when the task was queued on the current worker's own queue and that worker is running; or steal only from queues longer than one; and let `park` wait when the only work it sees is in other workers' queues that it failed to steal from.

## Notes

- **Nagle and delayed ACK.** Without `TCP_QUICKACK` on the client, the latency workload at 16 KB takes about 41 ms per round trip on *both* servers (p50 41.0 ms on each, 64 connections, 1 worker): the server writes back in 4096-byte pieces without `TCP_NODELAY`, Nagle holds the second piece until the first is ACKed, and the client delays that ACK by 40 ms. That measures the timer, not the servers, so the latency runs set `ECHO_QUICKACK=1`. The throughput runs don't (more ACKs cost CPU on both sides). A quick check with quick ACKs in the throughput workload too dropped ratio from 1967 to 867 MB/s and epoll only from 3596 to 3560 MB/s (64 connections, 16 KB, 1 worker), so ratio is far more sensitive to extra packets, which fits a per-wake-up cost; that was one run each, not part of the tables.
- `epoll_echo` ignores `SIGPIPE`: a client that exits mid-echo would otherwise kill it. ratio sends with `MSG_NOSIGNAL`.
- ratio's echo takes its worker count from `std::thread::available_parallelism`, which follows the CPU affinity, so `taskset -c 2` gives it 1 worker.

## Reproduce

From the repository root, with nothing else heavy running:

```sh
bazel build -c opt //examples/echo
cp bazel-bin/examples/echo/echo /tmp/ratio_echo        # a stable copy; later builds replace bazel-bin
cc -O2 -pthread -o /tmp/epoll_echo bench/epoll_echo.c
cc -O2 -pthread -o /tmp/echo_load bench/echo_load.c
python3 bench/run.py /tmp/ratio_echo /tmp/epoll_echo /tmp/echo_load 5 > results.md
```

`run.py` starts both servers (ports 7150–7153), runs the sweep (about 25 minutes), kills the servers by PID, and prints every run as CSV followed by the tables above. Its CPU placement assumes CPUs 16–27 exist; edit `PLACEMENT` for another machine. One point by hand:

```sh
taskset -c 2 /tmp/epoll_echo 7100 1 &
ECHO_QUICKACK=1 taskset -c 16-27 /tmp/echo_load latency 7100 64 16384 8 2
# prints: mode conns size MB/s msgs/s p50_us p99_us client_cpu_s
kill %1
```
