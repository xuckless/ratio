// What the Rust bench servers share: arguments, the per-core thread launcher, the
// SO_REUSEPORT listener, and the HTTP responder with its CPU kernel. Each runtime crate
// (tokio_echo, monoio_echo, glommio_bench) adds only its own accept and I/O loops.
use std::net::TcpListener;

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Mode {
    Mt,
    Tpc,
}

const MODES: &[(&str, Mode)] = &[("mt", Mode::Mt), ("tpc", Mode::Tpc)];

pub struct Args {
    pub port: u16,
    pub workers: usize,
    pub mode: Mode,
    pub upstream: u16, // proxy only; 0 elsewhere
}

// PORT WORKERS [MODE [UPSTREAM]]; MODE defaults to mt so compare.py's two-argument calls work.
pub fn args() -> Args {
    let a: Vec<String> = std::env::args().collect();
    let mode = a.get(3).map_or("mt", |s| s.as_str());
    Args {
        port: a[1].parse().unwrap(),
        workers: a[2].parse().unwrap(),
        mode: MODES.iter().find(|m| m.0 == mode).unwrap_or_else(|| panic!("mode {mode}: mt or tpc")).1,
        upstream: a.get(4).map_or(0, |s| s.parse().unwrap()),
    }
}

// A blocking listener on 127.0.0.1:port with SO_REUSEPORT, so every per-core thread can
// bind its own and the kernel spreads connections over them.
pub fn listener(port: u16) -> TcpListener {
    use socket2::{Domain, Socket, Type};
    let s = Socket::new(Domain::IPV4, Type::STREAM, None).unwrap();
    s.set_reuse_address(true).unwrap();
    s.set_reuse_port(true).unwrap();
    s.bind(&std::net::SocketAddr::from(([127, 0, 0, 1], port)).into()).unwrap();
    s.listen(1024).unwrap();
    s.into()
}

// Runs `serve` on `workers` threads, thread i pinned to the i-th CPU of this process's
// affinity mask (taskset), each with its own SO_REUSEPORT listener. Returns when all exit.
pub fn per_core<F: Fn(TcpListener) + Send + Sync + 'static>(port: u16, workers: usize, serve: F) {
    let cpus = unsafe {
        let mut set: libc::cpu_set_t = std::mem::zeroed();
        assert_eq!(libc::sched_getaffinity(0, std::mem::size_of_val(&set), &mut set), 0);
        (0..libc::CPU_SETSIZE as usize).filter(|&c| libc::CPU_ISSET(c, &set)).collect::<Vec<_>>()
    };
    let serve = std::sync::Arc::new(serve);
    let threads: Vec<_> = (0..workers)
        .map(|i| {
            let (serve, cpu) = (serve.clone(), cpus[i % cpus.len()]);
            std::thread::spawn(move || {
                unsafe {
                    let mut set: libc::cpu_set_t = std::mem::zeroed();
                    libc::CPU_SET(cpu, &mut set);
                    assert_eq!(libc::sched_setaffinity(0, std::mem::size_of_val(&set), &set), 0);
                }
                serve(listener(port))
            })
        })
        .collect();
    for t in threads {
        t.join().unwrap();
    }
}

// The fixed CPU kernel of GET /work/N. Every server in the comparison (and ratio_http)
// computes exactly this, so N means the same work everywhere.
pub fn work(n: u64) -> u64 {
    let mut h = 14695981039346656037u64;
    for round in 0..n {
        for i in 0..1024u64 {
            h = (h ^ (i + round)).wrapping_mul(1099511628211);
        }
    }
    std::hint::black_box(h)
}

pub const OK: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Length: 13\r\nContent-Type: text/plain\r\n\r\nHello, World!";
pub const NOT_FOUND: &[u8] = b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
// A connection whose unanswered bytes reach this without a full request is dropped.
pub const MAX_REQUEST: usize = 65536;

// The route table: one arm per path.
fn route(line: &[u8]) -> &'static [u8] {
    let mut f = line.split(|&b| b == b' ');
    match (f.next(), f.next()) {
        (Some(b"GET"), Some(b"/plaintext")) => OK,
        (Some(b"GET"), Some(p)) if p.starts_with(b"/work/") => {
            match std::str::from_utf8(&p[6..]).ok().and_then(|n| n.parse().ok()) {
                Some(n) => {
                    work(n);
                    OK
                }
                None => NOT_FOUND,
            }
        }
        _ => NOT_FOUND,
    }
}

// Answers every complete request at the front of `buf` (headers end at \r\n\r\n, no
// bodies), appending the replies to `out`. Returns the bytes consumed; the rest is a
// partial request to keep for the next read.
pub fn answer(buf: &[u8], out: &mut Vec<u8>) -> usize {
    let mut used = 0;
    while let Some(end) = buf[used..].windows(4).position(|w| w == b"\r\n\r\n") {
        let req = &buf[used..used + end];
        let line = req.split(|&b| b == b'\r').next().unwrap();
        out.extend_from_slice(route(line));
        used += end + 4;
    }
    used
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn answers() {
        let nf = NOT_FOUND;
        let get = |p: &str| format!("GET {p} HTTP/1.1\r\nHost: x\r\n\r\n");
        // name, input, replies, bytes left unconsumed (a partial request)
        let rows: Vec<(&str, String, Vec<&[u8]>, usize)> = vec![
            ("empty", String::new(), vec![], 0),
            ("plaintext", get("/plaintext"), vec![OK], 0),
            ("work 0", get("/work/0"), vec![OK], 0),
            ("work 3", get("/work/3"), vec![OK], 0),
            ("work no number", get("/work/"), vec![nf], 0),
            ("work junk", get("/work/x1"), vec![nf], 0),
            ("work negative", get("/work/-1"), vec![nf], 0),
            ("unknown path", get("/nope"), vec![nf], 0),
            ("plaintext prefix only", get("/plaintextx"), vec![nf], 0),
            ("POST", "POST /plaintext HTTP/1.1\r\n\r\n".into(), vec![nf], 0),
            ("no headers", "GET /plaintext HTTP/1.1\r\n\r\n".into(), vec![OK], 0),
            ("garbage line", "\r\n\r\n".into(), vec![nf], 0),
            ("pipelined three", get("/plaintext") + &get("/work/1") + &get("/x"), vec![OK, OK, nf], 0),
            ("partial head kept", "GET /plaintext HTTP/1.1\r\nHo".into(), vec![], 27),
            ("one done, one split", get("/plaintext") + "GET /plain", vec![OK], 10),
            ("split terminator", "GET /plaintext HTTP/1.1\r\n\r".into(), vec![], 26),
        ];
        for (name, input, replies, left) in rows {
            let mut out = Vec::new();
            assert_eq!(answer(input.as_bytes(), &mut out), input.len() - left, "{name}");
            assert_eq!(out, replies.concat(), "{name}");
        }
    }

    #[test]
    fn split_across_reads() {
        // A request fed one byte at a time is answered once, when its last byte arrives.
        let req = b"GET /plaintext HTTP/1.1\r\nHost: x\r\n\r\n";
        let (mut buf, mut out) = (Vec::new(), Vec::new());
        for &b in req {
            buf.push(b);
            let used = answer(&buf, &mut out);
            buf.drain(..used);
        }
        assert_eq!((buf.len(), out.as_slice()), (0, OK));
    }

    #[test]
    fn kernel() {
        // Reference values (computed independently) that every server's copy must match.
        let rows = [("zero rounds", 0, 14695981039346656037u64), ("one round", 1, 9250780023499476773),
                    ("two rounds", 2, 3012515077480733477), ("hundred", 100, 3778213032536577829)];
        for (name, n, h) in rows {
            assert_eq!(work(n), h, "{name}");
        }
    }
}
