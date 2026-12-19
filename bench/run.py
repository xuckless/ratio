#!/usr/bin/env python3
"""Run the echo benchmark: ratio's examples/echo against bench/epoll_echo.

    python3 bench/run.py RATIO_ECHO EPOLL_ECHO ECHO_LOAD [REPS] > results.md

Writes every run to stdout as a CSV block, then the medians as Markdown tables.
Servers are started here and killed by PID. Ports 7150-7199.
"""
import os, signal, socket, statistics, subprocess, sys, time

ratio_bin, epoll_bin, load_bin = sys.argv[1:4]
reps = int(sys.argv[4]) if len(sys.argv) > 4 else 5
cores = os.cpu_count()
SECONDS = "2"
RUN = float(SECONDS) + 0.5  # with the client's warm-up
CLIENT_THREADS = "8"
# workers -> (server CPU set, client CPU set). With one worker the server owns one
# P-core thread and the client runs on the E-cores; with all cores they share.
PLACEMENT = {1: ("2", "16-27"), cores: (f"0-{cores - 1}", f"0-{cores - 1}")}
CONNS = [1, 64, 512]
SIZES = [64, 16384, 204800]
MODES = ["throughput", "latency"]
TICK = os.sysconf("SC_CLK_TCK")


def cpu_seconds(pid):
    # utime + stime of the whole process (all threads), fields 14 and 15
    fields = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / TICK


def start(name, workers, port):
    cpus = PLACEMENT[workers][0]
    argv = [ratio_bin, str(port)] if name == "ratio" else [epoll_bin, str(port), str(workers)]
    proc = subprocess.Popen(["taskset", "-c", cpus, *argv], stdout=subprocess.DEVNULL)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port)).close()
            return proc
        except OSError:
            time.sleep(0.05)
    sys.exit(f"{name} didn't listen on {port}")


rows = []
print("```csv\nserver,workers,mode,conns,size,MBps,msgs,p50_us,p99_us,client_cpu_s,server_cores")
port = 7150
for workers in PLACEMENT:
    servers = {}
    for name in ["ratio", "epoll"]:
        servers[name] = (start(name, workers, port), port)
        port += 1
    try:
        for mode in MODES:
            env = dict(os.environ, ECHO_QUICKACK="1" if mode == "latency" else "0")
            for conns in CONNS:
                for size in SIZES:
                    for rep in range(reps):
                        for name, (proc, p) in servers.items():
                            before = cpu_seconds(proc.pid)
                            out = subprocess.run(
                                ["taskset", "-c", PLACEMENT[workers][1], load_bin, mode, str(p),
                                 str(conns), str(size), CLIENT_THREADS, SECONDS],
                                env=env, capture_output=True, text=True, timeout=120)
                            if out.returncode != 0:
                                sys.exit(f"{name} {mode} {conns} {size}: {out.stderr}")
                            used = (cpu_seconds(proc.pid) - before) / RUN
                            vals = out.stdout.split()
                            row = [name, workers, mode, conns, size, *map(float, vals[3:8]), round(used, 2)]
                            rows.append(row)
                            print(",".join(map(str, row)), flush=True)
    finally:
        for proc, _ in servers.values():
            os.kill(proc.pid, signal.SIGKILL)
            proc.wait()
print("```\n")


def median(name, workers, mode, conns, size, col):
    return statistics.median(r[col] for r in rows if r[:5] == [name, workers, mode, conns, size])


for workers in PLACEMENT:
    print(f"### {workers} worker{'s' if workers > 1 else ''}\n")
    print("| conns | size | throughput MB/s ratio / epoll | ratio/epoll | server cores ratio / epoll | client cores ratio / epoll | latency p50 µs ratio / epoll | p99 µs ratio / epoll |")
    print("|---:|---:|---:|---:|---:|---:|---:|---:|")
    for conns in CONNS:
        for size in SIZES:
            m = lambda name, mode, col: median(name, workers, mode, conns, size, col)
            r, e = m("ratio", "throughput", 5), m("epoll", "throughput", 5)
            print(f"| {conns} | {size} | {r:.0f} / {e:.0f} | {r / e:.2f} | "
                  f"{m('ratio', 'throughput', 10):.2f} / {m('epoll', 'throughput', 10):.2f} | "
                  f"{m('ratio', 'throughput', 9) / RUN:.2f} / {m('epoll', 'throughput', 9) / RUN:.2f} | "
                  f"{m('ratio', 'latency', 7):.0f} / {m('epoll', 'latency', 7):.0f} | "
                  f"{m('ratio', 'latency', 8):.0f} / {m('epoll', 'latency', 8):.0f} |")
    print()
