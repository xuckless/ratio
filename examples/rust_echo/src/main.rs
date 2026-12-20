//! examples/echo as ordinary Rust: a `.rs` crate root over ratio. `rust_echo [port] [lease]`, default 7007. Try `nc 127.0.0.1 7007`.
//!
//! `lease` echoes through a buffer the driver lent (`ratio::Lease`): each read lands in it and
//! each write sends from it, with no copy between the program and the driver. Without it, the
//! driver copies each read out and each write in.

use ratio::net::{SocketAddr, TcpListener, TcpStream};
use ratio::Lease;

const BUFFER: usize = 16384;

async fn echo(stream: TcpStream) {
    let mut buffer = vec![0u8; BUFFER];
    loop {
        let (read, filled) = stream.read(buffer).await;
        let Ok(count) = read else { return };
        if count == 0 {
            return;
        }
        let mut reply = filled;
        reply.truncate(count);
        let (written, mut sent) = stream.write_all(reply).await;
        if written.is_err() {
            return;
        }
        // Ownership came back with the result, so the same allocation serves the next read.
        sent.resize(BUFFER, 0);
        buffer = sent;
    }
}

/// The same with one lease: what a read lends back goes straight into the write, and what the
/// write lends back takes the next read.
async fn echo_lease(stream: TcpStream) {
    let Ok(mut lease) = Lease::new(BUFFER) else { return };
    loop {
        let Ok(filled) = stream.read_lease(lease).await else { return };
        if filled.len() == 0 {
            return;
        }
        let Ok(sent) = stream.write_all_lease(filled).await else { return };
        lease = sent;
    }
}

fn main() {
    let port = std::env::args().nth(1).and_then(|arg| arg.parse().ok()).unwrap_or(7007);
    let lent = std::env::args().nth(2).as_deref() == Some("lease");
    let workers = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1);
    ratio::run(workers, async move {
        let listener = TcpListener::bind(&SocketAddr::V4([127, 0, 0, 1], port)).expect("echo: can't listen");
        println!("echo: listening on 127.0.0.1:{} with {} workers{}", port, workers, if lent { ", leases" } else { "" });
        loop {
            match listener.accept().await {
                Ok(stream) if lent => drop(ratio::spawn(echo_lease(stream))),
                Ok(stream) => drop(ratio::spawn(echo(stream))),
                Err(error) => println!("echo: accept failed: {}", error),
            }
        }
    });
}
