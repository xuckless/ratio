# Thread per core and work stealing in one runtime

ratio's workers steal. That balances load, but a busy server pays for it: every queued task
can be stolen, so every queueing may wake a thief (THROUGHPUT_NERFS #1, #4), every run queue
is a locked deque others reach into (#24), and a connection's task drifts between cores and
caches. A thread-per-core (TPC) server pays none of that, and pays instead when load is
uneven: a busy core can't hand anything to an idle one.

This design puts both in one build. A task is **roaming** (today's, stealable) or **pinned**
(never leaves its worker). A worker has a **role**, a row of one table: a **Shard** runs its
pinned tasks and never steals or is stolen from; a **Pool** worker steals roaming tasks.
All Pools is today's runtime, all Shards is TPC, and a mix is the hybrid: connections live on
shards, and a shard sends CPU-heavy steps to the pool with `spawn`.

## What changes per path

| | roaming task (`spawn`) | pinned task (`spawn_local`, `spawn_on`) |
|---|---|---|
| where it queues, woken on its own worker | the worker's run queue (`Mutex<VecDeque>`), and if the queue can spare it, a `wake_one` | the worker's `pinned` deque, a `RefCell` only its thread touches: no lock, no wake |
| woken from another thread | the waker's worker's queue, or the injector | the home worker's inbox (a locked queue), and a notify only if that worker sleeps |
| where it runs | any worker that steals it | only its home worker, proved |
| its ops | on the ring of the worker that polls it | on its home's ring, so each completion is reaped by the worker that polls the task |
| task lifecycle | `Arc<KeyedMutex<Lifecycle>>`, moved by `lifecycle::next` | the same: one engine. The lock is never contended, since only one thread ever touches it |
| op | `Arc<KeyedMutex<op::Inner>>`, moved by `lifecycle::op_next` | the same |

Placement is data, `lifecycle::Home` (`Roaming` or `Pinned(worker)`), carried by the task's
`Queued` entry. Where a scheduled task goes is one proved table, `lifecycle::lane`:
(home, current worker, the worker's row) → `Pinned`, `Own`, `Injector` or `Mail(worker)`.
`Shared::schedule` reads it and does that; it is the only place a task is queued.

### Which nerfs a pinned task avoids

- **#1 and #4, stealing's wakes:** a pinned task is never stealable, so queueing one never
  calls `wake_one`, takes no `Idle` lock and fences nothing. At 28 workers that was most of
  the 16–18% #1 costs.
- **#24, the run queue's lock:** a same-worker wake pushes on a `RefCell<VecDeque>`.
- **Cache drift:** a connection is accepted, read, written and reaped on one core.
- **Accept on one core:** a per-shard listener (`TcpListener::bind_shard`, SO_REUSEPORT)
  lets the kernel spread connections over the shards; with one listener, one worker accepts
  and `spawn` spreads them through the queues.

### Which it keeps, and why

- **#2, a lock per op and task transition.** The lifecycle sits in a `KeyedMutex` because the
  ghost turns that prove no lost wakeup are stated through `KeyedMutex::with`. Rattle's
  single-thread `KeyedCell` has only `replace`, no `with`, so moving a pinned task's lifecycle
  into it would mean a second copy of `task.rt` and its proofs ([ISSUES.md](../ISSUES.md), 19).
  One engine was chosen: the lock stays, uncontended, about 20 ns a transition.
- **#8 and #25, the `Arc` and the waker per run:** the same reason; a `Waker` must be `Send`.
- **`Send` futures.** `spawn_local` still takes a `Send` future: the task engine stores
  `dyn Future + Send`, and a waker's last drop may be on any thread, which would drop a
  non-`Send` future there. A pinned task may hold `Rc`s only in a future that owns no waker
  path to them; in practice, share state between a shard's tasks through the shard's
  thread local, not inside the future.

## Roles

One table, `lifecycle::row(role, pools)`, where `pools` says whether the runtime has any Pool
worker. Every place that treats roles differently reads a field of the row; there is no other
branch on role.

| role | pools | steals | lends (its roaming queue can be stolen) | keeps (roaming spawns stay on its queue) | injected (takes from the injector) | pins its thread |
|---|---|:-:|:-:|:-:|:-:|:-:|
| Pool | any | ✓ | ✓ | ✓ | ✓ | |
| Shard | yes | | | | | ✓ |
| Shard | no | | | ✓ | ✓ | ✓ |

- A Shard in a runtime with a pool sends every roaming task to the injector, which only Pool
  workers take: that is offloading.
- With no pool (pure TPC), someone must take the injector (the root future starts there, and
  `spawn` off a worker lands there), so shards do, and roaming tasks a shard spawns stay with it.
- `wake_one` picks only a sleeper whose row steals or is injected: waking a shard for
  stealable work it can't take would lose the wake.
- A Shard pins its thread to one CPU, the shard index'th of the process's allowed CPUs
  (driver 2.6, `ratev_pin_thread`); the pool's threads are pinned to the CPUs the shards
  left, if any are left.

## API

```rattle
ratio::run(workers, future)                          // unchanged: all Pool workers
ratio::Builder::new().shards(n).pool(m).run(future)  // workers 0..n are Shards, n..n+m Pool
ratio::spawn(future)        // roaming; from a Shard with a pool, it goes to the pool
ratio::spawn_local(future)  // pinned to this worker
ratio::spawn_on(worker, future) // pinned to `worker`, delivered through its inbox
ratio::shards()             // how many Shards this runtime has (workers 0..shards)
ratio::worker()             // this thread's worker index, if it is one
TcpListener::bind_shard(addr) // SO_REUSEPORT, and SO_INCOMING_CPU set to this shard's CPU
```

A TPC server:

```rattle
ratio::Builder::new().shards(n).pool(0).run(async move {
    for shard in 0..ratio::shards() {
        drop(ratio::spawn_on(shard, async move {
            let listener = TcpListener::bind_shard(&addr)?;
            loop { drop(ratio::spawn_local(serve(listener.accept().await?))); }
        }));
    }
    forever().await
});
```

Offloading from a shard is `spawn(heavy()).await`: the pool runs it, and its oneshot wakes
the shard's task through the shard's inbox.

## Driver changes (2.6)

- `ratev_listen_shared(addr, len, backlog)`: `ratev_listen` with SO_REUSEPORT (Linux; FreeBSD's
  load-balancing SO_REUSEPORT_LB; -EOPNOTSUPP on macOS, whose SO_REUSEPORT doesn't balance,
  and on Windows).
- `RATEV_OPT_INCOMING_CPU` for `ratev_set_option`: SO_INCOMING_CPU (Linux; -EOPNOTSUPP
  elsewhere). Since Linux 6.1 a reuseport group prefers the listener whose incoming CPU is the
  CPU handling the connection's packets.
- `ratev_pin_thread(first, count)`: pins the calling thread to the allowed CPUs numbered
  `first .. first + count` (wrapping), and gives the first's CPU number (Linux; -EOPNOTSUPP
  elsewhere).

A reuseport CBPF program that picks the listener by CPU (`SO_ATTACH_REUSEPORT_CBPF`) was
considered and not built: it maps a CPU number to the group's socket index, which is the
order shards happened to bind, and SO_INCOMING_CPU says the same thing without that race.

## Proof plan

New clauses, each mutation-checked (break the arm, see `.dev` name the clause):

1. `lifecycle::lane`: a pinned task lands in its home's own deque only on its home, and
   otherwise in its home's inbox (`pinned_stays_home`); a roaming one never in a `Pinned` or
   `Mail` lane.
2. `lifecycle::row`: the table above, as `specs.role_row`; a Shard never steals or lends.
3. `Local::steal` returns only roaming tasks (a `Queued`'s model is its `Home`), and nothing
   at all on a worker whose row doesn't steal.
4. `Local::next_task` returns only a task whose home is this worker or that roams, so
   `Queued::run`, which requires it, polls a pinned task only on its home worker. The worker
   index is the one `work` was started with; the ghost reading is "the thread `work` runs on".
5. Every new function on the scheduling path keeps `panics_only_if { ⊥ }`, as `schedule`,
   `wake_one` and `next_task` have today.

Axioms: only the three driver imports, with the same "safe at any arguments on any thread"
axiom as their neighbours.

## Benchmark plan

Servers: ratio in WS (`run`), TPC (`shards(n)`) and hybrid (`shards(n - k).pool(k)`); tokio
multi-thread; tokio `current_thread` per core with SO_REUSEPORT; monoio; glommio if it builds.

Workloads (all servers implement each the same way, `bench/tpc.py` drives them):

- **echo**: `echo_load`, throughput and latency points as in `bench/README.md`;
- **proxy**: client → proxy → an upstream `epoll_echo` on its own CPUs, two sockets per
  connection, the bytes copied both ways;
- **http**: a keep-alive HTTP/1.1 "plaintext" responder (bench only), driven by
  `bench/http_load.c`; `GET /work/N` first runs a fixed CPU kernel N times.

Conditions:

- **idle**: nothing else on the server's CPUs;
- **busy**: `bench/spin.c` on some of the server's CPUs, where a shard there falls behind and
  stealing should help;
- **skew**: http with a few hot connections asking for `/work`: pure TPC serves the other
  connections on a hot shard late (cold p99), stealing or offloading should not.

Measured: throughput, p50/p99/p999 (and the cold connections' for http), server CPU per MB or
per request, several rounds with the order rotated, medians with [min–max].

## Results

In `bench/README.md`, "Thread per core and the hybrid". In short: all shards beat ratio's work stealing by 3–13%
in throughput at less CPU per MB; the hybrid gives cold connections the best tail under skew of any server
measured (p99 697 µs, p999 839) and costs 11–24% of throughput when nothing is skewed; noise on a shard's CPU hurts
every pinned design, the hybrid's shards included; and ratio still trails the Rust per-core runtimes per request,
by the per-op costs of THROUGHPUT_NERFS #2, #3 and #25 (#32 and #33 are this design's own).

## Run queue: the deque that lost

Each worker's run queue is a `Mutex<VecDeque>` (THROUGHPUT_NERFS #24). libratev's lock-free deque (`ratev_deque`)
took its place in 7706f00 and e51953b, was measured against it, and was taken out again. A deque holds only ids, so
each task sat in a slot of a table beside it. It cost an axiom on the C imports, the table and an overflow path.

- **A, newest first** (7706f00, Chase–Lev as written) had the worse tail and spread: http idle p999 1441 µs against
  875 for B at 8 workers (`bench/results-deque.csv`).
- **B, oldest first plus a one-task front slot** (e51953b, tokio's design) was the better of the two. An improved B
  took one slot lock per push, not two, woke once per steal, not once per stolen task, and used no slot for a push to
  a full deque. It is what the tables below compare.

With sockets, work stealing, medians [min–max] of 7 rounds at 8 workers and 9 at 16 and 28, interleaved
(`bench/results-deque-net.csv`). Load came from CPUs 16–27: apart from the server at 8 and 16 workers, **on the same
CPUs as 12 of its workers at 28**. Other jobs ran too (load average 9–31, the bench's own included), so spreads are wide.

| workers, idle | mutex | improved B |
|---|---|---|
| 8 echo, ms/MB | 0.789 [0.464–0.885] | 0.871 [0.782–0.899] |
| 8 http, µs/req · p99 µs | 8.28 [6.80–9.37] · 1012 | 7.65 [6.96–8.72] · 868 |
| 16 echo, ms/MB | 0.936 [0.920–0.945] | 0.922 [0.899–0.942] |
| 16 http, µs/req · p99 µs | 12.80 [12.24–13.10] · 2390 | 12.66 [9.53–13.03] · 2960 |
| 28 echo, ms/MB | 0.910 [0.876–0.941] | 0.910 [0.857–0.947] |
| 28 http, µs/req · p99 µs | 15.46 [15.11–15.84] · 3544 | 15.75 [15.31–16.07] · 3696 |

The scheduler alone, no sockets (`bench/sched.py`, 7 rounds, load average 8–14; `bench/results-deque-sched.csv`,
session 2: `b2` is the improved B; session 1 has e51953b as `b0`, and `b1` without the full-deque check):

| load | workers | mutex, units/ms · CPU ns/unit | improved B |
|---|---|---|---|
| spawn_many | 8 | 1887 [1637–2507] · 1440 [1230–1790] | 1663 [1567–2112] · **1944 [1804–2132]** |
| | 16 | 1551 [1260–1594] · 2053 [2002–2576] | 1504 [1050–1514] · 2503 [2485–3712] |
| | 28 | 1464 [1429–1481] · 2134 [2065–2170] | 1446 [1426–1479] · **2627 [2608–2782]** |
| ping_pong | 8 | 834 [729–1052] · 5190 [4674–5632] | 893 [759–1164] · 5062 [4838–5595] |
| | 16 | 928 [856–1046] · 6981 [5855–7810] | 1055 [958–1214] · 6296 [5143–7635] |
| | 28 | 842 [813–863] · 8941 [8700–9382] | 853 [834–864] · 9406 [9361–9588] |
| chained_spawn | 16 | 1087 [1060–1095] · 2369 [2302–2445] | **1172 [1149–1207]** · 2379 [2232–2492] |

yield_many, and chained_spawn at 8 and 28, overlap. **Rejected**: the rule was a win beyond the spread on a realistic
point and no loss beyond it on any. No socket point moved beyond its spread, and a burst
of spawns cost 22–35% more CPU by the medians, beyond the spread at 8 and 28 workers (at 16 only in session 1, on `b1`).
The likely reasons, read from the code and not profiled: the mutex queue takes a reaped batch in one lock pair, and a
thief half a queue in one, while the deque pays a slot's lock pair and a CAS per task on both sides; and a burst past
the deque's 256 goes task by task through the injector's one lock, where the mutex queue just grows. In session 1,
quieter at 8 workers, ping_pong was 31% faster on `b1` than on the mutex; at 16 and 28 it wasn't. A deque with a batch push and a steal of half in one CAS
(as tokio's) would be worth measuring again; libratev's has neither.
