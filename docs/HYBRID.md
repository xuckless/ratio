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
| where it queues, woken on its own worker | the worker's run queue (a lock-free deque, "Run queue order"), and if the queue can spare it, a `wake_one` | the worker's `pinned` deque, a `RefCell` only its thread touches: no lock, no wake |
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

## Run queue order

Each worker's run queue is libratev's lock-free deque of ids (`ratev_deque`, `src/sys.rt` `Deque`), the ids naming
slots of a per-worker table that holds the tasks (`src/runtime.rt` `RunQueue`); a full deque sends the task to the
injector, and every call's outcome is a row of `lifecycle::deque_next`. Two orders were built on it and measured:

- **A, newest first** (Chase–Lev as written, tokio's request): the owner pops the task it pushed last; thieves
  steal the oldest. The task a run's ops woke at once is pushed last, so it runs next, with no bound.
- **B, oldest first plus a front slot** (tokio's actual design, and ratio's order before the deque): owner and
  thieves alike take the oldest (a steal, one CAS); the task a run's ops woke at once goes in a one-task slot only
  its worker sees, at most `FRONT_RUNS` (4) runs in a row, as tokio's LIFO slot stops after 3.

`tpc.py bin 5` with a copy of its server table listing each variant in ws, tpc and hybrid mode (and the mutex
queue, 956d186, built alike), interleaved round by round: every run in `bench/results-deque.csv`. Medians, 8
workers on CPUs 0–7, the machine at load 3–4. Work stealing (ws), where the run queue is busiest:

| workload | mutex | A, newest first | B, oldest first + slot |
|---|---|---|---|
| echo-tput idle, MB/s · ms/MB · spread | 8907 · 0.736 · 1.20 | 8818 · 0.759 · 1.28 | 8953 · 0.732 · 1.25 |
| echo-tput busy | 7946 · 0.605 · 1.24 | 7726 · 0.631 · 1.39 | 7907 · 0.608 · 1.29 |
| proxy-tput idle | 3762 · 1.364 · 2.49 | 3768 · 1.416 · 3.51 | 3715 · 1.373 · 2.68 |
| http idle, req/s · p99/p999 µs · µs/req | 764k · 675/881 · 6.66 | 751k · 813/1441 · 6.82 | 752k · 697/875 · 6.80 |
| http busy | 645k · 3300/5796 · 5.72 | 639k · 3350/5756 · 5.81 | 635k · 3432/5620 · 5.85 |
| http skew | 659k · 1510/1692 · 8.40 | 648k · 1505/1742 · 8.61 | 650k · 1509/1713 · 8.57 |

In tpc and hybrid mode the three are within noise of each other (a connection there is a pinned task, which never
uses the deque), the deque a little ahead in hybrid (echo-tput idle 9130 mutex, 9245 A, 9253 B MB/s).

**Kept: B.** Against A it has the better tail (http idle p999 875 against 1441 µs), the fairer spread under
load (echo busy 1.29 against 1.39, proxy 2.68 against 3.51) and less CPU per MB in every ws throughput row:
newest first is THROUGHPUT_NERFS #23's unbounded depth-first order again, which the cap of 4 was there to stop.
Against the mutex queue neither wins in ws: within 1–2.5%, B's CPU per request 2% higher on http. At 8 workers the
mutex was rarely contended, and the deque's push and steal plus the slot's own uncontended lock cost about what
one lock pair did. What the deque buys is that a thief never blocks an owner (libratev's `deque_bench`: the owner
keeps 5–20 times a locked ring's rate under 1–7 thieves), which these workloads, with stealing rare, don't reach.
The owner's newest-first pop isn't bound at all, so its axiom isn't assumed.
