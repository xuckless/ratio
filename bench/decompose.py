#!/usr/bin/env python3
"""Where a 1-worker echo server's core goes, per MB echoed: user, system and interrupt time.

    python3 bench/decompose.py DIR ROUNDS CONNSxSIZE NAME=BINARY[:ARG...] ...
    e.g. python3 bench/decompose.py $S 5 64x16384 epoll=epoll_echo:1 ring=uring_proto:e driver=driver_echo:le

DIR holds the servers, echo_load and syscount.so (bench/syscount.c). Every server starts at
once, under syscount.so, on CPU 2 (ports PORT0, 8100 by default, and up); WARM seconds (38) of
every CPU spinning; then ROUNDS rounds, the servers in an order rotated by one each round, each
under `echo_load throughput` on CPUs 16-27 (8 threads, 2 s). Per MB echoed: `user` and `sys`
from /proc/PID/stat, `run` from /proc/PID/schedstat, `clock` perf's task-clock, and
`irq = clock - run`: the softirq and irq time spent on the server's core while it ran, which
/proc and schedstat leave out (loopback TCP runs the receiver's side in the sender's softirq).
Also user cycles and instructions (k), context switches, io_uring_enter calls and SQEs
(syscount), read+write calls, the server's iou-wrk threads, and echo_load's spread: the
most bytes one connection got echoed over the fewest (inf: one got none). Medians [min-max] at the end.
"""
import os, signal, socket, statistics, struct, subprocess, sys, time
D = sys.argv[1]; reps = int(sys.argv[2]); conns, size = map(int, sys.argv[3].split("x"))
variants = [a.split("=", 1) for a in sys.argv[4:]]
TICK = os.sysconf("SC_CLK_TCK"); WARM = int(os.environ.get("WARM", "38"))
port = int(os.environ.get("PORT0", "8100"))
def stat(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return int(f[11]) / TICK, int(f[12]) / TICK
def sched(pid):
    return int(open(f"/proc/{pid}/schedstat").read().split()[0]) / 1e6
def ctx(pid):
    t = 0
    for tid in os.listdir(f"/proc/{pid}/task"):
        for l in open(f"/proc/{pid}/task/{tid}/status"):
            if "ctxt_switches" in l: t += int(l.split()[1])
    return t
def counts(path):
    b = open(path, "rb").read(80); return struct.unpack("<10Q", b)
def start(name, spec, port):
    b, *args = spec.split(":")
    env = dict(os.environ, SHIM_OUT=f"{D}/cnt-{name}", LD_PRELOAD=f"{D}/syscount.so")
    p = subprocess.Popen(["taskset", "-c", "2", f"{D}/{b}", str(port), *args], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(200):
        try: socket.create_connection(("127.0.0.1", port)).close(); return p
        except OSError: time.sleep(0.05)
    sys.exit(name + " no listen")
def warm():
    n = os.cpu_count(); sp = [subprocess.Popen(["taskset", "-c", str(c), "sh", "-c", "while :; do :; done"]) for c in range(n)]
    time.sleep(WARM)
    for s in sp: s.kill(); s.wait()
servers = {}
for n, spec in variants:
    servers[n] = (start(n, spec, port), port); port += 1
rows = {n: [] for n, _ in variants}
pf = f"{D}/perf-{os.getpid()}.csv"
try:
    warm()
    for r in range(reps):
        names = [n for n, _ in variants]; order = names[r % len(names):] + names[:r % len(names)]
        for n in order:
            proc, p = servers[n]
            perf = subprocess.Popen(["perf", "stat", "-x,", "-o", pf, "-e", "task-clock,cycles:u,instructions:u,context-switches", "-p", str(proc.pid)])
            time.sleep(0.3)
            u0, s0 = stat(proc.pid); c0 = counts(f"{D}/cnt-{n}"); x0 = ctx(proc.pid); e0 = sched(proc.pid)
            load = subprocess.Popen(["taskset", "-c", "16-27", f"{D}/echo_load", "throughput", str(p), str(conns), str(size), "8", "2"],
                                    env=dict(os.environ, ECHO_QUICKACK="0"), stdout=subprocess.PIPE, text=True)
            time.sleep(1.2)
            wrk = sum(1 for t in os.listdir(f"/proc/{proc.pid}/task") if open(f"/proc/{proc.pid}/task/{t}/comm").read().startswith("iou-wrk"))
            out = load.communicate()[0]
            u1, s1 = stat(proc.pid); c1 = counts(f"{D}/cnt-{n}"); x1 = ctx(proc.pid); e1 = sched(proc.pid)
            perf.send_signal(signal.SIGINT); perf.wait()
            ev = {}
            for line in open(pf):
                f = line.strip().split(",")
                if len(f) > 2 and f[0][:1].isdigit():
                    k = f[2].split("/")[1] if "/" in f[2] else f[2].split(":")[0]; ev[k] = ev.get(k, 0) + float(f[0])
            # The deltas cover echo_load's whole run, its 0.5 s warm-up and 2 s window.
            v = out.split(); mbps = float(v[3]) if len(v) > 3 else 0; mb = mbps * 2.5
            if not mb: print(n, r, "moved nothing", flush=True); continue
            d = [b - a for a, b in zip(c0, c1)]
            row = dict(MBps=mbps, user=(u1-u0)*1000/mb, sys=(s1-s0)*1000/mb, clock=ev.get("task-clock",0)/mb, run=(e1-e0)/mb, irq=ev.get("task-clock",0)/mb-(e1-e0)/mb,
                       ucyc=ev.get("cycles",0)/mb/1e3, uins=ev.get("instructions",0)/mb/1e3, cs=(x1-x0)/mb,
                       enter=d[0]/mb, sqe=d[3]/mb, rw=(d[4]+d[5])/mb, wrk=wrk, spread=float(v[8]))
            rows[n].append(row)
            print(n, r, " ".join(f"{k}={v:.4g}" for k, v in row.items()), flush=True)
            time.sleep(0.3)
finally:
    for proc, _ in servers.values(): proc.kill(); proc.wait()
    if os.path.exists(pf): os.remove(pf)
print(f"\n{conns}x{size}  median [min-max] per MB")
keys = ["MBps", "user", "sys", "run", "irq", "clock", "ucyc", "uins", "cs", "enter", "sqe", "rw", "wrk", "spread"]
for n, _ in variants:
    g = rows[n]
    print(f"{n:10} " + "  ".join(f"{k} {statistics.median([x[k] for x in g]):.4g} [{min(x[k] for x in g):.3g}-{max(x[k] for x in g):.3g}]" for k in keys))
