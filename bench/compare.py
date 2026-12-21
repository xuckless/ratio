#!/usr/bin/env python3
"""ratio (copying and lease) vs epoll vs tokio vs monoio vs the C driver, interleaved in one session.

    python3 bench/compare.py DIR [ROUNDS] > bench/results-compare.csv

DIR holds ratio_echo, epoll_echo, tokio_echo, monoio_echo, driver_echo and echo_load (see
README.md, "Reproduce"). Each point is a block: WARM seconds of every CPU spinning (the package
drops to its sustained power after about 28 s), then ROUNDS rounds; round r runs the servers in
an order rotated by r, so a slow drift in clock state hits all of them. driver_echo has one
thread, so it runs only at 1 worker. epoll-r1 and epoll-r4 are epoll capped at 1 or 4 reads per
readiness event, fair baselines. Each run also records echo_load's spread (fairness). Each run's server CPU is read from /proc and from
`perf stat -p` (task-clock, user cycles). Servers are started here and killed by PID. Ports
8100-8149. A summary of medians goes to stderr. ratio-epoll and driver-epoll are ratio and the
driver echo on the driver's epoll backend (RATEV_BACKEND=epoll). To run a subset, set
COMPARE_SERVERS (names, comma-separated), COMPARE_WORKERS (1 or all) and COMPARE_MODES
(throughput, latency).
"""
import glob, os, signal, socket, statistics, subprocess, sys, threading, time

D = sys.argv[1]
reps = int(sys.argv[2]) if len(sys.argv) > 2 else 5
cores = os.cpu_count()
SECONDS = "2"
RUN = 2.5
WARM = 40
TICK = os.sysconf("SC_CLK_TCK")
PLACEMENT = {1: ("2", "16-27"), cores: (f"0-{cores - 1}", f"0-{cores - 1}")}
POINTS = [("throughput", 64, 16384), ("throughput", 512, 204800), ("latency", 64, 16384)]
# name: (binary, extra args, runs with many workers)
SERVERS = {
    "ratio": ("ratio_echo", [], True),
    "lease": ("ratio_echo", ["lease"], True),
    "epoll": ("epoll_echo", ["{w}"], True),
    # Fair epoll: at most 1 or 4 reads per readiness event, then round-robin.
    "epoll-r1": ("epoll_echo", ["{w}", "1"], True),
    "epoll-r4": ("epoll_echo", ["{w}", "4"], True),
    "tokio": ("tokio_echo", ["{w}"], True),
    "monoio": ("monoio_echo", ["{w}"], True),
    "driver": ("driver_echo", ["l"], False),
    "ratio-epoll": ("ratio_echo", [], True),
    "driver-epoll": ("driver_echo", ["l"], False),
}
# Servers run with RATEV_BACKEND=epoll: the driver's epoll backend instead of io_uring.
EPOLL_BACKEND = {"ratio-epoll", "driver-epoll"}
if os.environ.get("COMPARE_SERVERS"):
    SERVERS = {n: SERVERS[n] for n in os.environ["COMPARE_SERVERS"].split(",")}
if os.environ.get("COMPARE_WORKERS"):
    PLACEMENT = {k: v for k, v in PLACEMENT.items() if (k == 1) == (os.environ["COMPARE_WORKERS"] == "1")}
if os.environ.get("COMPARE_MODES"):
    POINTS = [p for p in POINTS if p[0] in os.environ["COMPARE_MODES"].split(",")]


def cpu_seconds(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / TICK


def freqs():
    return [int(open(p).read()) for p in sorted(glob.glob("/sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq"))]


def temp():
    return int(open("/sys/class/thermal/thermal_zone1/temp").read()) // 1000


def start(name, workers, port):
    binary, extra, _ = SERVERS[name]
    p = subprocess.Popen(["taskset", "-c", PLACEMENT[workers][0], f"{D}/{binary}", str(port),
                          *[a.format(w=workers) for a in extra]],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         env=dict(os.environ, RATEV_BACKEND="epoll" if name in EPOLL_BACKEND else "uring"))
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port)).close()
            return p
        except OSError:
            time.sleep(0.05)
    sys.exit(f"{name} didn't listen on {port}")


def warm():
    spin = [subprocess.Popen(["taskset", "-c", str(c), "sh", "-c", "while :; do :; done"]) for c in range(cores)]
    time.sleep(WARM)
    for s in spin:
        s.kill()
        s.wait()


def perf_read(path):
    clock = cycles = 0.0
    for line in open(path):
        f = line.strip().split(",")
        if len(f) > 2 and f[0][:1].isdigit():
            clock += float(f[0]) if f[2].startswith("task-clock") else 0
            cycles += float(f[0]) if "cycles" in f[2] else 0
    return clock, cycles


print("server,workers,mode,conns,size,round,MBps,msgs,p50_us,p99_us,client_cores,server_cores,"
      "perf_cpu_ms,cpu_ms_MB,ucyc_k_MB,freq_srv_mhz,freq_max_mhz,pkg_c,spread", flush=True)
rows = []
port = 8100
started = []
perf_out = f"{D}/perf-{os.getpid()}.csv"
try:
    for workers in PLACEMENT:
        names = [n for n, (_, _, many) in SERVERS.items() if workers == 1 or many]
        servers = {}
        for n in names:
            servers[n] = (start(n, workers, port), port)
            started.append(servers[n][0])
            port += 1
        for mode, conns, size in POINTS:
            env = dict(os.environ, ECHO_QUICKACK="1" if mode == "latency" else "0")
            warm()
            for r in range(reps):
                order = names[r % len(names):] + names[:r % len(names)]
                for n in order:
                    proc, p = servers[n]
                    perf = subprocess.Popen(["perf", "stat", "-x,", "-o", perf_out, "-e", "task-clock,cycles:u",
                                             "-p", str(proc.pid)])
                    time.sleep(0.2)
                    before = cpu_seconds(proc.pid)
                    sample = {}
                    t = threading.Timer(1.5, lambda: sample.update(f=freqs(), t=temp()))
                    t.start()
                    out = subprocess.run(["taskset", "-c", PLACEMENT[workers][1], f"{D}/echo_load", mode, str(p),
                                          str(conns), str(size), "8", SECONDS], env=env,
                                         capture_output=True, text=True, timeout=120)
                    t.join()
                    used = (cpu_seconds(proc.pid) - before) / RUN
                    perf.send_signal(signal.SIGINT)
                    perf.wait()
                    if out.returncode != 0:
                        sys.exit(f"{n} {mode} {conns} {size}: {out.stderr}")
                    clock, cycles = perf_read(perf_out)
                    v = out.stdout.split()
                    mb = float(v[3]) * RUN
                    f = sample["f"]
                    fsrv = f[2] if workers == 1 else statistics.mean(f)
                    row = [n, workers, mode, conns, size, r, *v[3:7], round(float(v[7]) / RUN, 2), round(used, 2),
                           round(clock), round(clock / mb, 4), round(cycles / mb / 1000, 1),
                           round(fsrv / 1000), round(max(f) / 1000), sample["t"], float(v[8])]
                    rows.append(row)
                    print(",".join(map(str, row)), flush=True)
                    time.sleep(0.3)
        for proc, _ in servers.values():
            os.kill(proc.pid, signal.SIGKILL)
            proc.wait()
finally:
    for proc in started:
        if proc.poll() is None:
            os.kill(proc.pid, signal.SIGKILL)
    if os.path.exists(perf_out):
        os.remove(perf_out)


def cell(vals, fmt):
    return f"{fmt(statistics.median(vals))} [{fmt(min(vals))}–{fmt(max(vals))}]"


for workers in PLACEMENT:
    for mode, conns, size in POINTS:
        print(f"\n{workers} w {mode} {conns}x{size}", file=sys.stderr)
        for n in SERVERS:
            got = [x for x in rows if x[:5] == [n, workers, mode, conns, size]]
            if not got:
                continue
            col = {"MBps": 6, "p50": 8, "p99": 9, "cpu_ms_MB": 13, "ucyc_k_MB": 14, "spread": 18}
            g = {k: [float(x[i]) for x in got] for k, i in col.items()}
            print(f"  {n:7} MB/s {cell(g['MBps'], lambda a: f'{a:.0f}')}  p50/p99 {statistics.median(g['p50']):.0f}/"
                  f"{statistics.median(g['p99']):.0f}  ms/MB {cell(g['cpu_ms_MB'], lambda a: f'{a:.3f}')}  "
                  f"ucyc k/MB {statistics.median(g['ucyc_k_MB']):.0f}  spread {cell(g['spread'], lambda a: f'{a:.2f}')}", file=sys.stderr)
