# Where ratio's echo spends its CPU (1 worker, 64 conns × 16 KB)

## HTTP per request at thread per core, against tokio, monoio and glommio (2026-12-20)

In libratev's [IO_URING.md](https://github.com/xuckless/libratev/blob/main/docs/IO_URING.md), "Where the time goes first": `decompose.py http256` (now taking HTTP and a CPU set), user, system and softirq µs per request, syscalls per request (`syscount.c` now counts `epoll_wait` and `writev` too) and a user-cycle profile by group. Short version: at a4ac5ba ratio-tpc made 2.06 `io_uring_enter` calls per request against monoio's 0.19, one per task run that submitted, and that was most of its system-time excess; `lifecycle::submit_next` took it to under 0.1 and the request's CPU down 14–16%.

## Multishot recv with a provided buffer ring: tried, not landed (2026-12-20)

**The question.** Does io_uring's multishot RECV (`IORING_RECV_MULTISHOT` from a buffer ring registered with `IORING_REGISTER_PBUF_RING`) close the driver's gap to `epoll-r4` at equal fairness? It saves the RECV SQE after every send.

**What was built** (local branch `multishot2`, not on main): ABI 2.3, `RATIO_RECV_MULTI` and `ratio_buf_ring(d, count, size)`. Each completion's buffer lands on its op's list in the held slot and is taken in order: `take` copies it out and gives it back to the ring, `take_buf` lends it out under a new generation-checked id, and `ratev_buf_free` returns it to the ring. `RATIO_DONE_MORE` (`IORING_CQE_F_MORE`) marks every completion but the last; a ring run dry ends the op with -ENOBUFS; CLOSE's fd cancel ends it with -ECANCELED. kqueue and IOCP give -EOPNOTSUPP. `driver_echo` mode `m`: one RECV_MULTI per connection, each buffer sent straight from the ring with `push_buf`, one send at a time per connection, then freed back; re-armed after -ENOBUFS once buffers return. `lm` serves completions FIFO, `le8m` depth-first with `le8`'s cap.

**Numbers.** `bench/decompose.py`, 38 s warm-up, 5 interleaved rounds, server on CPU 2 (a P-core), 1 worker. `task-clock` ms/MB, median [min–max], and spread. Ring: 4096 × 16 KB at 64 connections, 16384 × 16 KB at 512. Load average 8–13.

| server | 64 × 16 KB ms/MB | sys | spread | SQEs/MB | 512 × 200 KB ms/MB | sys | spread |
|---|---:|---:|---:|---:|---:|---:|---:|
| epoll-r4 | 0.234 [0.223–0.240] | 0.160 | 1.06 | - | 0.348 [0.337–0.361] | 0.244 | 1.05 |
| `le4` | 0.251 [0.242–0.260] | 0.168 | 1.05 | 123 | 0.403 [0.391–0.432] | 0.289 | 1.10 |
| `le8` | 0.254 [0.244–0.261] | 0.177 | 1.04 | 123 | 0.360 [0.350–0.369] | 0.255 | 1.11 |
| `lm` (multishot, FIFO) | 0.379 [0.367–0.386] | 0.254 | 1.00 | 61 | 0.406 [0.404–0.412] | 0.291 | inf |
| `le8m` (multishot, cap 8) | 0.303 [0.294–0.304] | 0.240 | 1.27 [1.22–1.37] | 61 | 0.294 [0.281–0.322] | 0.231 | inf |

- **Where it is fair, it costs more.** At 64 × 16 KB `lm` (spread 1.00) costs 49% more per MB than `le8` and `le8m` 19% more, at a worse spread. It halves the SQEs, but kernel time goes up (0.24–0.25 against 0.17–0.18 ms/MB). The likely cause: a pipelined client keeps the socket full, so a single-shot RECV pushed after a send finds data and completes inline in that enter, while a multishot receive runs from the socket's poll wake-up as task work, up to 32 receives per socket per pass.
- **At 512 × 200 KB its only gain is starvation.** `le8m` is 18% below `le8`, but some connections got no byte echoed in every round. One ring serves every connection and nothing bounds what one holds: the connections that arm first fill it with their 16-message windows (about 95 buffers each) while the rest get -ENOBUFS on every re-arm. A ring of 32768 buffers starves too. A per-connection bound would take a ring per connection, and a -ENOBUFS and re-arm every few buffers, on top of the 64-connection cost above.

**Decision.** Not landed. The driver keeps single-shot RECV with lent buffers, and the branch stays local; `driver_echo.c` keeps mode `m`, which needs that branch's driver.

## At fe0e4f1: ratio's fair gap, split (2026-12-19)

The fair floor is `epoll_echo PORT 1 4` (`epoll-r4`: at most 4 reads per readiness event, then round-robin; `README.md`, "Fairness"). Its io_uring twin is `driver_echo le4` / `le8`: depth-first, but once a connection has had 4 (8) completions in a row handled at the head, its next goes to the tail. An echo is two completions per message, so `le8` matches `epoll-r4`'s 4 reads, and `le4` matches ratio's cap of 4 task runs (each run of the echo task handles one completion, and its follow-up op goes in the same enter: 125 enters per MB, as `le4`'s 123). `bench/decompose.py`, 5 interleaved rounds, 1 worker, ms/MB of the core (`task-clock`), medians [min–max]:

| server | 64 × 16 KB MB/s | core | user | sys + irq | spread | 512 × 200 KB MB/s | core | user | sys + irq | spread |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| epoll-r4 | 4285 | 0.234 [0.231–0.236] | 0.004 | 0.229 | 1.05 | 3014 | 0.332 [0.332–0.334] | 0.005 | 0.327 | 1.06 |
| driver `le4` | 4108 | 0.244 [0.242–0.249] | 0.009 | 0.236 | 1.04 | 2592 | 0.387 [0.384–0.391] | 0.011 | 0.376 | 1.10 |
| driver `le8` | 4069 | 0.246 [0.240–0.252] | 0.009 | 0.237 | 1.04 | 2903 | 0.346 [0.342–0.349] | 0.011 | 0.334 | 1.11 |
| ratio (cap 4) | 3465 | 0.288 [0.285–0.296] | 0.050 | 0.239 | 1.07 | 2320 | 0.432 [0.429–0.434] | 0.065 | 0.365 | 1.10 |
| ratio, lease | 3587 | 0.279 [0.274–0.286] | 0.035 | 0.242 | 1.06 | 2422 | 0.414 [0.409–0.423] | 0.040 | 0.373 | 1.09 |

ratio's gap to the fair floor, 0.055 ms/MB at 64 × 16 KB and 0.100 at 512 × 200 KB, splits into:

- **(a) io_uring against epoll under the same fairness** (`le4` − `epoll-r4`): 0.010 and 0.055. With the matched cap (`le8`), 0.012 and 0.014: io_uring costs 4–5% more than epoll per MB at equal fairness.
- **(b) the runtime under the same policy** (ratio − `le4`): 0.045 and 0.045, of which user time is 0.041 and 0.054 (kernel time is the same or lower). lease − `le4`: 0.035 and 0.027.
- **Not the policy.** ratio's kernel time per MB equals `le4`'s (0.239 against 0.236; 0.365 against 0.376), and so do its enters per MB: its cap counts the same steps and submits each follow-up in the same enter. (b) is the runtime's per-op user work already in the account (copies #3, locks #2 and #24, wakers #25, op cells #5), not scheduling. No change to `src/`.
- **The cap's size matters at 512 connections:** `le8` costs 11% less than `le4` there (0.346 against 0.387) at the same spread (1.11 against 1.10); at 64 connections they tie. A cap of 8 runs in ratio may be worth measuring; 16 was 1.47 (`README.md`).

## At 4e71b99: epoll → bare ring → the driver's C echo, and the softirq time /proc misses (2026-12-19)

**The question.** In the six-server table (`README.md`), the driver's own C echo (`driver_echo l`: no Rattle, lent buffers) cost 0.277 ms/MB at 1 worker, 64 × 16 KB, the same as ratio and monoio and 40% above epoll's 0.198, while a bare ring served depth-first had come within 8% of epoll. Where does that 40% go?

**Correction, the same day: the depth-first rows below are starvation, not locality.** `echo_load` now prints a spread (most bytes one connection got echoed over the fewest). Depth-first, as the bare ring's `e` and `driver_echo le` do it, serves 3–5 connections and starves the rest: 58–59 of 64 and 509 of 512 got no byte echoed in the window, in every round. Exactly what they do per CQE: one blocking enter reaps a batch onto a stack, oldest on top; the top CQE is handled, which queues at most one SQE (the send after a receive, the receive after a whole send); an enter with `min_complete` 0 submits it at once, and every CQE now in the queue (that op's, if it completed inline, and any other op's whose deferred task work just ran) goes on top. A connection whose receives keep finding data completes inline step after step and keeps the top; the batch under it runs only when its receive finds the socket empty. The client refills its 16-message window as each echo comes back, so that rarely happens. There is no bound on the steps one connection takes. So the depth-first rows, and the 98e8381 section's "a bare ring served depth-first is within 8% of epoll", measure a few connections streaming alone; they are not a fair server's cost.

What stands: the driver costs what the bare ring costs under the same order (FIFO: 0.274 against 0.267 ms/MB, both spread 1.07); FIFO's extra cost over epoll is TCP traffic and softirq time (below); `task-clock` against `/proc`. Spread, 5 interleaved rounds, 64 × 16 KB / 512 × 200 KB: FIFO bare ring 1.07 / 1.06, FIFO driver 1.07 / 1.01, ratio (cap 4) 1.07 / 1.09, epoll 1.95 / 38.5 (read-until-`EAGAIN` is unfair too), both depth-first modes inf / inf.

**Original answer (superseded above):** service order. `driver_echo` handled each wait's batch oldest first (FIFO), like the bare ring with no flags. Served depth-first (new mode `e`), the same driver costs 0.185–0.188 ms/MB, below epoll; at 512 × 200 KB 0.177 against epoll's 0.207. The driver's own bookkeeping is under 5% of its CPU either way. No change in `sys/` was called for.

**Method.** `bench/decompose.py`: every server started at once, under `syscount.so`, on CPU 2; 38 s of every CPU spinning; 5 rounds, the order rotated by one each round, each `echo_load throughput` on CPUs 16–27 (8 threads, 2 s). Per MB echoed: user and system time (`/proc/PID/stat`), run time (`/proc/PID/schedstat`), perf's `task-clock`, and their difference, `irq`: softirq and irq time on the server's core while it ran. Medians [min–max]. Load average 3–12.

- **`task-clock` is not `/proc`'s CPU time.** The kernel charges softirq time to no task (`/proc` and `schedstat` leave it out), but perf's `task-clock` counts it, since the server was on the core when it ran. On loopback that is a large share: the receiving socket's TCP work runs in the sender's softirq, so the server's core also does its clients' receive processing. The `task-clock` ms/MB in `README.md` (each equals 1000 / MB/s: the core was saturated) are right; the kernel ms/MB in the sections below, from `/proc`, leave softirq out, about 20–35% of the core.
- **Kernel samples and tracepoints are refused.** `perf_event_paranoid` is 2: `cycles:k` is "not supported", `io_uring:*` tracepoints and `/sys/kernel/tracing` are refused. So inline against poll-armed receives was measured with a probe (below), and the kernel's split by counters.

**64 × 16 KB** (ms per MB; `run` = user + sys):

| server | MB/s | user | sys | irq | core (`task-clock`) | enters / MB | SQEs / MB | client ctx switches / MB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| epoll | 5080 [5000–5090] | 0.004 | 0.150 | 0.043 | 0.197 [0.197–0.200] | – (126 read + write) | – | 3.5 |
| bare ring, FIFO (`uring_proto`) | 3762 [3740–3780] | 0.001 | 0.175 | 0.091 | 0.266 [0.264–0.267] | 2.0 | 128 | 19–20 |
| bare ring, depth-first (`uring_proto e`) | 5596 [5560–5650] | 0.006 | 0.140 | 0.034 | 0.179 [0.177–0.180] | 122 | 122 | 0.55 |
| driver, FIFO (`driver_echo l`) | 3630 [3590–3720] | 0.002 | 0.180 | 0.093 | 0.276 [0.269–0.279] | 2.0 | 127 | 20–21 |
| driver, depth-first (`driver_echo le`) | 5332 [5320–5380] | 0.008 | 0.143 | 0.034 | 0.188 [0.186–0.188] | 122 | 122 | – |

**512 × 200 KB** (4 rounds for the two FIFO rows; a fifth FIFO bare-ring run moved nothing and was dropped):

| server | MB/s | user | sys | irq | core | enters / MB |
|---|---:|---:|---:|---:|---:|---:|
| epoll | 4852 [4740–4890] | 0.004 | 0.155 | 0.047 | 0.207 [0.205–0.212] | – |
| bare ring, FIFO | 2270 [2240–2280] | 0.002 | 0.317 | 0.122 | 0.443 [0.440–0.447] | 0.30 |
| bare ring, depth-first | 5770 [5490–6050] | 0.005 | 0.125 | 0.045 | 0.174 [0.166–0.183] | 123 |
| driver, FIFO | 2091 [2080–2140] | 0.004 | 0.351 | 0.125 | 0.480 [0.471–0.484] | 0.71 |
| driver, depth-first | 5690 [3950–5800] | 0.008 | 0.128 | 0.041 | 0.177 [0.173–0.253] | 123 |

- **epoll → bare FIFO ring: +35% at 64 × 16 KB, 2.1× at 512 × 200 KB**, in two parts: system time +0.025 (+0.16) and softirq time +0.048 (+0.075). The softirq part is TCP traffic that FIFO service makes. Served one 16 KB read per connection per round, the clients' pipelined writes keep each server socket's receive queue full: the kernel counters (`/proc/net/snmp`, `netstat`, per MB, whole-machine deltas over one run each, twice) show `TCPWantZeroWindowAdv` 5–17 for FIFO against 0 for epoll and depth-first, pure ACKs 15–20 against 8 and 3 (window updates as each read reopens the window), `TCPBacklogCoalesce` 9 against 0–0.7, and the client threads switch context 19–21 times per MB against 3.5 (epoll) and 0.55 (depth-first): a client is woken for nearly every message. Each wake and window update is softirq and `try_to_wake_up` work on the server's core. Depth-first, like epoll's read-until-`EAGAIN`, empties a socket before moving on, and the flow streams.
- **Not poll arming.** A probe (`FIONREAD` on every RECV's socket just before the enter that issues it; a temporary copy of `uring_proto.c`) found FIFO's receives almost all served inline: 65 of 576k found the socket empty (23k partial). Depth-first is the one that arms poll: 110k of 816k found it empty, the one `EAGAIN` per drain that epoll also pays. `iou-wrk` threads: 0 in every run. Order of submit against wait: FIFO's receives go in after the peer's data, depth-first's last one before it; depth-first wins anyway.
- **Not syscalls.** Depth-first makes 60× the `io_uring_enter` calls (122 per MB, one per SQE) and is the cheapest server here (but see the correction: it serves a few connections).
- **bare ring → driver: +4% FIFO, +5% depth-first at 64 × 16 KB**, within the rounds' spread for system and softirq time. The user part is the driver's per-op work, 0.008 against 0.006 ms/MB depth-first: 54k user cycles per MB against 31k, about 180 cycles per op (`perf record` of user cycles: `ratev_driver_reap` 14%, `submit` 14%, `take_buf_msg` 8%, `push` 8%, `owned` 6%, `held_of` 5%; the reap and submit shares are their first touch of the ring's shared cache lines). Under 1% of the core: not worth a change. At 512 × 200 KB FIFO the driver echo's extra system time is the echo's own reap cap of 256, which takes two waits per round of 512 (0.71 enters per MB against the bare ring's 0.30), not the driver.
- **Lent buffers against the kernel's copy:** the copying echo (`driver_echo c`, FIFO, same session as the first table above) adds 0.028 ms/MB of user time, the two `memcpy`s, and nothing measurable in kernel or softirq time (0.184 / 0.092 against 0.178 / 0.093).

**ratio in the same split** (one more block, 64 × 16 KB, alongside epoll 0.187, the depth-first ring 0.175 and the depth-first driver 0.185):

| server | MB/s | user | sys | irq | core | enters / MB |
|---|---:|---:|---:|---:|---:|---:|
| ratio (copying) | 3664 [3630–3710] | 0.049 | 0.156 | 0.066 | 0.273 [0.269–0.276] | 125 |
| ratio, lease | 3842 [3810–3860] | 0.035 | 0.158 | 0.068 | 0.260 [0.259–0.263] | 125 |
| driver, FIFO | 3931 [3890–3970] | 0.002 | 0.163 | 0.088 | 0.255 [0.251–0.257] | 2.0 |
| driver, depth-first | 5397 [5400–5540] | 0.008 | 0.143 | 0.034 | 0.185 [0.181–0.186] | 122 |

ratio's excess over the depth-first ring (0.098 ms/MB) is user time 0.044, system time 0.019 and softirq 0.033, but the depth-first ring starves all but a few connections (correction above), so that is no fair floor. Its softirq share sits between depth-first's and FIFO's, as cap 4 would (`THROUGHPUT_NERFS.md` #23): that cap costs softirq time the `/proc`-based account below didn't see.

Commands, with `S` a scratch dir holding the binaries built as in `README.md` ("Reproduce") plus `syscount.so`:

```sh
python3 bench/decompose.py $S 5 64x16384 epoll=epoll_echo:1 fifo=uring_proto depth=uring_proto:e \
    driver=driver_echo:l drvdepth=driver_echo:le
python3 bench/decompose.py $S 5 512x204800 ...       # the same servers, PORT0=8110
```

## At 98e8381: the account, and what the kernel's share can still lose (2026-12-19)

Main with the run-again cap (5fe50a0, `FRONT_RUNS` 4) and the reap-buffer fix (98e8381). The slice-by-slice account is in `THROUGHPUT_NERFS.md`, "The account"; this section has the measurements behind it.

**Method.** A script in the style of `compare.py`: each block spins every CPU for 40 s, then runs 5 rounds, every variant once per round in an order rotated by one, each run a fresh server on CPU 2 and `echo_load` (8 threads) on CPUs 16–27. Over the measured 2 s window: the server's user and system ticks from `/proc/PID/stat`, and `perf stat -e cpu_core/instructions/u,cpu_core/cycles/u -p PID`. Cells are medians [min–max] of 5, in ms of CPU (or k user instructions) per MB echoed. Kernel samples stay refused (`perf_event_paranoid` 2), so the kernel's share is split by experiment, not by symbol. The machine had other load during the later blocks (other builds, a fuzzer); absolute ms/MB moved by up to 4× between blocks, so compare only within a block.

**User split.** `perf record -e cpu_core/cycles/u -c 100000` of the 98e8381 echo at 64 × 16 KB, 13.9k samples, bucketed by symbol: driver copies 36.9% (`__memmove_avx_unaligned_erms`, all of it under `ratev_driver_push` 20.7 and `ratev_driver_take` 19.0, from a `--call-graph dwarf` run), locks 22.7%, op and task state machines 7.3%, the driver's ring work 7.0%, futures 4.4%, `Arc`/`Rc` drops 4.1%, waker creation 2.1%, slab 2.1%, run queue 2.0%, `poll_io` 1.9%, `wake_one` 1.7%, `wake_by_ref` 1.7%, `owned` 1.1%, `rattle_copy` 0.8%, allocation 0.7%, kernel-address skid 2.2%, the rest 1.3%.

**An unintended cost, fixed.** At 5fe50a0 `poll_io` was 4.3% of user cycles, 60% of it one loop: zeroing its `[Done; 64]` completion array (1 KB) on every call, which since the run-again change is about once per op. 98e8381 keeps the array in `Local`. `poll_io` fell to 1.9%; user instructions per MB 442 → 409 k at 64 × 16 KB and 466 → 426 k at 512 × 200 KB (−8%); CPU per MB within noise (0.355 → 0.352 ms at 512 × 200 KB).

**The kernel's split** (ratio against its own variants and the bare ring, one block per point):

| 1 worker | 64 × 16 KB user | kernel | total | 512 × 200 KB user | kernel | total |
|---|---:|---:|---:|---:|---:|---:|
| ratio, cap 4 (98e8381) | 0.145 | 0.764 | 0.92 | 0.164 | 0.86 | 1.06 |
| ratio, cap 16 | 0.125 | 0.662 | 0.79 | 0.131 | 0.74 | 0.88 |
| ratio, no cap | 0.121 | 0.690 | 0.82 | 0.100 | 0.603 | 0.71 |
| bare ring, depth-first (`uring_proto e`) | 0.008 | 0.671 | 0.68 | 0.012 | 0.554 | 0.57 |
| bare ring, depth-first, ratio's copies (`ec`) | 0.049 | 0.683 | 0.72 | 0.043 | 0.600 | 0.64 |
| epoll | 0.007 | 0.624 | 0.63 | 0.006 | 0.512 | 0.52 |

- The kernel time ratio pays beyond a bare depth-first ring is the cap (#23: 0.10 ms/MB at 64 × 16 KB, 0.26 at 512 × 200 KB) and the copies' cache footprint (#3: 0.012 and 0.046). What's left is under the noise.
- A bare ring served depth-first is within 8% of epoll's kernel time per byte (64 × 16 KB) and below it at 512 × 200 KB in a quieter block (0.129 against 0.168, below); served FIFO it is 1.2–2× epoll's. So io_uring's own kernel cost is not higher than epoll's here; its order was.

**Kernel-side features on the bare ring** (`uring_proto.c`, new flags `b` and `z`, `-DSZ=65536` for 64 KB reads; one block, the machine quiet; MB/s and kernel ms/MB):

| variant | 64 × 16 KB MB/s | kernel ms/MB | 512 × 200 KB MB/s | kernel ms/MB |
|---|---:|---:|---:|---:|
| epoll, 16 KB reads | 5350 [3640–5680] | 0.139 | 4660 [4340–4730] | 0.163 |
| epoll, 64 KB reads | 5540 [5050–5890] | 0.132 | 4960 [4500–5050] | 0.150 |
| ring, 16 KB reads (plain) | 3580 [3170–3640] | 0.187 | 2220 [2010–2270] | 0.329 |
| registered buffers (`b`: READ_FIXED, WRITE_FIXED) | 3620 [3010–3660] | 0.181 | 2100 [1910–2200] | 0.351 |
| zero-copy send (`z`) | 155 [152–156] | (idle) | 366 [323–374] | (idle) |
| registered + zero-copy (`bz`) | 152 [140–156] | (idle) | – (needs 16 MB pinned; `RLIMIT_MEMLOCK` is 8 MB) | |
| ring, 64 KB reads | 3640 [3120–3840] | 0.182 | 2310 [2020–2340] | 0.310 |
| 64 KB, registered | 3380 [3250–3670] | 0.201 | – (memlock) | |
| 64 KB, zero-copy | 3160 [2570–3240] | 0.119 | 2790 [1950–2900] | 0.146 |
| ratio (a5ed854, FIFO), same block | 2830 [1800–2960] | 0.203 (+ user 0.058) | 1740 [1330–1880] | 0.341 (+ user 0.094) |

And in a second quiet block (same method): epoll 0.161 / 0.168, ring FIFO 0.202 / 0.329, ring depth-first 0.150 / 0.129, ring with ratio's copies 0.193 / 0.387 kernel ms/MB (64 × 16 KB / 512 × 200 KB).

- **Registered buffers: no gain.** Within noise at 64 connections, 4–7% worse at 512 and with 64 KB reads. Pinning per op is not where the kernel's time goes on sockets.
- **Zero-copy send: large kernel saving, only for large sends.** With 64 KB reads, −35% and −53% kernel CPU per MB, but −13% MB/s at 64 connections (a buffer waits for its notification) and +21% at 512. With 16 KB reads it collapses: a 16 KB send is under one loopback MSS, so the client delays its ACK, and the notification waits for the ACK. With `ECHO_QUICKACK=1` (an immediate ACK per read) the same server moves 2400 MB/s instead of 150. On loopback the copy saved is the sender's; the receiver still copies. Listed as `THROUGHPUT_NERFS.md` #26, not landed: it is io_uring only (no kqueue or IOCP equivalent), it would hold driver buffers until a peer's ACK, and it loses at the sizes the benchmarks read.
- **64 KB reads: 3–10% less kernel time per MB** on both epoll and the ring. That is the program's read size, not ratio's.
- Under each zero-copy row at 16 KB the server was mostly idle, so its CPU per MB means nothing.

## At 88ef96f, 16 KB reads (2026-12-19)

The same point as below, on main after the four-server comparison (`README.md`): server on CPU 2, `echo_load` on CPUs 16–27, 64 connections pipelining 16 KB messages, all servers reading 16 KB. Builds as in `README.md`, "Reproduce".

**Short version.** The server's core is saturated (`perf stat` task-clock 100% of the window). 77–78% of ratio's CPU is kernel time, and per byte it is the same as monoio's: both io_uring servers spend 0.19 ms of system time per MB echoed, epoll 0.15. All of ratio's deficit against monoio is user time, 0.055 ms per MB against 0.006, and half of that is the driver's two copies (`THROUGHPUT_NERFS.md` #3). Syscalls are not the problem: both io_uring servers make one `io_uring_enter` per about 30 messages. What the kernel side does lose is locality: each socket is touched once per batch of about 60 ops, and handling a socket's ops back to back instead gained 15–54% in a change held back for the owner (`README.md`, "io_uring features and submission order").

Where ratio's CPU goes at this point:

| share of all CPU | what | on the nerfs list? |
|---:|---|---|
| 77% | kernel: TCP over loopback and io_uring, the same per byte as monoio | no; see the submission order |
| 11% | `__memmove_avx_unaligned_erms`: `ratev_driver_take` 26.5% of user cycles, `ratev_driver_push` 20.8% | #3 |
| 5% | `os::lock::word::give` 14.8% and `acquire` 7.7% of user cycles: 9 lock pairs per op | #2, #4 |
| 2% | reference counts: `TaskRef::waker` 5.2%, `Arc` drops 3.1%, `wake_by_ref` 1.5% | #5, #8, and the waker per op |
| 5% | the rest: the echo's and `net`'s futures, `Op` and task bookkeeping, slab, scheduler, the driver's own C | mostly #2, #7, #11, #12 |

The user cycles (22–23% of the total, from `perf stat` and `/proc/PID/stat`) are from `perf record -e cpu_core/cycles/u -c 100000`, 7k samples; the copy's callers from a `--call-graph dwarf` run. `rattle_copy` (the echo's `resize` after a short read, #6) is 1.2%.

**Lock pairs per op** (gdb on `os::lock::acquire`, 1 connection, 1362 ops): `Queued::run` 2, `Op::poll` 2 (inlined into `transfer`), `Queue::pop` 1, `wake_by_ref` 1, `complete` 1, `Drop for Op` 1, `poll_io`'s queue push 1: 9. At cd4e7c0 there were 11: worker 0's stop check took the root's output mutex on every turn of its loop, twice per op at one connection, once per task run under load. 88ef96f reads the phase first. That was the only per-op cost found that is on nobody's list; it is about 1% of user cycles, and its gain is within noise (3005 → 3055 MB/s, 1877 → 1891).

**Syscalls per 16 KB message echoed** (an `LD_PRELOAD` counter on `syscall`, `read`, `write`, `send` and `recv`, over one 2.5 s run each):

| server | `io_uring_enter` | SQEs | SQEs per enter | other |
|---|---:|---:|---:|---|
| ratio | 0.034 | 2.07 | 60 | none |
| monoio | 0.033 | 2.09 | 64 | none |
| epoll | – | – | – | 1.06 `read`, 1.00 `write` (plus `epoll_wait`, not counted) |

No enter waits: each finds completions ready. A temporary counter in `uring.c` found no CQ overflow at 64 × 16 KB or 512 × 200 KB (at most 64 CQEs ready per enter at 64 connections, 147 enters in 10000 above 64 at 512).

**Per MB echoed** (`/proc/PID/stat`, same runs): ratio 0.055 ms user + 0.188 ms system, monoio 0.006 + 0.189, epoll 0.004 + 0.149.

Commands, besides those below: the counter is `syscount.c`, read before and after `echo_load`; the gdb script breaks on `os::lock::acquire`, prints `bt 4` and continues.

## At 1cfe09a, 4 KB reads

A profile of `examples/echo` with one worker, under `echo_load` at 64 connections and 16 KB messages, the point where the server saturates its core and ratio moves about half of epoll's bytes (see `README.md`). Profiled at 1cfe09a, with the working tree's uncommitted scheduler changes in `src/` included in the build.

**Short version.** ratio spends about 1.9× epoll's CPU per byte here, and the excess is split roughly in half between user space (54%) and the kernel (46%). In user space, 35% of ratio's cycles are the `lock cmpxchg` in `os::lock::acquire` and `os::lock::word::give`: about 13 uncontended lock pairs per I/O op. The next costs are the driver's two 4 KB `memcpy`s per op (10–13%), reference counting for wakers, tasks and op cells (about 11%), and re-zeroing the read buffer (4–6%). `Vec` allocation per read is not a cost: the buffer is reused, and the only per-op allocation is the op's `Arc` cell. The kernel's share can't be profiled here (see Limits), and it is the bigger lever: removing *all* of ratio's user time would still leave it about 1.4× epoll per byte.

### Tools

- `valgrind`, `bpftrace` and `ltrace` are not installed.
- `perf` works when the event is named explicitly and kept to user space. `perf_event_paranoid` is 2, so the default `cycles` event (which includes the kernel) is refused, as is `-g` unless `--user-callchains` is given:
  - works: `perf record -e cpu_core/cycles/u ...`, `perf stat -e cpu_core/cycles/u,cpu_core/instructions/u -p PID`
  - works: `perf record -e cpu_core/cycles/u --call-graph dwarf,16384 --user-callchains ...`
  - refused: `perf record -e cycles`, `perf record -g ...` without `--user-callchains`
- DWARF unwinding stops at most Rattle frames (the lock functions and many `ratio::` frames show no callers), so callers were counted with `gdb` breakpoints instead, under a 1-connection load.
- The server runs on CPU 2 (a P-core), so the event is `cpu_core/...`.
- Every Rattle build of the echo has the same GNU build ID, so `perf report` on a second binary can resolve its symbols from the first one's copy in perf's build-ID cache, and print nonsense. Run `perf buildid-cache -r BINARY` before reporting on another build.

### Commands

```sh
S=/tmp/profile   # any scratch dir
bazel build //examples/echo -c opt        # has debug_info, not stripped
cp -L bazel-bin/examples/echo/echo $S/echo
gcc -O2 -pthread -o $S/echo_load bench/echo_load.c
gcc -O2 -g -pthread -o $S/epoll_echo bench/epoll_echo.c
cd $S

# 1. Flat profile of user cycles (17.8k samples)
taskset -c 2 perf record -e cpu_core/cycles/u -c 200000 -o ratio.data -- ./echo 7201 >/dev/null &
sleep 1; ECHO_QUICKACK=0 taskset -c 16-27 ./echo_load throughput 7201 64 16384 8 2
kill -INT %1
perf report -i ratio.data --stdio --no-children --sort symbol
perf annotate -i ratio.data --stdio -s rattle_copy

# 2. Call chains where unwinding works (memcpy callers)
taskset -c 2 perf record -e cpu_core/cycles/u -c 400000 --call-graph dwarf,16384 --user-callchains \
    -o ratio-cg.data -- ./echo 7203 >/dev/null &
sleep 1; ECHO_QUICKACK=0 taskset -c 16-27 ./echo_load throughput 7203 64 16384 8 2
kill -INT %1
perf script -i ratio-cg.data -F ip,sym

# 3. User vs system time and user cycles, both servers, no sampling.
#    measure.sh: start the server on CPU 2, read utime/stime from /proc/PID/stat (fields 14, 15),
#    `perf stat -x, -e cpu_core/cycles/u,cpu_core/instructions/u -p PID -- sleep 2.5` during
#    `echo_load throughput PORT 64 16384 8 2`, read /proc again, kill the server.
./measure.sh ratio 7211 ./echo 7211
./measure.sh epoll 7221 ./epoll_echo 7221 1

# 4. Who takes the locks, per op: gdb breakpoints that print `bt 5` and continue, on
#    os::lock::acquire, os::lock::word::give, heap::alloc::impl-Allocator-for-Heap::allocate,
#    and counters on ratio::sys::ratev_driver_push::adapter, ..._take::adapter and
#    ratio::task::impl-Queued::run; a second script breaks on `rattle_copy if $rdx >= 128`,
#    `core::slice::slots::fill` and `...TaskRef::waker`.
timeout 60 taskset -c 2 gdb -q -batch -x count.gdb --args ./echo 7230 &
sleep 4; ECHO_QUICKACK=0 taskset -c 16-27 ./echo_load throughput 7230 1 16384 1 1
```

### Where the CPU goes overall

Three runs each, alternating servers, 64 × 16 KB, 2.5 s windows. The machine was in its slower state (see README "Caveat"), so compare within a row pair only.

| | MB/s | user ticks | system ticks | user cycles | user instructions |
|---|---:|---:|---:|---:|---:|
| ratio | 718 | 55 | 147 | 2.48 G | 3.19 G |
| epoll | 1404 | 6 | 198 | 0.26 G | 0.09 G |

Per MB echoed: ratio uses 0.077 user + 0.205 system ticks, epoll 0.004 + 0.141. ratio's total is 1.94× epoll's; of its excess (0.136 ticks/MB), user space is 0.073 and the kernel 0.064. ratio executes about 7300 user instructions (5700 cycles) per 4 KB echoed, epoll about 100.

### Per-op call counts (gdb, 1 connection, 339 ops)

| per op (read or write) | count | where |
|---|---:|---|
| lock acquire + give pairs | 13.0 | below |
| `Queued::run` | 1.0 | one task run per op |
| `ratev_driver_push` / `take` | 1.0 / 1.0 | each with a 4 KB `memcpy` |
| `TaskRef::waker` (waker clone) | 1.0 | `Inner::poll`, every pending poll |
| heap allocations | 1.0 | `Arc::new` of the op cell in `Op::new` |
| zero fill of 4095 bytes | 0.5 | `sent.resize(4096, 0)` in the example, once per read |

The 13 lock pairs per op, by caller: `Queued::run` 3 (`life.with` start, the `future` mutex, `life.with` pend), `Op::poll` 2 (one poll to submit, one to collect), the worker loop and `park` 2 (`Idle`, `submissions`; fewer at 64 connections, where the worker parks less often), `Queue::pop` 1, `Shared::schedule` (queue push) 1, `wake_by_ref` (`life.with` wake) 1, `poll_io` (`submissions`) 1, `op::complete` 1, `Drop for Op` 1.

### Top 10 hotspots

Share of ratio's user cycles, from run 1 (`ratio.data`, 17.8k samples). Run 2 (`ratio-cg.data`) agrees within a few points (give 14.9%, acquire 13.4%, memmove 12.8%, rattle_copy 4.8%). User time is about 27% of ratio's total CPU at this point, so multiply by 0.27 for a share of the whole.

| # | symbol | self % | what it is |
|---:|---|---:|---|
| 1 | `os::lock::word::give` | 19.0 | the `lock cmpxchg` releasing a `Mutex`/`KeyedMutex`; uncontended, one worker |
| 2 | `os::lock::acquire` | 15.3 | the `lock cmpxchg` taking it. Each locked instruction drains the store buffer, which right after a 4 KB copy is full |
| 3 | `__memmove_avx_unaligned_erms` | 9.6 | `ratev_driver_push` copying send bytes into the driver's buffer (6.7% in run 2) and `ratev_driver_take` copying received bytes out (6.1%) |
| 4 | `echo::echo::future::impl-Future::poll` | 4.6 | the example's state machine, moving `Vec`s and op futures through its states |
| 5 | `ratio::op::impl-Future-for-Op::poll` | 4.2 | clones the cell `Arc` on every poll (needed only by the first, to submit) and locks the cell |
| 6 | `TaskRef::waker` | 4.0 | an `Arc<Task>` clone for `self.waker = Some(waker.clone())` on every pending poll |
| 7 | `rattle_copy` (+ `slots::fill` 0.7, `Vec::resize` 0.5) | 3.0 (4.2) | all of it is `sent.resize(4096, 0)`: `write_all` hands the `Vec` back drained to length 0, and the fill doubles 1→4096 bytes by copies of 256, 512, 1024 and 2047 |
| 8 | `ratio::task::impl-Queued::run` | 2.9 | builds a fresh `Waker` (an `Arc` clone and drop) per run, plus its three locks |
| 9 | `TaskRef::wake_by_ref` | 2.7 | clones `life` and `self` (two `Arc` increments) to queue the task |
| 10 | `ratev_driver_push` (self) | 2.7 | SQE fill and buffer pool, besides the copy |

Next: `TaskRef` drop 2.3, `Inner::poll` 2.3, `op::complete` 1.9, `ratev_driver_reap` 1.5, `Drop for Op` 1.5, `Arc` drop 1.1, `ratev_driver_take` 1.0. By group: locks 35%, reference counts (`waker`, `wake_by_ref`, `TaskRef` drop, `Arc` drop, `try_current`'s `Weak` upgrade) about 11%, op bookkeeping (`Op::poll`, `Inner::poll`, `complete`, `Op` drop, `Op::new`, `op_next`) about 11%, driver copies 10–13%, scheduler and slab about 8%, the driver's own C about 7%, the echo future and `net` futures about 7%, zero fill 4–6%.

### Fix ideas, ranked by estimated win

Wins are in user cycles; multiply by about 0.27 for total CPU. None is applied: `src/` and `sys/` were read-only for this profile. Items marked **lead** raise a concurrency, lifetime or proof question for the lead to decide.

| rank | fix | est. win (user) | notes |
|---:|---|---:|---|
| 1 | **Fewer locks per op** (13 pairs now). Merge the task's `future` `Mutex` into the `life` `KeyedMutex` so `run` locks twice, not three times; let the worker that owns the local queue push and pop without the lock when no thief can be active (1 worker), or use a single-owner deque; skip `park`'s `Idle` registration and the `submissions` lock when the `submissions` length (an atomic, as `Queue` has) is 0 | 15–25% | **lead**: every one changes a lock protocol the proofs and the scheduler rewrite rely on |
| 2 | **Poll an op without its lock on the fast path.** An op is submitted, completed and polled on the same worker almost always (always at 1 worker); a per-op owner check could skip the `KeyedMutex` in `Op::poll`, `complete` and `Drop` (4 of the 13 pairs) | 8–10% | **lead**: concurrency; the cell is shared with the slab entry |
| 3 | **No copy in and out of the driver.** Point the SQE at the op's own `bytes` instead of a pooled driver buffer. The cell (holding `bytes`) is kept alive by the slab entry until the completion is reaped, even when the `Op` is dropped first, so the buffer outlives the kernel's use | 10–13% | **lead**: a lifetime question (the kernel writes into a Rattle `Vec` while the `Op` may be gone) |
| 4 | **No refcount traffic on the poll path.** `Inner::poll`: keep the stored waker when `will_wake` says it is unchanged; `Op::poll`: clone the cell `Arc` only on the first poll; `Queued::run`: make the `Waker` from a borrowed `TaskRef` (no clone and drop per run); `try_current`: borrow the thread-local without a `Weak` upgrade and drop | 6–9% | `will_wake` and the lazy `Arc` clone are local changes; the waker-by-borrow needs a `Waker` constructor Rattle may not have |
| 5 | **No zero fill per read.** Have `write_all` give the `Vec` back at its full length (track the sent offset instead of draining), so the example's `resize(4096, 0)` does nothing on a full echo; or a `read` that fills the `Vec`'s spare capacity and sets its length from the result | 4–6% | the first keeps `length output ≡ len` and needs no `set_len`; the second needs `set_len` past initialized bytes, which the proofs may not allow |
| 6 | **No allocation per op.** Reuse the op cell (`Arc<KeyedMutex<Inner>>`, allocated in `Op::new`) from a per-worker pool, or keep one in each task for its one op in flight | 1–2% | small: the allocator is cheap here (`allocate` + `deallocate` 0.6%), the win is mostly the `Arc` header |

Doing 1, 3, 4 and 5 would cut ratio's user time by roughly half, about 13% of its total CPU at this point. That doesn't close the gap on its own, because of the kernel side:

**The kernel side is the larger lever, and is unprofiled.** ratio's system time per byte is 1.45× epoll's (0.205 against 0.141 ticks/MB) and is 73% of its CPU. Kernel samples need `perf_event_paranoid` ≤ 1 (the owner's `sudo sysctl kernel.perf_event_paranoid=1`). The likeliest cause to test first: ratio submits each `recv` before data has arrived, so io_uring tries it, arms an internal poll, and retries it when data comes, about twice the work of epoll's read of a socket it already knows is ready. Candidates: `IORING_RECVSEND_POLL_FIRST` on recv, or a multishot recv over a provided-buffer ring (which also removes fix 3's copy for reads). Measure by system ticks per MB with `measure.sh`.

### After the lock work (7f90772)

Six commits (`README.md`, "Fewer locks per op") applied parts of fixes 1, 4 and 5 below. Same commands, same point, the binaries from before (d734153) and after, run back to back.

Per MB echoed (`perf stat`, 3 runs each alternating, medians): user cycles 0.858 M → 0.696 M (−19%), user instructions 1.59 M → 1.30 M (−19%), user ticks 0.0135 → 0.0105, system ticks 0.0225 → 0.0219. epoll: 0.062 M cycles, 0.025 M instructions, 0.0012 user and 0.0185 system ticks. So ratio's user cycles per byte are still about 11× epoll's, and its total CPU per byte about 1.6×.

Lock pairs per op (gdb, 1 connection, 1005 ops):

| caller | before | after |
|---|---:|---:|
| `Queued::run` | 3 | 2 (`life` to start and to pend; the future moved into `Lifecycle`) |
| `Op::poll` (one poll to submit, one to collect) | 2 | 2 |
| `park` (`Idle` to register and to leave) | 2 | 2 |
| `Queue::pop` | 1 | 1 |
| queue push | 1 (`schedule`) | 1 (`poll_io`, once per reap) |
| `wake_by_ref` | 1 | 1 |
| `op::complete` | 1 | 1 |
| `Drop for Op` | 1 | 1 |
| `submissions` in `poll_io` and `has_work` | 1 | 0 |
| total | 13.0 | 11.0 |

At one connection the worker parks after every op and each reap wakes one task, so batching and the lock-free `wake_one` check save nothing here; at 64 connections they do, and at 28 workers they are most of the gain.

Top of the flat profile after (21k samples): `word::give` 20.2%, `acquire` 15.8%, `memmove` 10.4%, `TaskRef::waker` 6.3%, `Arc` drop 5.5% + 1.5%, `wake_by_ref` 3.5%, the echo future 3.3%, `Queued::run` 3.2%, `Inner::poll` 2.7%, `transfer`'s poll 2.5%, `complete` 2.5%, `Drop for Op` 2.1%, `wake_one` 1.8%. Locks are still 37% of a smaller total: about 0.26 M cycles per MB against 0.33 M. The zero fill (`rattle_copy`, `slots::fill`, `resize`) fell from 3.8% to 0.2%.

What is left of the ideas:

- **The waker clone stays at one per op.** `will_wake` only helps a later pending poll of the same op; an op's only pending poll in the echo is the one that submits it, which has no waker yet. Removing it needs a waker an op can keep without a clone, or `Queued::run` handing out one waker per task rather than one per run.
- **`Drop for Op` (1 pair).** An `Op` that has given its output could skip `discard`: take its turn out on Ready, so the drop finds none. That leaves `(Finished, Discard)` and `(Finished, Poll)` unused by `Op`, a lifecycle change for the lead to decide.
- **`park` with one worker (2 pairs).** Registering in `Idle` is useless when no other worker could notify; skipping it is a special case for one worker.
- Fixes 2, 3 and 6 below are untouched (lead's calls).

### Limits

- Kernel time isn't sampled (above); `perf trace` and tracepoints are refused too, so io_uring_enter calls weren't counted.
- The gdb counts come from 1 connection, where the worker parks after almost every op; at 64 connections the `park` locks (2 of the 13 pairs) happen less often.
- The machine was in its slower state, and another load generator was running on it during these runs. The percentages are shares within ratio's own profile and shouldn't move much with that; the MB/s figures do.
