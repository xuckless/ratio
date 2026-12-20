#!/usr/bin/env python3
"""Thread-per-core against work stealing: ratio's ws, tpc and hybrid modes against tokio, monoio,
glommio and epoll, on echo, proxy and HTTP, idle and under CPU noise and skewed load.

    python3 bench/tpc.py DIR [ROUNDS] > bench/results-tpc.csv

DIR holds the servers (ratio_echo, ratio_proxy, ratio_http, tokio_*, monoio_*, glommio_*,
epoll_echo) and the clients (echo_load, http_load, spin); see README.md, "Reproduce". A server
row whose binary is missing from DIR is skipped with a note, not an error. Every server takes
PORT WORKERS MODE [UPSTREAM] and gets WORKERS = the number of its CPUs (CPUS below).

Workloads: echo and proxy run echo_load's throughput and latency modes (the proxy forwards to
an epoll_echo upstream on its own CPUs); http runs http_load (keep-alive, closed loop).
Conditions: idle; busy, with `spin` busy-looping on CPUS["busy"], a fixed part of the server's
CPUs; skew, http only (echo_load has no skew option): the first HOT connections ask for
/work/WORK, a CPU-heavy request, the rest /plaintext, and cold_* percentiles cover only the
latter. Each workload × condition runs ROUNDS rounds, the server order rotated by the round,
each run on a freshly started server (killed by PID after). Ports 8200-8298, upstream 8299.

Per run: throughput (MB/s or requests/s), p50/p99/p999 µs (cold too for http), spread (most
over fewest messages or requests per connection), and the server's CPU time from /proc
(utime+stime over the client's run) as ms per MB or µs per request. CSV to stdout, medians
[min–max] to stderr. To run a subset, set TPC_SERVERS, TPC_WORKLOADS (echo, proxy, http) and
TPC_CONDITIONS (idle, busy, skew), each comma-separated.
"""
import os, signal, socket, statistics, subprocess, sys, tempfile, time

D = sys.argv[1]
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 5
SECONDS = 2
RUN = SECONDS + 0.5  # the clients' warm-up is loaded too, so the CPU time covers it
TICK = os.sysconf("SC_CLK_TCK")
# lscpu -e on this machine (i7-14700F): CPUs 0-15 are the 8 P-cores, two hyperthreads each
# (siblings 0-1, 2-3, ...), 16-27 the 12 E-cores (one thread each). The server gets 4 whole
# P-cores, the proxy's upstream 2 more P-cores, the load generators the E-cores, so nothing
# shares a core with the server. busy is the server's first P-core, both threads: CPU noise on
# a quarter of the server's CPUs, the case where a pinned shard can't move away. The first, not
# the last: ratio's hybrid puts its shards on the first CPUs and its pool on the last, and noise
# on the pool alone would flatter it.
CPUS = {"server": "0-7", "upstream": "8-11", "load": "16-27", "busy": "0-1"}
HOT, WORK = 2, 1000  # skew: 2 of the 256 http connections ask for /work/1000 (0.8 ms of CPU each)


def count(cpus):
    return sum(int(r.split("-")[-1]) - int(r.split("-")[0]) + 1 for r in cpus.split(","))


WORKERS = count(CPUS["server"])
THREADS = str(count(CPUS["load"]))
# name: (binary in DIR, args template, env). {wl} is the workload's server kind (echo, proxy,
# http); {up} the proxy's upstream port, empty for the others. A missing binary skips the row.
SERVERS = {
    "ratio-ws": ("ratio_{wl}", "{port} {w} ws {up}", {"RATIO_BACKEND": "uring"}),
    "ratio-tpc": ("ratio_{wl}", "{port} {w} tpc {up}", {"RATIO_BACKEND": "uring"}),
    "ratio-hybrid": ("ratio_{wl}", "{port} {w} hybrid {up}", {"RATIO_BACKEND": "uring"}),
    "tokio-mt": ("tokio_{wl}", "{port} {w} mt {up}", {}),
    "tokio-tpc": ("tokio_{wl}", "{port} {w} tpc {up}", {}),
    "monoio": ("monoio_{wl}", "{port} {w} tpc {up}", {}),
    "glommio": ("glommio_{wl}", "{port} {w} tpc {up}", {}),
    "epoll": ("epoll_{wl}", "{port} {w}", {}),  # echo only: there is no epoll_proxy or epoll_http
}
# Output fields of each client: name -> index in its one-line output.
ECHO_TPUT = {"tput": 3, "spread": 8}
ECHO_LAT = {"tput": 3, "p50": 5, "p99": 6, "p999": 9, "spread": 8}
HTTP = {"tput": 1, "p50": 2, "p99": 3, "p999": 4, "cold_p50": 5, "cold_p99": 6, "cold_p999": 7, "spread": 8}
FIELDS = ["tput", "p50", "p99", "p999", "cold_p50", "cold_p99", "cold_p999", "spread"]
LOAD = "echo_load {mode} {port} 64 16384 {t} {s}"
# name: (server kind, client command, client env, its output fields, unit, CPU unit and scale).
# {hot} is where a skew condition's HOT WORK go; a workload without it skips skew.
WORKLOADS = {
    "echo-tput": ("echo", LOAD.replace("{mode}", "throughput"), {}, ECHO_TPUT, "MBps", "ms_per_MB", 1e3),
    "echo-lat": ("echo", LOAD.replace("{mode}", "latency"), {"ECHO_QUICKACK": "1"}, ECHO_LAT, "MBps", "ms_per_MB", 1e3),
    "proxy-tput": ("proxy", LOAD.replace("{mode}", "throughput"), {}, ECHO_TPUT, "MBps", "ms_per_MB", 1e3),
    "proxy-lat": ("proxy", LOAD.replace("{mode}", "latency"), {"ECHO_QUICKACK": "1"}, ECHO_LAT, "MBps", "ms_per_MB", 1e3),
    "http": ("http", "http_load {port} 256 {t} {s} {hot}", {}, HTTP, "rps", "us_per_req", 1e6),
}
# name: (CPUs to spin on during the run, or None; HOT WORK for http_load, or empty).
CONDITIONS = {"idle": (None, ""), "busy": (CPUS["busy"], ""), "skew": (None, f"{HOT} {WORK}")}
for var, table in (("TPC_SERVERS", SERVERS), ("TPC_CONDITIONS", CONDITIONS)):
    if os.environ.get(var):
        keep = os.environ[var].split(",")
        for n in [n for n in table if n not in keep]:
            del table[n]
if os.environ.get("TPC_WORKLOADS"):
    keep = os.environ["TPC_WORKLOADS"].split(",")
    WORKLOADS = {n: w for n, w in WORKLOADS.items() if w[0] in keep or n in keep}
UPSTREAM = 8299


def cpu_seconds(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / TICK


def start(cpus, argv, env, port):
    """Starts argv on cpus and waits until it listens on port; None if it exits or never does."""
    err = tempfile.TemporaryFile()  # a file, not a pipe: a chatty server can't fill it and stall
    p = subprocess.Popen(["taskset", "-c", cpus, *argv], stdout=subprocess.DEVNULL, stderr=err,
                         env=dict(os.environ, **env))
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port)).close()
            return p
        except OSError:
            if p.poll() is not None:
                break
            time.sleep(0.05)
    stop(p)
    err.seek(0)
    print(f"  {' '.join(argv)}: didn't listen on {port}: {err.read().decode().strip()[-300:]}", file=sys.stderr)
    return None


def stop(p):
    if p.poll() is None:
        os.kill(p.pid, signal.SIGKILL)
    p.wait()


def cell(vals, fmt):
    return f"{fmt(statistics.median(vals))} [{fmt(min(vals))}–{fmt(max(vals))}]"


cols = ["server", "workload", "condition", "round", "unit", *FIELDS, "server_cpu_s", "cpu_unit", "cpu_per_unit"]
print(",".join(cols), flush=True)
rows, failed, skipped = [], 0, set()
port = 8200
upstream = start(CPUS["upstream"], [f"{D}/epoll_echo", str(UPSTREAM), str(count(CPUS["upstream"]))], {}, UPSTREAM)
if upstream is None:
    sys.exit("the proxy's upstream epoll_echo didn't start")
try:
    for wl, (kind, client, cenv, fields, unit, cpu_unit, scale) in WORKLOADS.items():
        for cond, (spin_cpus, hot) in CONDITIONS.items():
            if hot and "{hot}" not in client:
                continue
            names = []
            for n, (binary, _, _) in SERVERS.items():
                path = f"{D}/{binary.format(wl=kind)}"
                if os.path.exists(path):
                    names.append(n)
                elif (n, kind) not in skipped:
                    skipped.add((n, kind))
                    print(f"skip {n} on {kind}: no {path}", file=sys.stderr)
            for r in range(ROUNDS):
                for n in names[r % len(names):] + names[:r % len(names)]:
                    binary, args, env = SERVERS[n]
                    port = 8200 + (port - 8200 + 1) % 99
                    argv = [f"{D}/{binary.format(wl=kind)}",
                            *args.format(port=port, w=WORKERS, up=UPSTREAM if kind == "proxy" else "").split()]
                    server = start(CPUS["server"], argv, env, port)
                    if server is None:
                        failed += 1
                        continue
                    spin = spin_cpus and subprocess.Popen([f"{D}/spin", spin_cpus, str(int(RUN) + 5)])
                    time.sleep(0.2)
                    before = cpu_seconds(server.pid)
                    cmd = client.format(port=port, t=THREADS, s=SECONDS, hot=hot).split()
                    out = subprocess.run(["taskset", "-c", CPUS["load"], f"{D}/{cmd[0]}", *cmd[1:]],
                                         env=dict(os.environ, **cenv), capture_output=True, text=True, timeout=120)
                    used = cpu_seconds(server.pid) - before
                    if spin:
                        stop(spin)
                    stop(server)
                    if out.returncode != 0:
                        failed += 1
                        print(f"  FAIL {n} {wl} {cond}: {out.stderr.strip()}", file=sys.stderr)
                        continue
                    v = out.stdout.split()
                    got = {f: float(v[i]) for f, i in fields.items()}
                    per = used * scale / (got["tput"] * RUN) if got["tput"] else float("inf")
                    row = [n, wl, cond, r, unit, *[got.get(f, "") for f in FIELDS], round(used, 3), cpu_unit, round(per, 4)]
                    rows.append(row)
                    print(",".join(map(str, row)), flush=True)
                    time.sleep(0.3)
finally:
    stop(upstream)

for wl, (_, _, _, fields, unit, cpu_unit, _) in WORKLOADS.items():
    for cond in CONDITIONS:
        block = [x for x in rows if x[1:3] == [wl, cond]]
        if not block:
            continue
        print(f"\n{wl} {cond} ({WORKERS} workers on CPUs {CPUS['server']})", file=sys.stderr)
        for n in SERVERS:
            got = [x for x in block if x[0] == n]
            if not got:
                continue
            g = {c: [float(x[cols.index(c)]) for x in got] for c in [*fields, "cpu_per_unit"]}
            lat = "/".join(f"{statistics.median(g[f]):.0f}" for f in ("p50", "p99", "p999") if f in g)
            cold = "/".join(f"{statistics.median(g[f]):.0f}" for f in ("cold_p50", "cold_p99", "cold_p999") if f in g)
            print(f"  {n:12} {unit} {cell(g['tput'], lambda a: f'{a:.0f}')}"
                  + (f"  p50/p99/p999 {lat}" if lat else "") + (f"  cold {cold}" if cold else "")
                  + f"  {cpu_unit} {cell(g['cpu_per_unit'], lambda a: f'{a:.3f}')}"
                  + f"  spread {cell(g['spread'], lambda a: f'{a:.2f}')}", file=sys.stderr)
if failed:
    sys.exit(f"{failed} runs failed (above)")
