// TCP proxy for bench/: monoio_proxy PORT WORKERS MODE(ignored) UPSTREAM_PORT
// Each client gets its own connection to 127.0.0.1:UPSTREAM_PORT; bytes are copied both
// ways at once, 16 KB at a time, and both sockets close when either side ends.
use monoio::buf::IoBuf;
use monoio::io::{AsyncReadRent, AsyncWriteRent, AsyncWriteRentExt, Splitable};
use monoio::net::TcpStream;

async fn pump(mut from: impl AsyncReadRent, mut to: impl AsyncWriteRent) {
    let mut buf = vec![0u8; 16384];
    loop {
        let (res, b) = from.read(buf).await;
        let n = match res {
            Ok(0) | Err(_) => return,
            Ok(n) => n,
        };
        let (res, b) = to.write_all(b.slice(..n)).await;
        if res.is_err() {
            return;
        }
        buf = b.into_inner();
    }
}

fn main() {
    let a = bench_common::args();
    let up = a.upstream;
    monoio_echo::serve(&a, move |client| async move {
        let Ok(server) = TcpStream::connect(("127.0.0.1", up)).await else { return };
        let _ = server.set_nodelay(true);
        let _ = client.set_nodelay(true);
        let (cr, cw) = client.into_split();
        let (sr, sw) = server.into_split();
        monoio::select! {
            _ = pump(cr, sw) => {}
            _ = pump(sr, cw) => {}
        }
    });
}
