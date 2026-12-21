#!/usr/bin/env python3
"""The scheduler alone (bench/ratio_sched): builds of ratio against each other, no sockets.

    python3 bench/sched.py ROUNDS NAME=BINARY [NAME=BINARY ...] > results.csv

Each load at each worker count runs ROUNDS rounds, the builds' order rotated by the round, every
run a fresh process pinned to as many CPUs as workers. Per run: units per ms, the time of one run
of the load (p50 and p99, µs), CPU ns per unit (user + system, of the whole process, its start and
stop included), and the machine's load average before it. CSV to stdout, medians [min–max] to stderr. SCHED_LOADS, SCHED_WORKERS pick a subset.
"""
import os, statistics, subprocess, sys

SECONDS = 1
ROUNDS = int(sys.argv[1])
BUILDS = dict(arg.split("=", 1) for arg in sys.argv[2:])
LOADS = os.environ.get("SCHED_LOADS", "spawn_many,yield_many,ping_pong,chained_spawn").split(",")
WORKERS = [int(w) for w in os.environ.get("SCHED_WORKERS", "8,16,28").split(",")]
COLS = ["units_per_ms", "p50_us", "p99_us", "cpu_ns_per_unit"]


def run(binary, load, workers):
    p = subprocess.Popen(["taskset", "-c", f"0-{workers - 1}", binary, load, str(workers), str(SECONDS)],
                         stdout=subprocess.PIPE, text=True)
    out = p.stdout.read().split()
    _, status, use = os.wait4(p.pid, 0)
    if status:
        sys.exit(f"{binary} {load} {workers}: exit status {status}")
    units, runs, p50, p99 = int(out[2]), int(out[3]), float(out[4]), float(out[5])
    return units / p50 * 1e3, p50, p99, (use.ru_utime + use.ru_stime) * 1e9 / (units * runs)


print(",".join(["build", "load", "workers", "round", *COLS, "loadavg"]), flush=True)
rows = {}
names = list(BUILDS)
for workers in WORKERS:
    for load in LOADS:
        for r in range(ROUNDS):
            for n in names[r % len(names):] + names[:r % len(names)]:
                before = os.getloadavg()[0]
                got = run(BUILDS[n], load, workers)
                rows.setdefault((load, workers, n), []).append(got)
                print(",".join(map(str, [n, load, workers, r, *(round(v, 2) for v in got), round(before, 2)])), flush=True)
for (load, workers, n), got in rows.items():
    cells = (f"{c} {statistics.median(v):.1f} [{min(v):.1f}–{max(v):.1f}]" for c, v in zip(COLS, zip(*got)))
    print(f"{load:14} {workers:2} {n:8} " + "  ".join(cells), file=sys.stderr)
