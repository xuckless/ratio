//! A std-only echo load client: one source that both rustc and Rattle compile.
//!
//!   echo_load_rs PORT CONNS SIZE SECONDS
//!
//! Two threads per connection: one writes SIZE-byte messages, one write each, as
//! fast as TCP takes them; the other reads the echo, DEPTH messages' worth at a
//! time at most, and checks every byte. After 0.5 s of warm-up, SECONDS are
//! measured. Prints one line:
//!   conns size MB/s msgs/s spread
//! spread is the most bytes one connection got echoed in the window over the
//! fewest (inf if one got none), as in echo_load.c.

use std::env;
use std::io::{Read, Write};
use std::net::{Shutdown, TcpStream};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::thread;
use std::time::Duration;

const PERIOD: usize = 251; // the byte at stream offset o is o % PERIOD
const DEPTH: usize = 16;
const WARMUP_MS: u64 = 500;

/// Writes SIZE-byte messages until stop, then shuts the write side, so the server closes.
fn writer(mut stream: TcpStream, size: usize, pattern: Arc<Vec<u8>>, stop: Arc<AtomicBool>) {
    let mut offset = 0;
    while !stop.load(Ordering::Relaxed) {
        stream.write_all(&pattern[offset..offset + size]).expect("write");
        offset = (offset + size) % PERIOD;
    }
    stream.shutdown(Shutdown::Write).expect("shutdown");
}

/// Reads the echo until the server closes, checking every byte.
fn reader(mut stream: TcpStream, size: usize, pattern: Arc<Vec<u8>>, echoed: Arc<AtomicU64>) {
    let mut buffer = vec![0u8; size * DEPTH];
    let mut offset = 0;
    loop {
        let count = stream.read(&mut buffer).expect("read");
        if count == 0 {
            return;
        }
        if buffer[..count] != pattern[offset..offset + count] {
            panic!("wrong bytes");
        }
        offset = (offset + count) % PERIOD;
        echoed.fetch_add(count as u64, Ordering::Relaxed);
    }
}

fn snapshot(counters: &[Arc<AtomicU64>]) -> Vec<u64> {
    counters.iter().map(|c| c.load(Ordering::Relaxed)).collect()
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() != 5 {
        eprintln!("usage: echo_load_rs PORT CONNS SIZE SECONDS");
        std::process::exit(2);
    }
    let port: u16 = args[1].parse().expect("PORT");
    let conns: usize = args[2].parse().expect("CONNS");
    let size: usize = args[3].parse().expect("SIZE");
    let seconds: u64 = args[4].parse().expect("SECONDS");
    let pattern: Arc<Vec<u8>> = Arc::new((0..PERIOD + size * DEPTH).map(|i| (i % PERIOD) as u8).collect());
    let stop = Arc::new(AtomicBool::new(false));
    let counters: Vec<Arc<AtomicU64>> = (0..conns).map(|_| Arc::new(AtomicU64::new(0))).collect();
    let mut threads = Vec::new();
    for counter in &counters {
        let stream = TcpStream::connect(("127.0.0.1", port)).expect("connect");
        stream.set_nodelay(true).expect("nodelay");
        let (copy, pattern, counter, stop) = (stream.try_clone().expect("clone"), pattern.clone(), counter.clone(), stop.clone());
        let read_pattern = pattern.clone();
        threads.push(thread::spawn(move || writer(stream, size, pattern, stop)));
        threads.push(thread::spawn(move || reader(copy, size, read_pattern, counter)));
    }
    thread::sleep(Duration::from_millis(WARMUP_MS));
    let before = snapshot(&counters);
    thread::sleep(Duration::from_secs(seconds));
    let after = snapshot(&counters);
    stop.store(true, Ordering::Relaxed);
    for t in threads {
        t.join().unwrap();
    }
    let window: Vec<u64> = after.iter().zip(before.iter()).map(|(a, b)| a - b).collect();
    let bytes: u64 = window.iter().sum();
    let most = window.iter().copied().max().unwrap_or(0);
    let fewest = window.iter().copied().min().unwrap_or(0);
    let spread = if fewest == 0 { f64::INFINITY } else { most as f64 / fewest as f64 };
    println!(
        "{} {} {:.1} {:.0} {:.2}",
        conns,
        size,
        bytes as f64 / seconds as f64 / 1e6,
        (bytes / size as u64) as f64 / seconds as f64,
        spread
    );
}
