// The glommio side of the bench servers. glommio is thread-per-core only: WORKERS pinned
// threads (bench_common::per_core pins them, so the executor is Unbound), each a
// LocalExecutor with its own SO_REUSEPORT listener; no work stealing. MODE is ignored.
use glommio::net::{TcpListener, TcpStream};
use glommio::{LocalExecutorBuilder, Placement};
use std::future::Future;
use std::os::fd::{FromRawFd, IntoRawFd};


pub fn serve<F, Fut>(a: &bench_common::Args, conn: F)
where
    F: Fn(TcpStream) -> Fut + Send + Sync + Clone + 'static,
    Fut: Future<Output = ()> + 'static,
{
    bench_common::per_core(a.port, a.workers, move |l| {
        let conn = conn.clone();
        LocalExecutorBuilder::new(Placement::Unbound)
            .make()
            .unwrap()
            .run(async move {
                let l = unsafe { TcpListener::from_raw_fd(l.into_raw_fd()) };
                loop {
                    let sock = l.accept().await.unwrap();
                    glommio::spawn_local(conn(sock)).detach();
                }
            })
    })
}
