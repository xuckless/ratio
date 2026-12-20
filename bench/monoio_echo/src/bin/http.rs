// HTTP/1.1 keep-alive responder for bench/: monoio_http PORT WORKERS [MODE, ignored]
// Routes and the /work kernel are bench_common::answer.
use monoio::io::{AsyncReadRent, AsyncWriteRentExt};

fn main() {
    monoio_echo::serve(&bench_common::args(), |mut sock| async move {
        let _ = sock.set_nodelay(true);
        let (mut buf, mut rd, mut out) = (Vec::new(), vec![0u8; 16384], Vec::new());
        loop {
            let (res, b) = sock.read(rd).await;
            rd = b;
            let n = match res {
                Ok(0) | Err(_) => return,
                Ok(n) => n,
            };
            buf.extend_from_slice(&rd[..n]);
            let used = bench_common::answer(&buf, &mut out);
            buf.drain(..used);
            if buf.len() >= bench_common::MAX_REQUEST {
                return;
            }
            let (res, o) = sock.write_all(out).await;
            if res.is_err() {
                return;
            }
            out = o;
            out.clear();
        }
    });
}
