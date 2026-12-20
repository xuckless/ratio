// HTTP/1.1 keep-alive responder for bench/: glommio_http PORT WORKERS [MODE, ignored]
// Routes and the /work kernel are bench_common::answer.
use futures_lite::{AsyncReadExt, AsyncWriteExt};

fn main() {
    glommio_bench::serve(&bench_common::args(), |mut sock| async move {
        let _ = sock.set_nodelay(true);
        let (mut buf, mut rd, mut out) = (Vec::new(), vec![0u8; 16384], Vec::new());
        loop {
            let n = match sock.read(&mut rd).await {
                Ok(0) | Err(_) => return,
                Ok(n) => n,
            };
            buf.extend_from_slice(&rd[..n]);
            let used = bench_common::answer(&buf, &mut out);
            buf.drain(..used);
            if buf.len() >= bench_common::MAX_REQUEST || sock.write_all(&out).await.is_err() {
                return;
            }
            out.clear();
        }
    });
}
