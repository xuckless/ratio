// The tokio side of the bench servers: one accept loop under either runtime shape.
//   mt:  one multi-thread runtime with WORKERS threads, one listener, work stealing.
//   tpc: WORKERS pinned threads, each a current_thread runtime with its own SO_REUSEPORT
//        listener (bench_common::per_core).
use bench_common::{Args, Mode};
use std::future::Future;
use tokio::net::{TcpListener, TcpStream};


async fn accept<F, Fut>(l: std::net::TcpListener, conn: F)
where
    F: Fn(TcpStream) -> Fut,
    Fut: Future<Output = ()> + Send + 'static,
{
    l.set_nonblocking(true).unwrap();
    let l = TcpListener::from_std(l).unwrap();
    loop {
        let (sock, _) = l.accept().await.unwrap();
        tokio::spawn(conn(sock));
    }
}

pub fn serve<F, Fut>(a: &Args, conn: F)
where
    F: Fn(TcpStream) -> Fut + Send + Sync + Clone + 'static,
    Fut: Future<Output = ()> + Send + 'static,
{
    match a.mode {
        Mode::Mt => tokio::runtime::Builder::new_multi_thread()
            .worker_threads(a.workers)
            .enable_io()
            .build()
            .unwrap()
            .block_on(accept(bench_common::listener(a.port), conn)),
        Mode::Tpc => bench_common::per_core(a.port, a.workers, move |l| {
            tokio::runtime::Builder::new_current_thread()
                .enable_io()
                .build()
                .unwrap()
                .block_on(accept(l, conn.clone()))
        }),
    }
}
