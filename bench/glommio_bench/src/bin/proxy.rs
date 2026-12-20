// TCP proxy for bench/: glommio_proxy PORT WORKERS MODE(ignored) UPSTREAM_PORT
// Each client gets its own connection to 127.0.0.1:UPSTREAM_PORT; bytes are copied both
// ways at once, 16 KB at a time, and both sockets close when either side ends.
use futures_lite::{io, AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use glommio::net::TcpStream;

async fn pump(mut from: impl AsyncRead + Unpin, mut to: impl AsyncWrite + Unpin) {
    let mut buf = vec![0u8; 16384];
    loop {
        match from.read(&mut buf).await {
            Ok(0) | Err(_) => return,
            Ok(n) => {
                if to.write_all(&buf[..n]).await.is_err() {
                    return;
                }
            }
        }
    }
}

fn main() {
    let a = bench_common::args();
    let up = a.upstream;
    glommio_bench::serve(&a, move |client| async move {
        let Ok(server) = TcpStream::connect(("127.0.0.1", up)).await else { return };
        let _ = server.set_nodelay(true);
        let _ = client.set_nodelay(true);
        let (cr, cw) = io::split(client);
        let (sr, sw) = io::split(server);
        futures_lite::future::or(pump(cr, sw), pump(sr, cw)).await;
    });
}
