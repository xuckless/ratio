#!/usr/bin/env python3
"""ratio vs epoll vs tokio vs monoio, interleaved in one session.

    python3 bench/compare.py DIR [ROUNDS] > bench/results-compare.csv

DIR holds ratio_echo, epoll_echo, tokio_echo, monoio_echo and echo_load (see
README.md, "Reproduce"). Each point runs ROUNDS rounds; round r runs the four
servers in order rotated by r, so a slow drift in clock state hits all four.
Servers are started here and killed by PID. Ports 7500-7599.
"""
import glob, os, signal, socket, statistics, subprocess, sys, threading, time

D = sys.argv[1]
reps = int(sys.argv[2]) if len(sys.argv) > 2 else 5
cores = os.cpu_count()
SECONDS = "2"
RUN = 2.5
TICK = os.sysconf("SC_CLK_TCK")
PLACEMENT = {1: ("2", "16-27"), cores: (f"0-{cores - 1}", f"0-{cores - 1}")}
POINTS = [("throughput", 64, 16384), ("throughput", 512, 204800), ("latency", 64, 16384)]
NAMES = ["ratio", "epoll", "tokio", "monoio"]


def argv(name, port, workers):
    if name == "ratio":
        return [f"{D}/ratio_echo", str(port)]
    return [f"{D}/{name}_echo", str(port), str(workers)]


def cpu_seconds(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / TICK


def freqs():
    v = [int(open(p).read()) for p in sorted(glob.glob("/sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq"))]
    return v


def temp():
    return int(open("/sys/class/thermal/thermal_zone1/temp").read()) // 1000


def start(name, workers, port):
    p = subprocess.Popen(["taskset", "-c", PLACEMENT[workers][0], *argv(name, port, workers)],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port)).close()
            return p
        except OSError:
            time.sleep(0.05)
    sys.exit(f"{name} didn't listen on {port}")


print("server,workers,mode,conns,size,round,MBps,msgs,p50_us,p99_us,client_cores,server_cores,freq_srv_mhz,freq_max_mhz,pkg_c", flush=True)
port = 7500
started = []
try:
    for workers in PLACEMENT:
        servers = {}
        for n in NAMES:
            servers[n] = (start(n, workers, port), port)
            started.append(servers[n][0])
            port += 1
        for mode, conns, size in POINTS:
            env = dict(os.environ, ECHO_QUICKACK="1" if mode == "latency" else "0")
            for r in range(reps):
                order = NAMES[r % 4:] + NAMES[:r % 4]
                for n in order:
                    proc, p = servers[n]
                    before = cpu_seconds(proc.pid)
                    sample = {}
                    t = threading.Timer(1.5, lambda: sample.update(f=freqs(), t=temp()))
                    t.start()
                    out = subprocess.run(["taskset", "-c", PLACEMENT[workers][1], f"{D}/echo_load", mode, str(p),
                                          str(conns), str(size), "8", SECONDS], env=env,
                                         capture_output=True, text=True, timeout=120)
                    t.join()
                    if out.returncode != 0:
                        sys.exit(f"{n} {mode} {conns} {size}: {out.stderr}")
                    used = (cpu_seconds(proc.pid) - before) / RUN
                    v = out.stdout.split()
                    f = sample["f"]
                    fsrv = f[2] if workers == 1 else statistics.mean(f)
                    row = [n, workers, mode, conns, size, r, *v[3:7], round(float(v[7]) / RUN, 2), round(used, 2),
                           round(fsrv / 1000), round(max(f) / 1000), sample["t"]]
                    print(",".join(map(str, row)), flush=True)
                    time.sleep(0.3)
        for proc, _ in servers.values():
            os.kill(proc.pid, signal.SIGKILL)
            proc.wait()
finally:
    for proc in started:
        if proc.poll() is None:
            os.kill(proc.pid, signal.SIGKILL)
