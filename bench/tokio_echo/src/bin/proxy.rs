// TCP proxy for bench/: tokio_proxy PORT WORKERS mt|tpc UPSTREAM_PORT
// Each client gets its own connection to 127.0.0.1:UPSTREAM_PORT; bytes are copied both
// ways at once, 16 KB at a time, and both sockets close when either side ends.
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::TcpStream;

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
    tokio_echo::serve(&a, move |mut client| async move {
        let Ok(mut server) = TcpStream::connect(("127.0.0.1", up)).await else { return };
        let _ = server.set_nodelay(true);
        let _ = client.set_nodelay(true);
        let (cr, cw) = client.split();
        let (sr, sw) = server.split();
        tokio::select! {
            _ = pump(cr, sw) => {}
            _ = pump(sr, cw) => {}
        }
    });
}
