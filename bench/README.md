# Echo benchmark: ratio against epoll, tokio and monoio

Where to look:

- **Now:** [Current comparison](#current-comparison-main-at-2c8bf2d-one-session), with per-connection fairness; [Leases against copies](#leases-against-copies-echo-and-echo-port-lease); [Rust dialect](#rust-dialect-one-source-two-compilers).
- **Why each choice:** the experiments below, in order: the scheduler fix, driver per-op costs, the liveness fix, fewer locks per op, kernel-side io_uring flags, submission order (`FRONT_RUNS`), gathering completions, timers. Each deliberate cost they found is priced in [THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md); where the CPU goes is in [PROFILE.md](PROFILE.md).
- **Run it yourself:** [Method](#method) and [Reproduce](#reproduce).

## Thread per core: the baseline (work stealing only, at fe6bf93)

The workloads and conditions of `tpc.py` (docs/HYBRID.md, "Benchmark plan"), run on ratio as it was before
thread per core: `run(8)`, one listener, a roaming task per connection. Server on CPUs 0-7 (4 P-cores), load on
the E-cores, the proxy's upstream `epoll_echo` on 8-11; busy spins CPUs 0-1; skew is 2 of 256 http connections
asking for `/work/1000` (0.8 ms of CPU). 3 rounds, medians [min–max], every run in `results-tpc-baseline.csv`.

| workload | idle | busy | skew |
|---|---|---|---|
| echo 64 × 16 KB, MB/s | 15 712 [14 172–15 893] | 13 101 [11 716–14 119] | |
| echo latency, p50/p99/p999 µs | 125/220/1699 | 112/1890/3478 | |
| proxy 64 × 16 KB, MB/s | 4100 [4076–4139] | 3567 [3559–3610] | |
| proxy latency, p50/p99/p999 µs | 318/528/1437 | 214/3408/5590 | |
| http, requests/s | 785 k [783 k–789 k] | 683 k [642 k–688 k] | 716 k [654 k–722 k] |
| http p50/p99/p999 µs (cold, skew) | 261/697/861 | 248/2948/4120 | 291/1341/2318 |

## Thread per core after submit_next, leases and MSG_RING (9e5d92d, one session)

`tpc.py bin 5` as in the section below, with every change of the next section in (every run in `results-tpc-uring.csv`). This session was quieter than that one (the Frama-C job alone), so absolute numbers are higher for every server. Compare within a column, and the ratios between sessions.

Throughput (MB/s; http requests/s), medians of 5:

| workload, condition | ratio-ws | ratio-tpc | ratio-hybrid | tokio-mt | tokio-tpc | monoio | glommio | epoll |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| echo, idle | 7795 | 8704 | 7396 | 8874 | 9266 | 9447 | 9542 | **9633** |
| echo, busy | 8438 | 10 483 | 8918 | 12 415 | 11 994 | 11 203 | 11 868 | **12 690** |
| echo, latency load, busy | 6315 | 7888 | 7238 | 4952 | 7760 | 7572 | 7322 | **7898** |
| proxy, idle | 3945 | 4177 | 3684 | 4727 | **4870** | 3972 | 4725 | |
| proxy, busy | 3625 | 4173 | 3463 | 4318 | **4903** | 4129 | 4888 | |
| http, idle | 750 k | 891 k | 757 k | 917 k | **1042 k** | 1028 k | 970 k | |
| http, busy | 653 k | 828 k | 677 k | 779 k | **1043 k** | 1040 k | 968 k | |
| http, skew | 696 k | 798 k | 769 k | 847 k | 948 k | **968 k** | 887 k | |

Latency, p50 / p99 / p999 µs (http skew: the 254 cold connections only):

| workload, condition | ratio-ws | ratio-tpc | ratio-hybrid | tokio-mt | tokio-tpc | monoio | glommio | epoll |
|---|---|---|---|---|---|---|---|---|
| echo, idle | 160/378/690 | 112/**239**/2236 | 125/226/1770 | 140/249/2061 | 112/256/**559** | 112/259/2313 | 132/248/1719 | 112/258/1100 |
| echo, busy | 150/574/1930 | 106/973/1245 | 123/821/3151 | 169/447/**584** | 95/985/1332 | 96/1004/1228 | 117/818/3226 | 115/**273**/1817 |
| proxy, idle | 322/687/880 | 264/568/741 | 272/568/638 | 298/605/1308 | 232/**410/506** | 235/546/643 | 273/430/576 | |
| proxy, busy | 280/2193/4008 | 240/1055/3450 | 254/3222/3543 | 330/**773/995** | 219/1858/3338 | 218/1059/3446 | 256/999/3323 | |
| http, idle | 320/689/886 | 282/686/978 | 348/508/**637** | 259/652/1331 | 232/**426**/1304 | 233/429/3100 | 252/870/1575 | |
| http, skew (cold) | 323/1459/1644 | 254/1399/2464 | 323/**474/578** | 287/620/846 | 212/1297/1434 | 207/1325/1633 | 230/1308/1535 | |

Server CPU per unit (ms per MB; http µs per request):

| workload, condition | ratio-ws | ratio-tpc | ratio-hybrid | tokio-mt | tokio-tpc | monoio | glommio | epoll |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| echo, idle | 0.854 | 0.704 | 0.605 | 0.691 | **0.507** | 0.536 | 0.574 | 0.512 |
| proxy, idle | 1.324 | 1.299 | 1.081 | 1.092 | **1.054** | 1.167 | 1.085 | |
| http, idle | 6.78 | 5.14 | 4.48 | 4.31 | **3.91** | 3.98 | 4.47 | |
| http, busy | 5.64 | 5.03 | 4.38 | 3.55 | 3.54 | **3.54** | 4.06 | |

Where ratio wins and where it loses, honestly:

- **HTTP gap halved in CPU, not closed.** ratio-tpc spends 29% more CPU per request than monoio (5.14 against 3.98 µs) where it spent 52% at a4ac5ba (8.00 against 5.27), and moves 13% fewer requests idle (22% before) and 20% fewer busy (21–32%). It now beats tokio's work stealing under noise (828 k against 779 k). The rest is user work per request (THROUGHPUT_NERFS.md: locks #2 and #32, wakers #25) and kernel time no io_uring feature here reduced (libratev's [IO_URING.md](https://github.com/xuckless/libratev/blob/main/docs/IO_URING.md), "What is left").
- **The hybrid's skew result holds and is the best tail in the table**: the 254 cold connections' p99 and p999 are 474 and 578 µs, against 1297–1459 / 1434–2464 for every per-core runtime and 620/846 for tokio's work stealing. Idle, its http p999 (637 µs) is also the lowest.
- **Echo under a latency load: a tie at the top.** ratio-tpc moves 7888 MB/s busy against 7760 (tokio-tpc), 7572 (monoio), 7322 (glommio), with the same tails; idle its p99 is the lowest (239 µs). These are within the spread, so: equal, not ahead.
- **Proxy: level with monoio, behind tokio and glommio.** Throughput 4177 / 4173 MB/s against monoio's 3972 / 4129, but 12–15% under tokio-tpc and glommio. Busy, ratio-tpc's p99 (1055 µs) matches monoio's and beats tokio-tpc's (1858).
- **Echo throughput: 6–10% behind idle, 6–16% busy**, at 23–39% more CPU per MB. Loopback echo is mostly kernel time, so the user-side cost shows most when the machine is busy.
- **Work stealing (ratio-ws) trails its own thread-per-core mode everywhere but spread**, as before; its http is now 750 k idle against tokio-mt's 917 k.

Thread per core, submit_next and leases together made ratio competitive on latency-bound echo and proxy and gave it the best skew tail of anything measured, but on throughput per core it is still 6–20% behind the Rust io_uring runtimes, and on CPU 23–39% heavier. None of these changes gave up safety: the driver still owns every buffer the kernel sees, handles are still generation-checked, and the Rattle proofs and C model checks hold.

## Submit policy, leases and MSG_RING (2026-12-20)

What libratev's [IO_URING.md](https://github.com/xuckless/libratev/blob/main/docs/IO_URING.md) measured before the comparison below, each switched on and off on one build (`decompose.py`, 5 interleaved rounds, medians; servers on CPUs 0-7 or one P-core, clients on the E-cores).

**Submit policy** (`lifecycle::submit_next`): enter at once after a task run that submitted only until such an enter wakes nobody, then batch until the next park or fair turn. HTTP keep-alive, CPU per request: 7.29 → 6.15 µs at 1 worker (−16%), 14.47 → 12.51 at 8 (−14%), requests/s +15%; `io_uring_enter` per request 2.06 → under 0.1. Echo 64 × 16 KB: 0.305 → 0.303 ms/MB at 1 worker, equal at 8. Batching everything (no enter at once) is a little cheaper still on HTTP but costs echo 13% of its throughput at 1 worker, which is why the policy switches.

### Leases in the thread-per-core servers

`ratio_tpc`'s echo and proxy copy through one `Lease` (`copy(from, to)`; echo is `copy(&stream, &stream)`); its http keeps `Vec` copies.

| server, 64 × 16 KB | MB/s copy → lease | ms per MB copy → lease | user kcycles per MB |
|---|---:|---:|---:|
| tpc, 8 shards | 7288 → 7332 | 0.788 → 0.688 (−13%) | 742 → 529 |
| tpc, 1 shard | 2475 → 2624 (+6%) | 0.404 → 0.381 (−6%) | 377 → 266 |
| work stealing, 8 workers, before the fix below | 6230 → 3885 | 1.016 → 2.024 (+99%) | 1039 → 3328 |
| work stealing, 8 workers, fixed | 6230 → 6050 | 1.016 → 0.993 (−2%) | 1039 → 936 |
| http, 8 shards, µs per request | | 10.0 → 10.4 (equal within the spread) | |

The work-stealing row found a bug: a lease used on another worker's ring went as a plain copy, and its completion lent back a buffer of the bytes sent, so each send shrank the lease to its last message. Echo's reads then shrank to TCP's short reads: 741 SQEs per MB instead of 125, a spread of 18. A moved lease now becomes one of the new worker's, of the same size (`runtime::submit`), and the moved-lease test checks the size.

For an application author: a reply built from static bytes still has to be copied into a lease. A lease doesn't grow, so a request that spans reads needs its own pending `Vec` beside it. A failed read or write consumes the lease, so the loop has to make a new one. HTTP's 40-byte requests gain nothing from leases, so the http server copies.

**MSG_RING notify** (driver, `RATEV_URING_OFF=msg_ring` to turn off): a cross-thread wake costs 27% less CPU in `notify_pingpong` (libratev's `bench/notify_pingpong.c`: 2 drivers, 200k round trips, 8 rounds each way: 267k against 222k round trips/s, 3.3 against 4.6 µs of CPU per round trip). In the HTTP servers wakes are too rare to show: 9.88 against 9.79 µs per request in work stealing, 7.57 against 7.55 in the hybrid.

**Rejected after building them:** a registered ring fd and `IORING_SETUP_NO_SQARRAY`. Each was switched on and off on one build and stayed within noise on HTTP (13.04 → 13.12 and 13.27 µs per request off), on echo (0.838 → 0.820 and 0.838 ms/MB) and on the ping-pong. `IORING_SETUP_SQPOLL` (`uring_proto p`, its thread on its own P-core) cost 5% more CPU per MB, lost 3% of MB/s and kept a second core busy.

## Thread per core and the hybrid, against tokio, monoio and glommio (one session)

`tpc.py bin 5` (every run in `results-tpc.csv`), as the baseline above: server on CPUs 0-7, 8 workers. ratio-ws
is `run(8)`; ratio-tpc `Builder::new().shards(8)`, a `bind_shard` listener per shard and `spawn_local` per
connection; ratio-hybrid `shards(6).pool(2)`, the same on 6 shards, its http sending each `/work` to the pool.
tokio-tpc is a `current_thread` runtime per pinned core with SO_REUSEPORT. **This session was noisy**: the
machine ran other agents' work, ratio-ws's idle echo came out at 9360 MB/s here against 15 712 in the baseline, and
many ranges are wide. Every server shared the same noise, in rotated order, so compare within a column; per-unit CPU
is the steadier number.

Throughput (MB/s; http requests/s), medians of 5:

| workload, condition | ratio-ws | ratio-tpc | ratio-hybrid | tokio-mt | tokio-tpc | monoio | glommio | epoll |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| echo, idle | 9360 | 9609 | 8511 | 10 400 | 10 709 | 10 192 | **10 927** | 10 841 |
| echo, busy | 8760 | 9393 | 7801 | 10 844 | **11 090** | 10 119 | 11 002 | 10 827 |
| proxy, idle | 3002 | 3299 | 2748 | **4696** | 4181 | 3138 | 3848 | |
| proxy, busy | 3178 | 3594 | 3159 | 4009 | **4822** | 4031 | 4611 | |
| http, idle | 563 k | 619 k | 472 k | 592 k | 746 k | **791 k** | 777 k | |
| http, busy | 588 k | 591 k | 474 k | 474 k | 809 k | 747 k | **863 k** | |
| http, skew | 619 k | 610 k | 531 k | 656 k | 725 k | **761 k** | 725 k | |

Latency, p50 / p99 / p999 µs (http skew: the 254 cold connections only):

| workload, condition | ratio-ws | ratio-tpc | ratio-hybrid | tokio-mt | tokio-tpc | monoio | glommio | epoll |
|---|---|---|---|---|---|---|---|---|
| echo, idle | 170/308/2988 | 165/356/3010 | 179/373/**723** | 146/635/3482 | 140/321/3100 | 140/326/1513 | 173/351/3204 | 151/344/3218 |
| echo, busy | 134/2295/3617 | 141/946/1275 | 147/710/3311 | 186/656/**720** | 106/981/1053 | 112/994/1084 | 138/857/2594 | 126/**363**/1481 |
| proxy, idle | 391/947/3576 | 335/895/3006 | 345/655/**885** | 343/1173/3312 | 272/**558**/1286 | 263/877/2268 | 335/756/3374 | |
| proxy, busy | 279/3773/6048 | 354/3237/3794 | 451/3503/3836 | 650/1723/**2076** | 290/1745/3543 | 321/1985/3567 | 349/3301/3897 | |
| http, skew (cold) | 268/2796/3578 | 335/1558/2594 | 482/**697/839** | 359/975/1657 | 256/1548/2522 | 250/1457/2032 | 268/1562/1862 | |

Server CPU per unit (ms per MB; http µs per request):

| workload, condition | ratio-ws | ratio-tpc | ratio-hybrid | tokio-mt | tokio-tpc | monoio | glommio | epoll |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| echo, idle | 0.674 | 0.617 | 0.524 | 0.554 | 0.410 | 0.464 | 0.504 | **0.408** |
| proxy, idle | 1.788 | 1.788 | 1.505 | 1.099 | 1.251 | 1.505 | 1.373 | |
| http, idle | 8.55 | 8.00 | 7.80 | 5.65 | 5.55 | **5.27** | 5.65 | |
| http, skew | 8.74 | 9.02 | 9.10 | 7.03 | 6.44 | **6.25** | 6.95 | |

What it says:

- **Thread per core beats ratio's own work stealing** on every throughput point but busy http (equal): echo +3% idle and +7%
  busy, proxy +10% and +13%, http +10% idle, with 8% less CPU per MB on echo. Under noise its echo p99 is 946 µs
  against work stealing's 2295.
- **The hybrid is the one that handles skew.** With 2 connections asking for 0.8 ms of CPU each, the other 254 get a
  p99 of 697 µs and a p999 of 839 on ratio-hybrid, against 1558/2594 on ratio-tpc, 2796/3578 on ratio-ws, and
  1457–1563 / 1862–2522 on every per-core runtime; only tokio-mt's work stealing comes close (975/1657). The heavy
  requests run on the pool, so a shard that took a hot connection keeps serving its cold ones.
- **The hybrid costs throughput where nothing is skewed**: 6 shards serve the connections while 2 pool workers mostly
  park, so it moves 11–24% less than ratio-tpc and spends the least CPU per unit of the three. A hybrid is for
  workloads that have heavy steps to send away.
- **Noise on two CPUs hurts every pinned runtime's tail**, ratio's included: the connections hashed to a noisy shard
  wait (echo spread 7.4 for ratio-tpc, 13–14 for tokio-tpc and monoio). The hybrid doesn't fix this: its shards are
  pinned too, and the noise sat on two of them on purpose (`tpc.py`, `CPUS`). Stealing does even out the
  connections (ratio-ws spread 1.45, tokio-mt 1.04), at a cost in tail latency here.
- **ratio still trails the Rust per-core runtimes** on http, by 17–22% idle and 21–32% busy, and on proxy trails
  tokio and glommio by 14–30% while it edges monoio; it spends 42–52% more CPU per request (8.0 against 5.3–5.7 µs). Thread per core removed the scheduler's share of the gap; what is left is
  per op: the driver's copies (#3), a lock per op and transition, kept on pinned tasks too (#2, ISSUES.md 19), and
  a waker per run (#25).
- **SO_INCOMING_CPU did nothing measurable here, and can't on loopback with the clients on other cores**: the CPU that
  handles a loopback connection's packets is the client's, which is no shard's, so the kernel falls back to the hash.
  `ratio_test` shows the steering itself works: a connection made from a shard's CPU is accepted by that shard's
  listener every time. On a NIC with RSS or RFS steering to the shards' CPUs it is the point of the option; not
  measured here.

## Current comparison (main at 2c8bf2d, one session)

Six echo servers, all reading **16 KB** at a time and writing it all back: ratio's `examples/echo` copying (`ratio`) and through one `ratio::Lease` per connection (`lease`, `echo PORT lease`), both `bazel build -c opt`; `epoll_echo.c` (`-O2`); `tokio_echo/` and `monoio_echo/` (`--release`); and `driver_echo.c lent` (`driver`), a one-thread C echo straight on `libratev` with lent buffers (`push_buf` / `take_buf`, no copy), `-O2`, so 1 worker only. main at 2c8bf2d has cap-4 run-again scheduling (`FRONT_RUNS`), the `poll_io` zeroing fix and leases since the table below it.

**How it was run.** `bench/compare.py`, one session on 2026-12-19. Each point is a block: 40 s of every CPU spinning (the package drops to its sustained power after about 28 s), then 5 rounds, the servers in an order rotated by one each round. 1 worker: server pinned to CPU 2 (a P-core), `echo_load` with 8 threads on the E-cores 16–27; 28 workers: nobody pinned. Windows 0.5 s warm-up + 2 s measured. Cells are median [min–max] of 5, every run in `results-compare.csv` (the previous session's in `results-compare-3f694ba.csv`). **The machine had other load** (load average 10–20 during the session), so absolute numbers sit below a quiet machine's; the interleaving spreads it over all servers alike.

Throughput, MB/s:

| workers | point | ratio | lease | epoll | tokio | monoio | driver |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1 | 64 × 16 KB | 3486 [3452–3526] | 3635 [3600–3676] | 5068 [5052–5133] | **5222** [5156–5280] | 3639 [3518–3709] | 3609 [3558–3697] |
| 1 | 512 × 200 KB | 2328 [2313–2344] | 2448 [2425–2463] | **4842** [4820–4862] | 4266 [4212–4325] | 2238 [2210–2248] | 2128 [2094–2160] |
| 28 | 64 × 16 KB | 8950 [8889–9081] | 9013 [8761–9226] | 10552 [10364–10588] | **10563** [10307–10648] | 9955 [9885–9986] | — |
| 28 | 512 × 200 KB | 10176 [9991–10735] | 10674 [10164–10851] | **12473** [12269–12652] | 12101 [11624–12521] | 11548 [11083–11649] | — |

Latency, 64 × 16 KB ping-pong with `TCP_QUICKACK`, p50 / p99 µs (ranges in the CSV):

| workers | ratio | lease | epoll | tokio | monoio | driver |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 371 / 429 | 349 / 404 | 297 / 614 | 320 / 371 | **272 / 314** | 276 / 319 |
| 28 | 179 / 428 | 179 / 668 | 166 / 404 | **138 / 369** | 170 / 417 | — |

Server CPU per MB echoed, from `perf stat -p` on the server over each run: task-clock ms / MB, then user cycles (thousands) / MB, medians:

| workers | point | ratio | lease | epoll | tokio | monoio | driver |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1 | 64 × 16 KB | 0.287 / 330 | 0.275 / 241 | 0.198 / 20 | **0.192** / 28 | 0.275 / 49 | 0.277 / **20** |
| 1 | 512 × 200 KB | 0.431 / 449 | 0.409 / 267 | **0.207 / 20** | 0.235 / 31 | 0.449 / 62 | 0.471 / 25 |
| 1 | latency | 0.359 / 391 | 0.339 / 241 | 0.299 / 33 | 0.304 / 64 | **0.263** / 47 | 0.267 / **21** |
| 28 | 64 × 16 KB | 1.053 / 1706 | 1.001 / 1366 | 0.737 / **72** | **0.734** / 214 | 0.844 / 308 | — |
| 28 | 512 × 200 KB | 0.985 / 1342 | 0.899 / 1062 | **0.609 / 55** | 0.720 / 141 | 0.719 / 293 | — |
| 28 | latency | 1.889 / 4614 | 2.166 / 5560 | 1.221 / **155** | **0.958** / 809 | 1.306 / 420 | — |

At 1 worker every server keeps its pinned CPU busy the whole run (task-clock is 2.5 s of 2.5 s; `/proc` shows only 0.76 of it, the rest is the loopback's softirq work charged to the task), so there task-clock per MB is just the inverse of throughput and the user-cycles column is the one that tells the servers apart.

**Fairness (spread).** A later session (at e5e441b, the same binaries' code, `compare.py` as above plus two fair epoll variants, results in `results-spread.csv`) recorded `echo_load`'s spread: the most bytes one connection got echoed in the window over the fewest, median [min–max] of 5. 1.00 is perfectly even; inf means a connection got nothing. `epoll-r1` and `epoll-r4` are `epoll_echo` capped at 1 or 4 reads per readiness event, then round-robin (level-triggered): the fair baselines.

| workers | point | ratio | lease | epoll | epoll-r1 | epoll-r4 | tokio | monoio | driver |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 × 16 KB spread | 1.06 | 1.04 | **1.83** [1.76–2.60] | 1.07 | 1.05 | **1.29** [1.07–2.06] | 1.07 | 1.07 |
| 1 | 512 × 200 KB spread | 1.10 | 1.09 | **40.8** [23.0–45.0] | 1.03 | 1.06 | **53.3** [37.4–74.8] | 1.01 | 1.03 |
| 1 | 64 × 16 KB MB/s, ms/MB | 3454, 0.290 | 3610, 0.277 | 5109, 0.196 | 3803, 0.263 | 4326, 0.231 | 5187, 0.193 | 3635, 0.275 | 3666, 0.273 |
| 1 | 512 × 200 KB MB/s, ms/MB | 2328, 0.431 | 2423, 0.414 | 4837, 0.207 | 2246, 0.447 | 3032, 0.331 | 4291, 0.234 | 2206, 0.456 | 2129, 0.471 |
| 1 | latency spread | 1.00 | 1.00 | 1.18 | 1.17 | 1.20 | 1.01 | 1.00 | 1.00 |
| 28 | 64 × 16 KB spread | 1.32 | 1.30 | 1.53 | 1.35 | 1.52 | 1.35 | 1.37 | — |
| 28 | 512 × 200 KB spread | 2.57 | 2.64 | 2.95 | 2.62 | 2.47 | 2.36 | 2.61 | — |
| 28 | latency spread | 1.28 | 1.15 | 1.53 | 1.47 | 1.47 | 1.13 | 1.56 | — |

- **At 1 worker, epoll's and tokio's throughput comes partly from unfairness.** epoll reads a connection until it would block and tokio runs a connection's task as long as it has budget; under pipelined load both serve some connections 40–53× more than others at 512 × 200 KB, and 1.3–1.8× at 64 × 16 KB. ratio, lease, monoio and the driver echo stay within 1.10.
- **The fair floor** is epoll capped like ratio: `epoll-r4` (4 reads per turn, like ratio's cap of 4) costs 0.231 and 0.331 ms/MB at 1 worker; ratio costs 0.290 and 0.431 (+26%, +30%), lease 0.277 and 0.414 (+20%, +25%). One read per turn (`epoll-r1`) costs what monoio and the driver echo do (FIFO service): 0.263 and 0.447.
- **At 28 workers** every server's spread is 1.1–3.0, epoll's not far from the others', and the fair variants move about what epoll does: the uneven spread there comes from how connections land on workers, not from per-connection service order.

**Cap 8, tried and not kept.** `FRONT_RUNS` 8 against 4 (`results-cap8.csv`, `compare.py`'s method, ratio and lease each built both ways; median [min–max] of 5). 1 worker, 64 × 16 KB: ratio 0.285 [0.284–0.297] → 0.293 [0.285–0.301] ms/MB, 3507 → 3413 MB/s; lease 0.273 [0.271–0.274] → 0.281 [0.278–0.284], worse beyond noise; spread 1.07 → 1.04. 512 × 200 KB: ratio 0.433 [0.428–0.433] → 0.401 [0.398–0.405] (−7%), 2320 → 2504 MB/s; lease 0.415 → 0.392; spread 1.10 → 1.15 [1.15–1.18]. Latency (1 w p50/p99 373/432 → 371/426) and 28 workers (CPU per MB and spread within noise) moved nothing. Cap 8 wins at 512 connections and loses at 64, at the edge of the fairness bound, so cap 4 stays.

**Noise.** Two medians are called different below only when their [min–max] ranges don't overlap. Within noise: lease and monoio and driver at 1 w × 64 × 16 KB (3609–3639 against 3635); monoio and driver latency at 1 w; epoll and tokio at 28 w × 64 × 16 KB, and at 28 w × 512 × 200 KB (ranges overlap); ratio and lease at both 28 w throughput points; ratio and lease p50 at 28 w.

**Who wins.**

- **1 worker, throughput: tokio at 64 × 16 KB (5222, epoll 3% behind), epoll at 512 × 200 KB (4842, tokio 12% behind).** ratio moves 67% of tokio's bytes at 64 × 16 KB and 48% of epoll's at 512 × 200 KB; lease moves 70% and 51%. Among the io_uring servers ratio is now level: lease ties monoio and the bare driver at 64 × 16 KB, and beats them at 512 × 200 KB by 9% and 15% (ratio copying by 4% and 9%), since cap-4 run-again keeps a socket hot where monoio and the driver echo serve each in turn.
- **Leases pay at 1 worker:** +4–6% MB/s over copying at every point and −27% (64 × 16 KB) and −41% (512 × 200 KB) user cycles per MB, outside noise.
- **1 worker, latency: monoio and the driver echo** (272–276 / 314–319 µs). lease is 6% under ratio on both p50 and p99 but still 28% above monoio's p50; epoll has the second-best p50 (297) and the worst p99 (614).
- **28 workers, throughput: epoll and tokio, tied**, then monoio 6–7% behind. ratio is at 82–85% of epoll, lease 85–86%, using 36–62% more CPU per MB than epoll; lease's CPU per MB is 5–9% below ratio's, its MB/s within noise.
- **28 workers, latency: tokio** (138 / 369). ratio's p99 (428) is within 6% of epoll and monoio; **lease's p99 is worse: 668 [589–777] against ratio's 428 [421–448]**, at 15% more CPU per MB, because a task that was stolen sends a copy of its lease and freed it back home through an errand (a queue and a notify), and in ping-pong tasks move often. **Fixed in driver 2.4:** a lease now frees itself where it is dropped (`ratev_buf_return`), and its p99 is ratio's ([Leases freed where they drop](#leases-freed-where-they-drop-driver-24)).

**Since 3f694ba.** ratio: 1 w +14% (64 × 16 KB, 3050 → 3486) and +23% (512 × 200 KB, 1888 → 2328), from cap-4; 28 w +5–6%; 1 w latency 354 / 424 → 371 / 429, the cap's cost in ping-pong. epoll and tokio came out 12–15% lower at 1 w × 64 × 16 KB than in that quieter session (about the same at 512 × 200 KB), so part of the move from 51% to 67% of tokio there is the machine; 39% → 48% of epoll at 512 × 200 KB is ratio's own.

**What is left.** At 1 worker ratio and lease are where a bare io_uring echo is (driver, monoio), so the gap to epoll and tokio is mostly on the kernel side: io_uring's per-op path and serving ~60 sockets per batch instead of one socket until it would block; the cap of 4 (#23) is the price of fairness: epoll and tokio are faster at 1 worker partly by being unfair (Fairness, above), and an epoll capped like ratio (`epoll-r4`) is the fair floor, 20–23% below ratio's CPU per MB. `uring_proto e` (depth-first, no cap) only looked like it reached epoll: it serves a few connections and starves the rest (`PROFILE.md`, "At 4e71b99"). On the user side lease still spends 241k cycles per MB to the driver echo's 20: the locks per op (#2, #24), wakers (#25), parking (#4) and the op cells (#5). At 28 workers, stealing a busy worker's last task (#1, −16–18%) and the lock per op under contention add to that. Each is accounted, with its cost, in `THROUGHPUT_NERFS.md` ("The account").

## The driver's epoll backend against io_uring (1 worker, one session)

The driver's epoll backend (libratev's `epoll.c`: completions emulated on readiness, the kqueue model; CONTRACT.md §14, "epoll") under the same proved runtime and the same driver echo, against io_uring and against the fair epoll baseline. `bench/compare.py` with `COMPARE_SERVERS=ratio,ratio-epoll,epoll-r4,driver,driver-epoll COMPARE_WORKERS=1 COMPARE_MODES=throughput`, on 2026-12-20: 40 s of every CPU spinning before each point, then 5 rounds in an order rotated each round; server pinned to CPU 2 (a P-core), `echo_load` with 8 threads on the E-cores 16–27; `perf stat -p` on the server. `ratio` and `driver` run with `RATEV_BACKEND=uring`, `ratio-epoll` and `driver-epoll` with `RATEV_BACKEND=epoll`. The machine had other load. Median [min–max] of 5; every run is in `results-epoll-backend.csv`.

| point | | ratio (io_uring) | ratio (epoll) | driver (io_uring) | driver (epoll) | epoll-r4 |
|---|---|---:|---:|---:|---:|---:|
| 64 × 16 KB | MB/s | 3416 [2735–3494] | 3371 [3077–3452] | 3625 [3615–3711] | 3570 [3140–3611] | **4279** [3805–4343] |
| | CPU ms/MB | 0.293 [0.286–0.366] | 0.297 [0.290–0.325] | 0.276 [0.270–0.277] | 0.280 [0.277–0.319] | **0.234** [0.230–0.263] |
| | user kcycles/MB | 342 | 360 | 22 | 46 | 22 |
| | spread | 1.06 [1.04–1.07] | 1.06 [1.06–1.07] | 1.07 [1.07–1.07] | 1.07 [1.07–1.07] | 1.05 [1.05–1.06] |
| 512 × 200 KB | MB/s | 2293 [2232–2305] | 2303 [2208–2313] | 2093 [1943–2128] | 2072 [1999–2096] | **2984** [2831–3011] |
| | CPU ms/MB | 0.438 [0.435–0.450] | 0.435 [0.434–0.455] | 0.479 [0.473–0.517] | 0.484 [0.480–0.502] | **0.336** [0.334–0.354] |
| | user kcycles/MB | 453 | 475 | 28 | 56 | 31 |
| | spread | 1.09 [1.08–1.12] | 1.10 [1.09–1.11] | 1.03 [1.01–1.04] | 1.01 [1.00–1.11] | 1.06 [1.06–1.07] |

- **The backends tie.** ratio on epoll is within noise of ratio on io_uring at both points (CPU per MB +1% and −1%, ranges overlapping), and so is the driver echo (+1% both). Fairness is the same: the runtime's cap, not the backend, sets the order.
- **The emulation costs user time and saves the kernel about as much.** The driver echo's user cycles per MB double on epoll (22 → 46k, 28 → 56k): the driver's own lists, a try that would block, then an `epoll_ctl` to arm the fd (THROUGHPUT_NERFS.md, 28). io_uring's per-op kernel path costs about the same, so the totals meet.
- **Both stay 20–30% above `epoll-r4`**, an epoll loop with the same fairness that reads a ready socket at once and never arms anything: the price of a completion API here is the driver's bookkeeping and the runtime's per-op work, on either backend.

## QUIC-sized datagrams (driver 2.3, one session)

1200-byte datagrams on loopback through `RATEV_SENDMSG` and `RATEV_RECVMSG` (libratev's `bench/driver_quic.c`, run by
libratev's `bench/quic.sh`; raw rows in `results-quic.csv`). One process on CPU 2 (a P-core) sends or receives for 4 s and
reports datagrams per second and its own CPU (user and system, from `getrusage`, the loopback's softirq work charged to
it included) per MB, over the window from 1 s on. A helper on the E-cores 16–27 takes or makes the traffic with plain
syscalls: two threads draining with GRO, or two sending 48 KB GSO bursts. 40 s of every CPU spinning first, then 5
rounds of the 12 points, the order rotated by one each round. Median [min–max].

| backend | side | mode | datagrams/s (k) | MB/s | CPU ms per MB |
|---|---|---|---:|---:|---:|
| io_uring | send | single: 1 SENDMSG in flight | 419 [395–443] | 503 | 0.970 [0.911–1.019] |
| io_uring | send | batch: 64 in flight | 405 [391–469] | 486 | 0.915 [0.824–0.959] |
| io_uring | send | GSO: 8 in flight, 40 × 1200 each | **6598** [5119–7246] | 7917 | **0.092** [0.083–0.119] |
| io_uring | recv | single | 1811 [1755–2285] | 2173 | 0.459 [0.364–0.474] |
| io_uring | recv | batch | 2501 [2042–3277] | 3001 | 0.332 [0.254–0.407] |
| io_uring | recv | GRO: 8 RECVMSG of 64 KB | **6992** [5990–8167] | 8390 | **0.089** [0.077–0.105] |
| epoll | send | single | 404 [354–445] | 485 | 1.013 [0.911–1.127] |
| epoll | send | batch | 430 [413–505] | 516 | 0.832 [0.715–0.865] |
| epoll | send | GSO | **5363** [5162–7233] | 6435 | **0.113** [0.083–0.118] |
| epoll | recv | single | 1757 [1686–2237] | 2108 | 0.473 [0.372–0.492] |
| epoll | recv | batch | 2089 [1870–2831] | 2506 | 0.346 [0.272–0.378] |
| epoll | recv | GRO | **7209** [6271–8450] | 8651 | **0.086** [0.074–0.101] |

- **GSO and GRO are the win, on both backends.** A send of 40 datagrams costs about what one of 1 does, so GSO sends
  13–16× the datagrams at a tenth of the CPU per MB. GRO hands over up to 64 KB of one flow's datagrams per receive:
  3.9× single, 2.8× batch on io_uring, at a fifth of the CPU per MB. A QUIC stack should send in GSO bursts and keep a
  socket with GRO on; GRO needs the sender to be GSO-shaped or busy enough for the kernel to coalesce.
- **Batching alone barely moves the sender.** 64 sends in flight instead of 1 send at the same rate, for 6% (io_uring)
  and 18% (epoll) less CPU per MB: the kernel's per-datagram UDP path is the cost, not the syscall. Receiving, 64
  in flight help more (+38% and +19% datagrams/s), since the receiver otherwise idles between the sender's datagrams.
- **io_uring and epoll are even.** Within each other's ranges at every point, as for TCP ("The driver's epoll backend").
- **epoll's `sendmmsg` and `recvmmsg` (2.3).** The epoll backend gives neighbouring datagram ops on one fd to the
  kernel in one call. Against the same backend making one call per op (the `MMSG` table emptied), batch mode, 5
  interleaved rounds: send 420k against 421k datagrams/s, 0.863 [0.742–0.883] against 0.918 [0.811–0.987] CPU ms per
  MB (−6%); receive 1909k [1830–2832] against 2148k [2036–2389], 0.375 against 0.387 (−3%). Within noise on rate,
  a small CPU gain; kept, since it is the epoll analogue of what one io_uring enter for N SQEs gives.
- **No batch opcode.** The ABI already batches (push N, wait once), and io_uring has no multi-message op: one
  `io_uring_enter` submitting N SENDMSG SQEs is all a sendmmsg-style opcode would be.
- **Copies.** SENDMSG and RECVMSG copy their payload into and out of the driver, and carry a 512-byte head (address,
  `msghdr`, control messages) before it; lent buffers don't carry metadata yet
  ([THROUGHPUT_NERFS.md](../THROUGHPUT_NERFS.md), 29). At 8 GB/s the copy is part of the 0.09 ms per MB.

```sh
# in a libratev checkout
make && cc -O2 -I. -o build/driver_quic bench/driver_quic.c build/libratev.a -lpthread
sh bench/quic.sh build/driver_quic > results-quic.csv
```

## Files (driver 2.5, one session)

`bench/files.sh`: `examples/files` writes a 1 GiB file in 1 MiB blocks (`write_all_at`, one block in flight), then
reads it back (`read_at`), on io_uring and on epoll, where file ops are the blocking call inline (THROUGHPUT_NERFS.md
#31). One worker, pinned to CPU 2 (a P-core), a warm-up run of each, then 5 interleaved rounds; median [min–max].
CPU is perf's task-clock for the process, io_uring's kernel workers included. Raw rows: `results-files.csv`.

| | write MB/s | write CPU ms/MB | read MB/s | read CPU ms/MB |
|---|---:|---:|---:|---:|
| io_uring | 4633 [4633–4655] | 0.216 [0.215–0.217] | 6966 [6737–7014] | 0.145 [0.143–0.149] |
| epoll, inline | 4697 [4676–4719] | 0.213 [0.213–0.215] | 7062 [7014–7111] | 0.142 [0.141–0.144] |

**Warm cache only.** The file is on tmpfs (`/tmp`), so it is its own page cache: both backends copy pages and never
wait for a disk, and dropping the cache needs root. That is the case where inline costs nothing: io_uring's READ and
WRITE on a cached page complete inline in the submitting call too, and the rest is the same 1 MiB copy (about 70% of
the CPU), so the two are within 1–2%, epoll ahead by its cheaper submission. The nerf shows only where a call blocks
(a cold read, a disk-bound write, `fsync`, a slow NFS server): there epoll's worker stops for the call's whole
latency, while io_uring's hands it to a kernel worker and goes on with other tasks. Not measured here.

## Superseded: comparison at 3f694ba

Superseded by the table above (before cap-4 run-again, the `poll_io` fix and leases); data in `results-compare-3f694ba.csv`.

Four echo servers, all reading **16 KB** at a time and writing it all back: ratio's `examples/echo`; `epoll_echo.c` (one `SO_REUSEPORT` listener and level-triggered epoll loop per thread); `tokio_echo/` (tokio 1.54, multi-thread runtime, a task per connection, work stealing); `monoio_echo/` (monoio 0.2, io_uring, one runtime and `SO_REUSEPORT` listener per thread, no stealing). Builds: `bazel build -c opt //examples/echo` (bazel-bin is `k8-opt`, rustc `opt-level=3`), `cc -O2` for `epoll_echo` and `echo_load`, `cargo build --release` (LTO) for the Rust servers.

**How it was run.** `bench/compare.py`, one session on 2026-12-19, nothing else heavy running. Every point runs 5 rounds; each round runs all four servers back to back, in an order rotated by one each round, so drift in the machine's clock state hits all four equally. Client, windows (0.5 s warm-up, 2 s measured) and CPU placement as in Method below: 1 worker = server on CPU 2 (P-core), `echo_load` with 8 threads on the E-cores 16–27; 28 workers = nobody pinned. Every run is in `results-compare-3f694ba.csv`. Cells are median [min–max] of 5; throughput in MB/s, latency is the ping-pong workload with `TCP_QUICKACK`, p50 / p99 in µs (ranges in the CSV).

| workers | point | ratio | epoll | tokio | monoio |
|---:|---|---:|---:|---:|---:|
| 1 | 64 × 16 KB MB/s | 3050 [2908–3072] | **5926** [5713–6024] | 5913 [5499–6167] | 3715 [3602–3760] |
| 1 | 512 × 200 KB MB/s | 1888 [1872–1906] | **4856** [4825–4883] | 4260 [4256–4309] | 2243 [2204–2272] |
| 1 | 64 × 16 KB p50 / p99 µs | 354 / 424 | 295 / 610 | 325 / 376 | **278 / 318** |
| 28 | 64 × 16 KB MB/s | 8423 [8349–11173] | **10496** [10355–10533] | 10228 [10066–10303] | 9952 [9833–9988] |
| 28 | 512 × 200 KB MB/s | 9646 [9175–9704] | **11902** [11647–11971] | 11018 [10960–12182] | 10838 [10669–11140] |
| 28 | 64 × 16 KB p50 / p99 µs | 176 / 415 | 163 / **392** | **149** / 403 | 167 / 408 |

Server CPU (cores, median): at 1 worker all four use 0.6–0.8 of their one core; at 28 workers ratio uses about 9 cores against 5–7.5 for the other three, for less throughput.

**Who wins.**

- **1 worker, throughput: epoll and tokio, by a lot.** ratio moves 51% of their bytes at 64 × 16 KB and 39% of epoll's (44% of tokio's) at 512 × 200 KB. monoio is the closest: ratio is at 82–84% of it.
- **1 worker, latency: monoio**, then tokio. ratio's p50 is 20% above epoll's and 27% above monoio's; its p99 (424 µs) beats epoll's (610) but trails tokio (376) and monoio (318).
- **28 workers, throughput: epoll, then tokio and monoio within 3–9% of it.** ratio is last at 80–81% of epoll, 82–88% of tokio and 85–89% of monoio, while using the most CPU.
- **28 workers, latency: close to a tie.** p99 is 392–415 µs for all four (ratio worst, by 2–6%); ratio's p50 is 18% above tokio's.

The remaining gap is probably ratio's per-op user-space cost (about 13 lock pairs per op, the driver's copy per op, refcounts) and the deliberate safety and provability costs listed in `THROUGHPUT_NERFS.md`, as profiled in `bench/PROFILE.md`.

**Machine state and fairness.**

- Governor `performance` on every CPU, turbo on (`intel_pstate/no_turbo` = 0), max 5.3 GHz (P) / 4.2 GHz (E). Package temperature 56–64 °C at 1 worker and 52–57 °C at 28; no thermal throttling seen.
- Turbo budget is what made earlier sessions disagree. With all cores loaded, the first ~1 minute after idle runs fast and then drops to a sustained state: in a side check, epoll at 28 workers did 18130 MB/s (64 × 16 KB) in its first run and 11190 a minute later, and ratio 15050 then 8890. This sweep ran the 1-worker points first, so every 28-worker run was in the sustained state (all-core mean `scaling_cur_freq` 3.5–3.9 GHz); ratio's 11173 MB/s maximum at 28 × 64 × 16 KB is its round-0 run, the first after the switch. The old vs-tokio table mixed the two states.
- The `scaling_cur_freq` of CPU 2 sampled mid-run at 1 worker read anything from 0.8 to 5.4 GHz, so it says little; the 1-worker ranges are tight (within ±6%) regardless.
- Load generator: at 1 worker `echo_load` used 1.1–2.2 cores of its 12 E-cores, so it is not the limit. At 28 workers it used 5–7 of its 8 threads (7 at 512 × 200 KB), sharing the machine with the server. Raising it to 16 threads didn't help: it *lowered* every server's throughput (epoll 12392 → 8472, ratio 10393 → 5362 MB/s at 512 × 200 KB) because client and server then fight for the same 28 threads. So at 28 workers the numbers are machine-bound as much as server-bound, which compresses the gaps between servers; the ranking is consistent across all 5 rounds.
- The machine had swap in use and some background I/O wait during the session; it hit all four servers alike through the interleaving.

## Leases against copies (`echo` and `echo PORT lease`)

The same ratio echo, copying (`read`, `write_all`) or through one `ratio::Lease` per connection (`read_lease`, `write_all_lease`: the driver lends its buffer, so neither the read nor the write copies; `THROUGHPUT_NERFS.md` #3). Built with `bazel build -c opt //examples/echo`. 1 worker: server on CPU 2, `echo_load` with 8 threads on the E-cores 16–27; 28 workers: server unpinned. Each point is a block: 40 s of every CPU spinning (the package drops to its sustained power after about 28 s), then 5 rounds, the two servers in an order rotated each round, each measured over 2 s by `/proc` CPU time and `perf stat` user cycles. Medians [min–max]; every run is in `results-leases.csv`. The machine had other load, so read the per-MB columns first.

| workers | point | MB/s copy | MB/s lease | CPU ms/MB copy | CPU ms/MB lease | change per round |
|---:|---|---:|---:|---:|---:|---:|
| 1 | 64 × 16 KB | 3647 [3511–3723] | 3852 [3574–3879] | 0.208 [0.204–0.212] | 0.192 [0.191–0.208] | −7.3% [−9.3–0.0] |
| 1 | 512 × 200 KB | 2414 [2408–2425] | 2510 [2507–2521] | 0.325 [0.323–0.326] | 0.306 [0.305–0.309] | −5.7% [−6.2–−4.8] |
| 28 | 64 × 16 KB | 8118 [7576–8291] | 8338 [8249–8501] | 0.618 [0.600–0.693] | 0.578 [0.564–0.601] | −5.5% [−16.6–−1.4] |
| 28 | 512 × 200 KB | 10689 [10406–10898] | 10703 [10494–10849] | 0.445 [0.432–0.452] | 0.465 [0.435–0.487] | +4.6% [−0.7–9.0] |

Leases remove 27–39% of one worker's user cycles per MB, which is 6–7% of its CPU, since the kernel's loopback TCP is most of it. At 28 workers a task that was stolen sends a copy of its lease once and, before driver 2.4, freed it back home as an errand. The kernel's share is larger still, so the gain is 5% at 16 KB and none at 200 KB. Since 2.4 the free happens where the lease drops ([below](#leases-freed-where-they-drop-driver-24)).

## Leases freed where they drop (driver 2.4)

Until driver 2.4 a `Lease` dropped on another worker than the one that lent it sent its free home as an errand: a queue under a lock, and a notify (an eventfd write) to wake the owner. Off every worker it leaked. Since 2.4 the drop calls `ratev_buf_return`, which any thread may call: it pushes the id onto a lock-free stack of the driver's slot, and the owner frees it at its next call into the driver (libratev's [CONTRACT.md](https://github.com/xuckless/libratev/blob/main/docs/CONTRACT.md) §6, "Giving back from any thread"). There is no errand, no wake and no leak. A stolen task still sends a copy of its lease's bytes once, from the worker it moved to.

`compare.py`'s method (40 s of every CPU spinning per point, 5 rounds rotated, 1 worker on CPU 2 with `echo_load` on 16–27, 28 workers unpinned), one session on 2026-12-20, load average 5–21. `lease` is this change, and `lease-main` the same echo built at 7e176bd, before it. Medians [min–max]; every run is in `results-lease-free.csv`.

| workers | point | ratio | lease | lease-main |
|---:|---|---:|---:|---:|
| 28 | latency p50 / p99 µs | 186 / 449 [431–547] | 185 / **443** [412–503] | 173 / 1017 [646–1313] |
| 28 | latency CPU ms/MB, user kcycles/MB | 2.030, 4897 | **1.989**, 4572 | 2.412, 6437 |
| 28 | 64 × 16 KB MB/s, CPU ms/MB | 7072, 1.166 | 7160, 1.169 | 6915, 1.177 |
| 28 | 512 × 200 KB MB/s, CPU ms/MB | 5908, 1.438 | 5808, 1.371 | 5730, 1.462 |
| 1 | latency p50 / p99 µs | 450 / 501 | 390 / 478 | 437 / 483 |
| 1 | 64 × 16 KB MB/s, CPU ms/MB, user kcycles/MB | 2481, 0.403, 363 | 2649, 0.378, 251 | 2568, 0.390, 255 |
| 1 | 512 × 200 KB MB/s, CPU ms/MB, user kcycles/MB | 2014, 0.498, 460 | 2039, 0.493, 283 | 2104, 0.477, 281 |

- **28 workers, ping-pong: lease's p99 falls from 1017 [646–1313] to 443 [412–503] µs**, level with ratio's 449. Its CPU per MB falls 18% (2.412 → 1.989 ms) and its user cycles per MB 29%: the errands' locks and eventfd wakes are gone. Its p50 is 12 µs above lease-main's, with ranges that just touch ([169–176] against [176–196]).
- **28 workers, throughput: within noise** of lease-main and of ratio at both points.
- **1 worker: no regression.** CPU per MB and user cycles per MB are within noise of lease-main at every point (at one worker no lease ever leaves its worker, so the owner frees at once, as before).
- The session was noisier and slower than 2026-12-19's (28-worker MB/s 20–45% lower for every server), so compare within this table only.

## Older runs: ratio against epoll at 4 KB reads (superseded)

This section's tables, through "Reading it", were measured at 4 KB reads, before later runtime changes, and in sessions whose clock state differed; the tables above supersede their numbers. They are kept for the history of the fixes and the method details. The sections after them are experiments in the order they were run, each with its own date, method and read size.

ratio's `examples/echo` against `epoll_echo.c`, a C server with one SO_REUSEPORT listener and one level-triggered epoll loop per thread. Both read at most 4096 bytes per connection and write them all back before reading again, and neither sets `TCP_NODELAY`.

**Short version: ratio is still slower wherever the server is the bottleneck, but it now scales with workers.** With one worker and 64 or 512 connections it moves 38–56% of epoll's bytes per second at 16 KB and 200 KB messages, at the same CPU. With 28 workers it moves 40–56% of epoll's bytes (8–30% before the scheduler fix below) while using about 2.6× epoll's CPU (18–20 cores against 7), and 28 workers now beat one: 64 connections at 16 KB get 2156 MB/s from one worker and 4996 MB/s from 28 (863 before). It ties epoll at 64-byte messages, where neither server is the bottleneck, and it is ahead at one connection with 16 KB messages on one worker. With 64 or 512 connections at 16 KB and up, ratio's p50 latency is 1.6–3.9× epoll's (2.3–13× before).

## Machine

| | |
|---|---|
| CPU | Intel Core i7-14700F: 20 cores (8 P with hyper-threading, 12 E), 28 threads, governor `performance` |
| Memory | 32 GB |
| Kernel | `7.3.9-200.fc44.x86_64` (Fedora 44) |
| Compiler | gcc 16.2.1, `-O2`; ratio's echo built with `bazel build -c opt` at the scheduler fix (the tables before it, at f51bc08, are in `results-f51bc08.csv` and below) |
| Network | loopback, 127.0.0.1 |

## Method

- `echo_load.c` is the client: C, epoll, 8 threads, `TCP_NODELAY`, every echoed byte checked against what was sent. Each run warms up for 0.5 s and then measures 2 s.
  - **throughput**: each connection pipelines messages of the given size, one `write` each, with up to 16 unechoed. MB/s counts echoed bytes.
  - **latency**: each connection sends one message, waits for all of it to come back, and records the round trip. p50 and p99 are over all round trips in the window. The client sets `TCP_QUICKACK` after each read here (see Notes).
- Sweep: 1, 64 and 512 connections × 64 B, 16 KB (16384) and 200 KB (204800) messages, both workloads, both servers, 1 and 28 workers. Each point runs 5 times, alternating servers; the tables give medians. Every run is in `results.csv`.
- Every run is in `results.csv`; the sweep before the scheduler fix is in `results-f51bc08.csv`.
- Placement: with 1 worker the server is pinned to CPU 2 (a P-core thread) and the client to CPUs 16–27 (the E-cores). With 28 workers neither is pinned, so server and client share all 28 threads.
- "server cores" is the server's user+system CPU time (from `/proc/PID/stat`) over the client's 2.5 s run, so a saturated single worker shows about 0.85, not 1.0 (the client's connect and exit are in the denominator). "client cores" is the client's own CPU time over the same span; it has 8 threads.

## Results

Each cell is ratio / epoll, medians of 5. Latency is in µs.

### 1 worker

| conns | size | throughput MB/s ratio / epoll | ratio/epoll | server cores ratio / epoll | client cores ratio / epoll | latency p50 µs ratio / epoll | p99 µs ratio / epoll |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 | 7 / 7 | 1.00 | 0.31 / 0.21 | 0.30 / 0.30 | 17 / 17 | 20 / 20 |
| 1 | 16384 | 1735 / 1326 | 1.31 | 0.78 / 0.37 | 0.52 / 0.45 | 29 / 28 | 34 / 33 |
| 1 | 204800 | 1986 / 3224 | 0.62 | 0.85 / 0.62 | 0.56 / 0.75 | 128 / 80 | 204 / 102 |
| 64 | 64 | 99 / 98 | 1.02 | 0.60 / 0.58 | 3.61 / 3.54 | 208 / 186 | 244 / 392 |
| 64 | 16384 | 2156 / 3850 | 0.56 | 0.82 / 0.81 | 0.86 / 1.42 | 980 / 386 | 1107 / 806 |
| 64 | 204800 | 1867 / 3722 | 0.50 | 0.81 / 0.83 | 0.77 / 1.00 | 13229 / 3365 | 14031 / 6697 |
| 512 | 64 | 98 / 99 | 0.99 | 0.52 / 0.54 | 3.55 / 3.64 | 1932 / 1896 | 2079 / 2009 |
| 512 | 16384 | 1456 / 3366 | 0.43 | 0.85 / 0.82 | 0.84 / 1.32 | 8922 / 3650 | 9593 / 3827 |
| 512 | 204800 | 1384 / 3636 | 0.38 | 0.83 / 0.82 | 0.96 / 1.22 | 126288 / 33102 | 129946 / 34166 |

### 28 workers

| conns | size | throughput MB/s ratio / epoll | ratio/epoll | server cores ratio / epoll | client cores ratio / epoll | latency p50 µs ratio / epoll | p99 µs ratio / epoll |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 64 | 15 / 15 | 0.99 | 0.58 / 0.42 | 0.29 / 0.28 | 10 / 10 | 21 / 21 |
| 1 | 16384 | 2017 / 3622 | 0.56 | 0.86 / 0.79 | 0.32 / 0.57 | 20 / 16 | 47 / 34 |
| 1 | 204800 | 1965 / 3545 | 0.55 | 0.86 / 0.75 | 0.32 / 0.57 | 126 / 66 | 271 / 177 |
| 64 | 64 | 95 / 89 | 1.07 | 5.81 / 4.25 | 3.70 / 3.34 | 89 / 100 | 236 / 246 |
| 64 | 16384 | 4996 / 9640 | 0.52 | 18.35 / 7.53 | 3.98 / 5.24 | 254 / 155 | 948 / 514 |
| 64 | 204800 | 5123 / 10492 | 0.49 | 20.10 / 7.01 | 3.62 / 6.99 | 2067 / 1116 | 11184 / 2672 |
| 512 | 64 | 98 / 92 | 1.06 | 5.82 / 4.31 | 3.73 / 3.39 | 978 / 620 | 2188 / 1229 |
| 512 | 16384 | 4597 / 9436 | 0.49 | 19.42 / 7.12 | 4.28 / 5.66 | 2312 / 1275 | 5504 / 2586 |
| 512 | 204800 | 4517 / 11434 | 0.40 | 19.66 / 7.16 | 4.42 / 6.96 | 23415 / 10187 | 55055 / 13846 |

## Reading it

- **Where ratio ties.** 64-byte throughput, at every connection count and both worker counts. Neither server is saturated here (one worker uses about 0.55 of a core, the client about 3.6 of its 8 threads): the cost is in the kernel's per-packet loopback path, which runs mostly in the sender's system calls. This row measures the client and the kernel, not the servers.
- **Where ratio is ahead.** One connection, 1 worker, 16 KB: 1735 against 1326 MB/s, but ratio uses 0.78 of a core to epoll's 0.37. This is a single-connection ping-pong case where the server mostly waits on the client, and ratio's extra CPU doesn't hurt it; it doesn't show ratio being cheaper.
- **Where ratio is behind, 1 worker.** At 16 KB and 200 KB with 64 or 512 connections both servers saturate their one core, and ratio moves 38–56% of epoll's bytes (the same as before the scheduler fix, which changes nothing with one worker). So ratio spends about twice epoll's CPU per byte echoed. This is not profiled (`perf` can't open events on this machine, `perf_event_paranoid` is 2), but per 4096-byte chunk ratio does several things epoll doesn't: the driver `memcpy`s each send's bytes into its own buffer and copies each receive's bytes back out (libratev's `uring.c`, `push` and `take`; it no longer `malloc`s per op, see below); `write_all` drains the sent prefix out of the `Vec` and the example resizes it back; and each read or write is a task wake-up through the run queue and its locks rather than a direct call.
- **Where ratio is behind, 28 workers.** 40–56% of epoll's bytes, at 18–20 cores against epoll's 7. Most of ratio's threads' samples are in the ring's wait; the rest are task work and contended locks (the run queues against thieves, and the `Idle` lock in `wake_one`). See the next section.
- **Latency.** Single connection: ratio's p50 is close to epoll's at 64 B and 16 KB (17 against 17 µs, 29 against 28 µs on 1 worker) but 1.6× it at 200 KB (128 against 80 µs). With many connections, latency is queueing behind the slower server, and tracks throughput.
- **Caveat at 28 workers.** Server and client share the 28 hardware threads, and epoll's client uses up to 7 cores, so epoll's numbers there may be partly client-bound. That only understates the gap. The machine also has two states at 28 workers: in hand runs outside the sweep, the same point (64 × 16 KB) gave ratio about 10200 MB/s and epoll about 17000, then both dropped to about half (5100 and 10400) in the next pair. The sweep ran in the slower state for both. Compare ratio with epoll within one table, not across runs.

## Fixed: idle workers spun and stole on every wake-up

Before the fix (f51bc08, `results-f51bc08.csv`), ratio got *slower* with 28 workers than with one, and burned most of the machine doing it. After it, from the tables above:

| 28 workers, throughput | before MB/s | before cores | after MB/s | after cores | epoll MB/s | epoll cores |
|---|---:|---:|---:|---:|---:|---:|
| 1 conn × 16 KB | 875 | 1.10 | 2017 | 0.86 | 3622 | 0.79 |
| 64 conns × 16 KB | 863 | 22.44 | 4996 | 18.35 | 9640 | 7.53 |
| 512 conns × 200 KB | 2786 | 20.88 | 4517 | 19.66 | 11434 | 7.16 |

With one worker nothing changed (64 × 16 KB: 2149 then 2156 MB/s; 512 × 200 KB: 1383 then 1384). CPU per byte at 64 × 16 KB fell from 26 to 3.7 core-seconds per GB; one worker spends 0.38.

The causes, all in `src/runtime.rt`:

1. `Shared::schedule` woke a parked worker on **every** schedule, including a task its own worker had just queued and was about to run.
2. That worker stole the back half of the first non-empty queue, and `steal::kept(1)` was 0, so a queue's only task moved. Connections hopped between workers on nearly every read and write.
3. `park` waited only when every queue was empty, so under load parked workers looped through `next_task`, `steal` and `has_work`, taking every worker's queue lock and the global locks each time: 93% of ratio's CPU was user time.

The fix, after tokio's scheduler (the protocol and why it loses no wake are in the comment at the top of `runtime.rt`):

- Only stealable work wakes a parked worker: a second task on a queue, or a task on the injector. A queue's last task is never stolen (`steal::kept` now keeps the front half rounded up, proved), since its owner is awake to run it.
- At most one woken worker searches at a time (`Idle::searching`, under the same lock as the sleepers). One that finds a task passes the search on if stealable work is left.
- A worker out of tasks first submits and reaps its ring without blocking; that usually gives it a task, and it costs no shared lock. Only then does it park, and a parked worker blocks in the ring unless it sees stealable work.
- Each queue's length is an atomic written under the queue's lock, so looking for work reads 28 words instead of taking 28 locks.

What is left at 28 workers is mostly in the per-byte cost (as with one worker), plus lock contention: tasks still move when a worker gets two ready at once and a sleeper steals one, and every such wake takes the `Idle` lock. A LIFO slot for the task woken last and a lock-free check before `wake_one` are the next things to try; the driver's `table_lock` in `ratev_driver_notify` was tried and isn't one (next section).

## Driver per-op costs: one small gain, two non-causes

Three suspected costs in libratev's `uring.c`, each measured with ratio built before and after the change from the same runtime source, alternating with epoll, throughput only, 5 runs, medians (MB/s):

| point | before | after | epoll |
|---|---:|---:|---:|
| 1 worker, 64 × 16 KB | 2087 | 2188 (+5%) | 3848 |
| 1 worker, 512 × 200 KB | 1369 | 1396 (+2%) | 3644 |
| 28 workers, 64 × 16 KB | 4247 | 4236 (0%) | 9746 |
| 28 workers, 512 × 200 KB | 3653 | 3720 (+2%) | 10869 |

Another job shared the machine during these runs, so the absolute numbers sit below the tables above; compare within a row. An earlier run on a quieter machine gave the same picture (1 worker: 2209 → 2278 and 1415 → 1448; 28 workers: 4977 → 5023 and 4502 → 4528).

- **Kept: buffer reuse.** `push` took a `malloc` per op with data and `take` a `free`. Now buffers come in power-of-two size classes (64 B to 64 MB) and `take` keeps up to 4 MB of freed ones per driver for `push` to reuse. Only a reaped op's buffer goes back, so the kernel never holds a reused one; the copies in and out stay, since they are the safety boundary. +2–5% with one worker, noise with 28. `take` already copies only the bytes that arrived: `op.rt` passes `&mut bytes[..arrived]`.
- **Dropped: a lock-free `notify`.** A version that counted notifies into the slot with a CAS on a generation|live|count word (close cleared live and waited for the count to drain) measured within ±0.5% of the locked one at every point, so the global lock isn't contended enough to matter, and the lock stays.
- **Nothing to do: batching.** `push` never enters the kernel; only `wait` does, once per worker loop with everything queued since, so submissions were already batched. (Batching turned out to cost locality instead: see "io_uring features and submission order".)

So the driver is not where ratio's 2× CPU per byte goes. What's left is in the runtime: a task wake-up through the run queue per 4 KB read or write, and `write_all`'s `Vec` drain and the example's resize.

## Liveness fix: a busy worker's last task can be stolen (costs 16–18% at 28 workers)

The scheduler fix above never stole a queue's last task, so a task that spun or blocked left the one task queued behind it unrun forever (2 workers: a root that spins on a flag its spawned child sets never finishes). Now `Remote::activity` says whether a worker is polling, a thief may take even a queue's only task while its owner polls (`steal::kept(len, busy)`), and a worker that starts polling with tasks queued, or queues one while polling, wakes a sleeper. `wake_one` also no longer picks the worker calling it (which left other sleepers asleep when completions inside `park` queued two tasks).

That costs throughput at 28 workers: thieves now take the last task of polls that would have ended in microseconds. ratio before and after, from the same driver, alternating, throughput only, 5 runs, medians:

| 28 workers | before MB/s | before cores | after MB/s | after cores |
|---|---:|---:|---:|---:|
| 64 × 16 KB | 5069 | 18.13 | 4267 (−16%) | 19.51 |
| 512 × 200 KB | 4553 | 18.58 | 3720 (−18%) | 19.59 |

One worker is unchanged (64 × 16 KB: 2208 then 2277 MB/s). Tried and not kept: stealing a last task only when its owner is in the same poll as at the thief's previous visit (a per-worker poll generation), with parked workers coming back after 1 ms while a task waits behind a poll. It cost about the same (512 × 200 KB: 4553 → 3750), and stealing only the last task instead of half rounded up didn't help either. With that variant's steals turned off the cost stayed, so most of it is in the extra wakes and their `Idle` lock, not in the moved tasks; a lock-free check before `wake_one` is the next thing to try.

## Fewer locks per op: 13 → 11 at one connection, +5–8% with 1 worker, +15–41% with 28

The profile in `PROFILE.md` found about 13 uncontended lock pairs per read or write, a third of ratio's user cycles. Six commits cut them and a few other per-op costs, keeping every proof. ratio at each commit, the same driver for all, alternating, throughput only, 5 runs, medians (MB/s):

| commit | change | 1 w, 64 × 16 KB | 1 w, 512 × 200 KB | 28 w, 64 × 16 KB | 28 w, 512 × 200 KB |
|---|---|---:|---:|---:|---:|
| d734153 | before | 2320 | 1461 | 4242 | 3727 |
| 14365bc | `Op`: keep the waker if `will_wake`, clone the cell's `Arc` only to submit | 2346 | 1472 | 4288 | 3764 |
| e60e592 | the task's future lives in its `Lifecycle` lock: a run takes 2 locks, not 3 | 2369 | 1475 | 4276 | 3788 |
| 3aa2867 | remote `submissions` are a `Queue` with an atomic length: no lock when empty | 2358 | 1477 | 4455 | 3786 |
| ce99e7b | `wake_one` reads an atomic sleeper count (with a SeqCst fence on both sides) before taking the `Idle` lock | 2390 | 1482 | 4654 | 4835 |
| 577ad83 | the tasks one reap wakes go on the queue together, with one lock and at most one `wake_one` | 2455 | 1498 | 4862 | 5277 |
| 7f90772 | `write_all` gives the buffer back whole, so the example's `resize` no longer zero-fills it | 2518 | 1534 | 4873 | 5265 |
| | epoll, same runs | 4101 | 3692 | 9647 | 10823 |

- With 1 worker: +8% and +5%, at the same CPU (0.80–0.83 cores). Per MB echoed at 64 × 16 KB (`perf stat`, 3 runs each, medians): user cycles 0.858 M → 0.696 M (−19%), user instructions 1.59 M → 1.30 M (−19%), system ticks −3%. ratio still moves 42–61% of epoll's bytes.
- With 28 workers: +15% and +41%, with about one core less (19.8 → 18.9 and 20.2 → 18.4 cores). Most of it is `wake_one`'s lock, which every poll that started with tasks queued took, and the per-completion pushes, both contended across workers here. The first round of the 28-worker runs caught the machine in its fast state for the first three binaries (8300–8400 MB/s); the medians are from the slow state, like the rest.
- Locks per op at one connection (gdb, as in `PROFILE.md`): 13.0 before, 11.0 after. Gone: the task's future mutex (1) and the `submissions` lock in `poll_io` and `has_work` (about 1). The per-completion push became one per reap, which at one connection is the same one lock; at 64 connections a reap wakes several tasks and takes one.
- The waker change saves no clone in the echo: each op has exactly one pending poll, the one that submits it, and that one has no waker stored yet. It saves a clone on every later pending poll of the same op.
- `write_all`'s clause changed from "an `Ok` gives back an empty buffer" to "the buffer comes back at the length it was given, `Ok` or not". After a short write the rest is sent from a copy; a test sends 8 MB to take that path.

## The kernel side: poll-first, fewer enters, multishot. Nothing kept

Per MB echoed with one worker (`/proc/PID/stat`, 3 runs, medians), ratio spends 0.108 ms of user time and 0.245 ms of system time at 64 × 16 KB against epoll's 0.011 and 0.200, and 0.138 and 0.418 against 0.010 and 0.218 at 512 × 200 KB. So the system-time gap is small at 64 connections (+22%) and large at 512 (1.9×). `perf` can't sample the kernel here, so three io_uring changes were tried by experiment. Each was measured as ratio before and after, alternating with epoll, throughput, 5 runs, medians, with CPU per MB = server cores / MB/s:

| point | before MB/s, ms/MB | RECV poll-first | RECV and SEND poll-first | before (2nd run) | skip idle enters | epoll |
|---|---:|---:|---:|---:|---:|---:|
| 1 w, 64 × 16 KB | 2267, 0.35 | 2207, 0.37 | 2143, 0.38 | 2247, 0.36 | 2290, 0.35 | 3846–3855, 0.21 |
| 1 w, 512 × 200 KB | 1456, 0.56 | 1438, 0.57 | 1310, 0.64 | 1523, 0.54 | 1523, 0.54 | 3603–3684, 0.22–0.23 |
| 28 w, 64 × 16 KB | 4883, 3.83 | 4781, 3.97 | 4834, 3.95 | 5044, 3.81 | 4863, 3.94 | 9573–10047, 0.77–0.78 |
| 28 w, 512 × 200 KB | 5302, 3.37 | 5103, 3.35 | 5265, 3.35 | 5371, 3.39 | 5340, 3.43 | 10721–11164, 0.68 |

Another agent's benchmarks shared the machine during part of these runs; the ratio columns alternate, so compare within a row. Counters in a temporary build of the driver (1 worker) explain the results:

| 1 worker | enters | ops per enter | enters that block | RECVs done in the enter that submitted them | partial RECVs (mean bytes) | partial SENDs |
|---|---:|---:|---:|---:|---:|---:|
| 64 × 16 KB | 40000 | 61 | 14 | 99.99% | 3.5% (1105) | 0 |
| 512 × 200 KB | 30000 | 59 | 49 | 99.93% | 4.1% (1052) | 0 |

- **`IORING_RECVSEND_POLL_FIRST`: not kept.** It makes a RECV arm poll instead of trying first, which pays only when the socket is usually empty. Here it almost never is: 99.9% of RECVs complete inline, so poll-first adds a poll round trip to nearly every one. −1 to −4% on RECV alone, up to −10% with SEND too.
- **Fewer `io_uring_enter` calls: not kept.** The ring already uses `IORING_SETUP_DEFER_TASKRUN | SINGLE_ISSUER` (a worker owns its ring; notify writes the eventfd that a READ on the ring waits on), so `COOP_TASKRUN` has nothing to add. Each enter already carries about 60 ops, and fewer than 0.2% of them block. Adding `IORING_SETUP_TASKRUN_FLAG` and skipping an enter that has nothing to submit, nothing to wait for, and no `IORING_SQ_TASKRUN` or `CQ_OVERFLOW` bit set fired twice in 40000 enters, and measured as noise.
- **Multishot RECV with a provided-buffer ring: not tried; small expected win.** It saves one SQE and one issue per RECV, but RECVs already complete inline without a poll, so it saves no poll arming, and the driver's copy out of the buffer ring stays (it owns all kernel-visible memory). The whole kernel gap at 64 × 16 KB is about 0.18 µs per 4 KB echoed (1.0 against 0.82 µs); the RECV issue is part of that, so the bound is under 5% of ratio's CPU there, for a new op kind, a buffer ring in the driver, and new `src/net.rt` proofs.
- **The echo's own loop: nothing wasted.** A read of 0 bytes happens only at end of stream, SENDs are never short, and the 4% partial RECVs (about 1 KB) come from the client's pipelining; epoll's reads see the same.

So the system-time gap is not syscalls, polls or blocking. At 512 connections it is probably locality: epoll reads and writes one socket until it would block, while ratio's ~60-op batches touch 60 different sockets in turn, so each op meets a colder socket; with 64 connections the gap is much smaller. That's a guess until the kernel can be profiled. (Since measured by changing the order: "io_uring features and submission order".) The bigger lever at 64 × 16 KB is still user time: 0.108 against 0.011 ms/MB, the runtime's per-op work in `PROFILE.md`.

## io_uring features and submission order: the order matters, the features don't

Measured at 88ef96f on 2026-12-19, 1 worker unless said, interleaved, 5 rounds, medians, each block after 40 s of load on every CPU so the clock is in its sustained state; server on CPU 2, `echo_load` on 16–27. Profile and syscall counts are in `PROFILE.md` (16 KB section): ratio's kernel time per byte equals monoio's, and both make one `io_uring_enter` per about 60 ops.

**Features, on a bare ring.** To measure io_uring features apart from ratio's runtime, `uring_proto.c` is a one-thread C echo on raw io_uring with the same read-16-KB-then-write-it-all loop, `DEFER_TASKRUN | SINGLE_ISSUER`, and one enter per loop turn; flags switch each feature on (64 × 16 KB, MB/s):

| variant | MB/s | vs plain |
|---|---:|---:|
| plain | 3831 | |
| registered files (`IOSQE_FIXED_FILE`) | 3852 | +0.5% |
| registered ring fd | 3791 | −1% |
| `IORING_SETUP_NO_SQARRAY` | 3860 | +0.8% |
| all three | 3868 | +1% |
| copies in and out of a driver pool, as ratio's driver (nerf #3) | 3318 | −13% |
| monoio, same runs | 3779 | −1% |
| multishot RECV over a provided-buffer ring, 512 × 16 KB (single runs) | 3015–3289 | −15–20% |
| the same with 4096 buffers (single run) | 2776 | −27% |

- Registered files and ring fd, and dropping the SQ array, are within noise: each saves an `fget` or an indirection per op or per enter, against about 1.5 µs of kernel work per 16 KB echoed.
- Multishot RECV loses. It reads ahead of what the server can send: with 512 buffers the ring ran dry 451000 times in 2.5 s (each costs a re-arm); with 4096 it never did, but 64 MB of buffers fall out of cache. A provided-buffer ring would also not remove ratio's copy out (`THROUGHPUT_NERFS.md` #3), only change its source.
- `COOP_TASKRUN` has nothing to add to `DEFER_TASKRUN`, which ratio already uses; batching per loop turn is already in place (60 SQEs per enter).
- Bare io_uring is as fast as monoio here, so monoio has no hidden trick; ratio is 80% of it, and the copies are most of the difference (−13%).

**Submission order.** What does matter is the order sockets are served in. A ring that submits everything once per loop turn serves each socket once per batch of about 60, so the socket's next op meets cold socket state and a cold buffer; epoll's server reads and writes one socket until it would block. In `uring_proto`, entering after each completion and handling what that completes first (`e`) gave 3825 → 5626 MB/s at 64 × 16 KB and 2292 → 6024 at 512 × 200 KB, while entering as often but keeping FIFO order (`q`) *lost* (3563, 2125). But unbounded, it is a monopoly: per-connection bytes ran from 0 to 3.9 GB (`echo_load` counts only the total). epoll's 512 × 200 KB lead has some of the same: its connections moved 3.6 to 141 MB each in a run where monoio's moved 11.4–11.5 MB.

Applied to ratio (**on main since the owner approved it**, with `FRONT_RUNS` 4): after a task run that submitted, the worker enters the ring at once, and if that wakes the task just run, it goes to the front of the queue, at most `FRONT_RUNS` runs of it in a row. MB/s, interleaved:

| point | main | `FRONT_RUNS` 4 | `FRONT_RUNS` 16 | monoio | tokio | epoll |
|---|---:|---:|---:|---:|---:|---:|
| 1 w, 64 × 16 KB | 3055 | 3520 (+15%) | 3699 (+21%) | 3649 | 5214 | 5104 |
| 1 w, 512 × 200 KB | 1891 | 2360 (+25%) | 2919 (+54%) | 2245 | 4276 | 4817 |
| 28 w, 64 × 16 KB | 8404 (9.4 cores) | 9055 (+8%, 8.0 cores) | 9135 (+9%, 8.1) | 9995 (6.9) | 10194 (6.3) | |

Fairness (per-connection bytes, max/min, single runs, 64 / 512 connections): main 1.07 / 1.09, 4 runs 1.05 / 1.14, 16 runs 1.15 / 1.50, 64 runs 2.0 / 4.3; putting every woken task in front, with no bound, starved connections outright (0 MB). Costs: one more `io_uring_enter` per task run that submitted, and in the 64 × 16 KB ping-pong (latency) workload, where a read after a write never completes on submit, about −5% throughput and p50 333 → 356 µs, p99 388 → 397 µs (`FRONT_RUNS` 4, single runs). The bound and the latency cost are scheduling-policy choices, so they are the owner's; the change passes the proofs, the tests 10× and the echo stress.

**Merged at `FRONT_RUNS` 4.** Measured against its base on the server with `perf stat`: CPU per MB −21–23%, and 1-worker throughput +26–30%. 4 is a fairness bound, not a cache size: 16 spread per-connection bytes 1.47× at 512 connections, and the two unbounded versions (always first; first as many times in a row as tasks are queued) 70× and 31×. A deficit round-robin variant, paying runs out of turn back in bytes, was also tried; none of these were kept (branches `pol-cap16`, `pol-wait`, `pol-queue`, `pol-drr`, deleted).

The base of these numbers (main, 88ef96f) is the 3f694ba table above within noise: its one change, worker 0 no longer locking the root's output on every turn, took the lock pairs per op from 11 to 9 at one connection and measured 3005 → 3055 and 1877 → 1891 MB/s.

## Gathering completions (`ratev_driver_wait_min`): in the driver, not in ratio's loop

Driver 2.2 adds `ratev_driver_wait_min(d, min_complete, min_usec, max_ns)` (libratev's [CONTRACT.md](https://github.com/xuckless/libratev/blob/main/docs/CONTRACT.md)): on io_uring 6.12+ the kernel's `min_wait_usec` (`IORING_ENTER_EXT_ARG`, feature `IORING_FEAT_MIN_TIMEOUT`), so a waiter can take 8 completions in one wake-up instead of one, as `proxy.c -w8 -t250` does. Tried in ratio's park (the only place the worker blocks, with nothing to run), measured on the echo server with `perf stat` and `/proc` context switches, interleaved, after 40 s of load on every CPU; server on P-cores (1 worker on CPU 2, 28 on 0–15 and 16–27 shared with the client as before). MB/s, CPU ms per MB, context switches per MB, ping-pong p50:

| park waits for | 28 w 64 × 16 KB | 28 w 512 × 200 KB | 28 w ping-pong 8 × 64 B p50 | 1 w ping-pong 1 × 64 B p50 |
|---|---:|---:|---:|---:|
| 1 completion (main) | 6969, 1.195, 5.1 | 7966, 1.249, 1.6 | 17.5 µs | 17.8 µs |
| 8 or 50 µs | 7415, 1.603, 28.5 | 8264–8351, 1.38–1.59, 8–26 | 60.9 µs | 56.3 µs |
| 8 or 250 µs | 7602, 1.293, 9.0 | | 259.9 µs | |
| 32 or 100 µs | 7553, 1.436, 17.0 | | 109.3 µs | |

(3 rounds, medians, in an earlier and busier session than the table below, so compare within a column; the 512 × 200 KB variants as a range over the three.) Gathering on every park buys 6–9% MB/s at 28 workers with CPU per MB and context switches up and latency 3.5–15× worse at low load: it holds a lone request for the whole window. Gathering only after a park that reaped a burst (4 or more completions) keeps low-load latency, 5 rounds, medians [min–max]:

| point | 1 completion (main) | 8 or 50 µs after a burst | 8 or 100 µs after a burst |
|---|---|---|---|
| 1 w 64 × 16 KB, MB/s, ms/MB | 3438 [3389–3530], 0.291 | 3461 [3341–3482], 0.289 | 3471 [3408–3490], 0.288 |
| 1 w 512 × 200 KB | 2309 [2305–2342], 0.434 | 2320 [2288–2354], 0.433 | 2307 [2301–2331], 0.435 |
| 28 w 64 × 16 KB, MB/s, ms/MB, cs/MB | 8974 [8839–9061], 1.043, 8.2 | 8900 [8881–9010], 1.038, 8.3 | 8906 [8837–8994], 1.043, 8.2 |
| 28 w 512 × 200 KB | 10492 [10467–10582], 0.906, 1.8 | 10515 [10306–10899], 0.943, 1.7 | 10513 [10169–10626], 0.954, 1.7 |
| 1 w ping-pong 1 × 64 B, p50 / p99 µs | 17.9 / 21.0 | 17.9 / 20.8 | 17.9 / 21.1 |
| 1 w ping-pong 8 × 64 B | 33.6 / 40.0 | 33.5 / 40.3 | 33.5 / 39.9 |
| 28 w ping-pong 1 × 64 B | 10.8 / 23.0 | 10.8 / 17.9 | 10.8 / 23.4 |
| 28 w ping-pong 8 × 64 B | 21.2 / 42.3 | 21.1 / 41.9 | 21.1 / 41.7 |
| 28 w ping-pong 64 × 16 KB | 178.7 / 424.5 | 177.9 / 423.7 | 177.5 / 425.5 |

All within noise, spread within earlier levels. A worker with I/O in flight rarely parks: at 1 worker the throughput runs make 0.00–0.02 context switches per MB, so there is little for gathering to save, and at 28 workers a parked worker is usually one with nothing to do. So ratio's park still wakes at the first completion. Its loop uses the call's time bound only, to sleep until the next timer (`src/wheel.rt`).

## Timers: a timing wheel per worker instead of a TIMEOUT op per timer

`sleep` and `timeout` used to push a TIMEOUT op each, and a dropped `timeout` a CANCEL. Now each worker has a hierarchical timing wheel (`src/wheel.rt`, tokio's layout: 6 levels × 64 slots of 1 ms ticks, plus a list of the timers due within the current tick that knows its earliest deadline). A worker with timers sleeps in its ring until `SLACK` past the earliest deadline, or to the wheel's next slot (`ratev_driver_wait_min`'s `max_ns`). Measured with `examples/timers` (`timers sleep|timeout TASKS ROUNDS`: each task sleeps 1–5 ms per round, or awaits that sleep under a 1 s timeout that never fires; a timer op is a sleep, or a timeout and its sleep), 5 interleaved rounds after 40 s of load on every CPU, `perf stat` task-clock of the whole process over timer ops, medians [min–max]; lateness is how long past its duration each sleep took, measured by the task. "1 ms wheel" is 5ec9197, which slept to whole milliseconds; "exact" is the wheel with a nanosecond bound, by slack:

| point | | CPU µs per timer op | lateness p50 µs | p99 µs |
|---|---|---|---|---|
| 1 worker, sleep, 2000 × 100 | TIMEOUT op | 1.03 [1.02–1.05] | 4 [3–4] | 250 [193–295] |
| | 1 ms wheel | 0.25 [0.24–0.25] | 1308 [1281–1312] | 1730 [1709–1836] |
| | exact, no slack | 0.80 [0.77–0.84] | 8 [8–8] | 122 [81–143] |
| | **exact, 50 µs** | **0.29 [0.29–0.30]** | **61 [59–61]** | **167 [148–197]** |
| | exact, 100 µs | 0.27 [0.27–0.28] | 118 [112–119] | 261 [193–299] |
| | exact, 250 µs | 0.26 [0.26–0.27] | 259 [241–268] | 447 [400–454] |
| 1 worker, timeout, 2000 × 100 | TIMEOUT op | 1.51 [1.51–1.52] | 2920 [2916–2966] | 3745 [3706–4080] |
| | 1 ms wheel | 0.17 [0.17–0.17] | 1021 [955–1237] | 1954 [1917–1997] |
| | exact, no slack | 0.46 [0.46–0.48] | 9 [9–10] | 92 [74–123] |
| | **exact, 50 µs** | **0.21 [0.20–0.21]** | **58 [57–58]** | **195 [171–213]** |
| | exact, 100 µs | 0.19 [0.19–0.19] | 110 [110–111] | 236 [221–289] |
| | exact, 250 µs | 0.18 [0.18–0.18] | 237 [225–262] | 457 [441–477] |
| 16 workers, sleep, 20000 × 50 | TIMEOUT op | 2.49 [2.47–2.56] | 8 [7–8] | 104 [76–175] |
| | 1 ms wheel | 0.76 [0.73–0.78] | 1105 [1056–1121] | 2028 [1992–2041] |
| | exact, no slack | 2.57 [2.55–2.58] | 16 [16–17] | 56 [53–112] |
| | **exact, 50 µs** | **1.83 [1.72–2.16]** | **23 [21–26]** | **87 [80–260]** |
| | exact, 100 µs | 1.27 [1.15–1.39] | 48 [41–52] | 164 [144–197] |
| | exact, 250 µs | 1.02 [0.99–1.15] | 90 [77–99] | 380 [371–389] |
| 16 workers, timeout, 20000 × 50 | TIMEOUT op | 2.51 [2.43–2.54] | 434 [362–1159] | 19192 [10040–33975] |
| | 1 ms wheel | 0.46 [0.44–0.48] | 1152 [1083–1172] | 2091 [2033–2152] |
| | exact, no slack | 1.31 [1.29–1.32] | 16 [16–17] | 66 [61–82] |
| | **exact, 50 µs** | **1.08 [1.05–1.15]** | **21 [19–23]** | **93 [77–104]** |
| | exact, 100 µs | 0.80 [0.74–0.85] | 44 [40–51] | 163 [136–165] |
| | exact, 250 µs | 0.62 [0.58–0.64] | 115 [89–123] | 408 [400–460] |

ratio uses 50 µs (Linux's default timer slack). With it, CPU per timer op is 3.5× (sleep) and 7× (timeout) less than with TIMEOUT ops at 1 worker, and 1.4× and 2.3× less at 16, at tens of µs of lateness. Most of the cost left at 16 workers is waking: each worker sleeps and wakes per batch of timers. Where timers are dropped, as most timeouts are, the wheel is also far more punctual: the TIMEOUT ops and their CANCELs queued behind each other in the ring, up to 34 ms late at p99. The 1 ms wheel was cheapest, at a millisecond of lateness (`THROUGHPUT_NERFS.md` #27 has the trade).

## Rust dialect: one source, two compilers

`examples/rust_echo` is `examples/echo` with a `.rs` root, and `bench/echo_load_rs` is a std-only echo load client (two threads per connection, every byte checked) whose one `src/main.rs` builds with `rustc -O --edition 2024 src/main.rs` and with Rattle, unproved or proved (`:echo_load_rs_proved`). `bazel test //examples/rust_echo:rust_echo_test` serves `rust_echo` and loads it with the proved client.

One session (2026-12-20, load average 1–3, server on CPU 2, clients on P-cores 4–15, 64 connections × 16 KB, 2 s windows, 5 interleaved rounds, median [min–max]): `echo` 3248 [3222–3327] MB/s and `rust_echo` 3291 [3258–3339] under `echo_load.c`, within noise. The client from rustc, Rattle unproved and Rattle proved drove `echo` at 2811 [2760–2837], 2837 [2757–2850] and 2798 [2770–2817] MB/s with the same client CPU (2.14–2.16 s), and within noise again with the client alone on CPU 2 and the server on 12 workers (4490, 4450, 4504). The client's sizes: rustc 4.6 MB (427 KB stripped, dynamic), Rattle 345 KB unproved and 366 KB proved (static-pie). `rust_echo` is 675 KB against `echo`'s 625 KB.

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

For the current comparison, put `ratio_echo`, `epoll_echo`, `echo_load`, the two Rust binaries (from `target/release/`) and `driver_echo` (in a libratev checkout: `make && cc -O2 -I. -o DIR/driver_echo bench/driver_echo.c build/libratev.a`) in one folder and run `python3 bench/compare.py DIR 5 > bench/results-compare.csv` (about 15 minutes; medians go to stderr). `ratio-epoll` and `driver-epoll` run the same binaries on the driver's epoll backend; `COMPARE_SERVERS`, `COMPARE_WORKERS` and `COMPARE_MODES` pick a subset (the script's header).

`run.py` starts both servers (ports 7150–7153), runs the sweep (about 25 minutes), kills the servers by PID, and prints every run as CSV followed by the tables above. Its CPU placement assumes CPUs 16–27 exist; edit `PLACEMENT` for another machine. One point by hand:

```sh
taskset -c 2 /tmp/epoll_echo 7100 1 &
ECHO_QUICKACK=1 taskset -c 16-27 /tmp/echo_load latency 7100 64 16384 8 2
# prints: mode conns size MB/s msgs/s p50_us p99_us client_cpu_s spread p999_us
kill %1
```

Thread-per-core against work stealing (`tpc.py`, its header has the workloads, conditions and CPU placement). The Rust crates share `bench_common` (arguments, pinned per-core threads, the SO_REUSEPORT listener, the HTTP responder and its `/work` kernel) and one cargo target; everything lands in the gitignored `bench/bin/`. glommio 0.9's vendored liburing doesn't compile against this machine's kernel headers without `struct open_how`, hence the `CFLAGS`:

```sh
cd bench
for c in tokio_echo monoio_echo glommio_bench; do
  (cd $c && CFLAGS="-include linux/openat2.h" CARGO_TARGET_DIR=../target cargo build --release -j4)
done
mkdir -p bin && cp target/release/{tokio,monoio,glommio}_{echo,proxy,http} bin/
for c in epoll_echo echo_load http_load spin; do cc -std=gnu11 -O2 -pthread -o bin/$c $c.c; done
(cd .. && bazel build -c opt //bench/ratio_tpc)          # ratio's servers, one binary named three ways
for n in echo proxy http; do cp ../bazel-bin/bench/ratio_tpc/ratio_tpc bin/ratio_$n; done
python3 tpc.py bin 5 > results-tpc.csv                   # TPC_SERVERS, TPC_WORKLOADS, TPC_CONDITIONS pick a subset
```

The scheduler alone, no sockets: `bazel build -c opt //bench/ratio_sched` in each checkout to compare, copy the binaries out, and run `python3 bench/sched.py 7 old=OLD/ratio_sched new=NEW/ratio_sched > results.csv`.

