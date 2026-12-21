#!/usr/bin/env python3
"""Where a server's CPU goes, per MB echoed or per HTTP request: user, system and interrupt time.

    python3 bench/decompose.py DIR ROUNDS WORKLOAD NAME=BINARY[:ARG...][%VAR=VALUE...] ...
    e.g. python3 bench/decompose.py $S 5 64x16384 epoll=epoll_echo:1 ring=uring_proto:e driver=driver_echo:le
         CPUS=0-7 python3 bench/decompose.py $S 5 http256 ratio=ratio_http:8:tpc tokio=tokio_http:8:tpc
         ... ring=ratio_http:8:tpc nofd=ratio_http:8:tpc%RATIO_URING_OFF=ring_fd   (a server's own env)

WORKLOAD is CONNSxSIZE, `echo_load throughput` with CONNS connections of SIZE-byte messages
(8 threads), per MB; or httpCONNS, `http_load` over CONNS keep-alive connections (12
threads), per request. DIR holds the servers, the client and syscount.so (bench/syscount.c).
Every server starts at once, under syscount.so, on CPUS (default 2; ports PORT0, 8100 by
default, and up); WARM seconds (38) of every CPU spinning; then ROUNDS rounds, the servers in
an order rotated by one each round, each under the client on CPUs 16-27 for 2 s. Per unit:
`user` and `sys` from /proc/PID/stat, `run` from schedstat (all threads), `clock` perf's
task-clock, and `irq = clock - run`: the softirq and irq time spent on the server's cores while
it ran, which /proc and schedstat leave out (loopback TCP runs the receiver's side in the
sender's softirq). Times in ms per MB, or µs per request. Also user cycles and instructions (k),
context switches, io_uring_enter calls and SQEs, read+write+send+recv calls, epoll_wait calls
and every other syscall made through glibc's syscall() (futex, mostly) (syscount), the
server's iou-wrk threads, and the client's spread: the most one connection got over the fewest
(inf: one got none). Medians [min-max] at the end.
"""
import os, signal, socket, statistics, struct, subprocess, sys, time
D = sys.argv[1]; reps = int(sys.argv[2]); WL = sys.argv[3]; CPUS = os.environ.get("CPUS", "2")
# workload -> (client argv after its port, unit scale: MB/s or requests/s into units, time per unit in ms or µs)
HTTP = WL.startswith("http")
CLIENT = (["http_load"], [WL[4:], "12", "2"]) if HTTP else (["echo_load", "throughput"], [*WL.split("x"), "8", "2"])
TPUT, SPREAD = (1, 8) if HTTP else (3, 8)
SCALE = 1e6 if HTTP else 1e3
variants = [a.split("=", 1) for a in sys.argv[4:]]
TICK = os.sysconf("SC_CLK_TCK"); WARM = int(os.environ.get("WARM", "38"))
port = int(os.environ.get("PORT0", "8100"))
def stat(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return int(f[11]) / TICK, int(f[12]) / TICK
def sched(pid):
    return sum(int(open(f"/proc/{pid}/task/{t}/schedstat").read().split()[0]) for t in os.listdir(f"/proc/{pid}/task")) / 1e9
def ctx(pid):
    t = 0
    for tid in os.listdir(f"/proc/{pid}/task"):
        for l in open(f"/proc/{pid}/task/{tid}/status"):
            if "ctxt_switches" in l: t += int(l.split()[1])
    return t
def counts(path):
    b = open(path, "rb").read(96); return struct.unpack("<12Q", b)
def start(name, spec, port):
    spec, *extra = spec.split("%")
    b, *args = spec.split(":")
    env = dict(os.environ, SHIM_OUT=f"{D}/cnt-{name}", LD_PRELOAD=f"{D}/syscount.so", **dict(e.split("=", 1) for e in extra))
    p = subprocess.Popen(["taskset", "-c", CPUS, f"{D}/{b}", str(port), *args], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
            load = subprocess.Popen(["taskset", "-c", "16-27", f"{D}/{CLIENT[0][0]}", *CLIENT[0][1:], str(p), *CLIENT[1]],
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
            # The deltas cover the client's whole run, its 0.5 s warm-up and 2 s window.
            v = out.split(); tput = float(v[TPUT]) if len(v) > TPUT else 0; mb = tput * 2.5
            if not mb: print(n, r, "moved nothing", flush=True); continue
            d = [b - a for a, b in zip(c0, c1)]
            clock = ev.get("task-clock", 0) / 1e3  # perf's ms, as seconds
            row = dict(tput=tput, user=(u1-u0)*SCALE/mb, sys=(s1-s0)*SCALE/mb, clock=clock*SCALE/mb, run=(e1-e0)*SCALE/mb, irq=(clock-(e1-e0))*SCALE/mb,
                       ucyc=ev.get("cycles",0)/mb/1e3, uins=ev.get("instructions",0)/mb/1e3, cs=(x1-x0)/mb,
                       enter=d[0]/mb, sqe=d[3]/mb, rw=sum(d[4:8])/mb, epoll=d[10]/mb, other=d[8]/mb, wrk=wrk, spread=float(v[SPREAD]))
            rows[n].append(row)
            print(n, r, " ".join(f"{k}={v:.4g}" for k, v in row.items()), flush=True)
            time.sleep(0.3)
finally:
    for proc, _ in servers.values(): proc.kill(); proc.wait()
    if os.path.exists(pf): os.remove(pf)
print(f"\n{WL} on CPUs {CPUS}  median [min-max] per {'request (µs)' if HTTP else 'MB (ms)'}")
keys = ["tput", "user", "sys", "run", "irq", "clock", "ucyc", "uins", "cs", "enter", "sqe", "rw", "epoll", "other", "wrk", "spread"]
for n, _ in variants:
    g = rows[n]
    print(f"{n:10} " + "  ".join(f"{k} {statistics.median([x[k] for x in g]):.4g} [{min(x[k] for x in g):.3g}-{max(x[k] for x in g):.3g}]" for k in keys))
