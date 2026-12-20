// The monoio side of the bench servers. monoio is thread-per-core only: WORKERS pinned
// threads, each an io_uring runtime with its own SO_REUSEPORT listener
// (bench_common::per_core); no work stealing. The MODE argument is ignored.
use std::future::Future;
use monoio::net::{TcpListener, TcpStream};


pub fn serve<F, Fut>(a: &bench_common::Args, conn: F)
where
    F: Fn(TcpStream) -> Fut + Send + Sync + Clone + 'static,
    Fut: Future<Output = ()> + 'static,
{
    bench_common::per_core(a.port, a.workers, move |l| {
        let conn = conn.clone();
        monoio::RuntimeBuilder::<monoio::IoUringDriver>::new()
            .enable_timer()
            .build()
            .unwrap()
            .block_on(async move {
                let l = TcpListener::from_std(l).unwrap();
                loop {
                    let (sock, _) = l.accept().await.unwrap();
                    monoio::spawn(conn(sock));
                }
            })
    })
}
