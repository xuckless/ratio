// Echo server for bench/: monoio_echo PORT WORKERS
// monoio is thread-per-core: one io_uring runtime per thread, each with its own
// SO_REUSEPORT listener on the same port; no work stealing.
use monoio::buf::IoBuf;
use monoio::io::{AsyncReadRent, AsyncWriteRentExt};
use monoio::net::{ListenerOpts, TcpListener};

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let port: u16 = args[1].parse().unwrap();
    let workers: usize = args[2].parse().unwrap();
    let threads: Vec<_> = (0..workers)
        .map(|_| {
            std::thread::spawn(move || {
                let mut rt = monoio::RuntimeBuilder::<monoio::IoUringDriver>::new()
                    .enable_timer()
                    .build()
                    .unwrap();
                rt.block_on(async move {
                    let opts = ListenerOpts::new().reuse_port(true);
                    let addr: std::net::SocketAddr = format!("127.0.0.1:{port}").parse().unwrap();
                    let listener = TcpListener::bind_with_config(addr, &opts).unwrap();
                    loop {
                        let (mut sock, _) = listener.accept().await.unwrap();
                        monoio::spawn(async move {
                            let mut buf = vec![0u8; 16384];
                            loop {
                                let (res, b) = sock.read(buf).await;
                                let n = match res {
                                    Ok(0) | Err(_) => return,
                                    Ok(n) => n,
                                };
                                let (res, b) = sock.write_all(b.slice(..n)).await;
                                if res.is_err() {
                                    return;
                                }
                                buf = b.into_inner();
                            }
                        });
                    }
                });
            })
        })
        .collect();
    for t in threads {
        t.join().unwrap();
    }
}
