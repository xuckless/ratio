// HTTP/1.1 keep-alive responder for bench/: tokio_http PORT WORKERS mt|tpc
// Routes and the /work kernel are bench_common::answer.
use tokio::io::{AsyncReadExt, AsyncWriteExt};

fn main() {
    tokio_echo::serve(&bench_common::args(), |mut sock| async move {
        let _ = sock.set_nodelay(true);
        let (mut buf, mut out) = (Vec::with_capacity(16384), Vec::new());
        loop {
            match sock.read_buf(&mut buf).await {
                Ok(0) | Err(_) => return,
                Ok(_) => {}
            }
            let used = bench_common::answer(&buf, &mut out);
            buf.drain(..used);
            if buf.len() >= bench_common::MAX_REQUEST || sock.write_all(&out).await.is_err() {
                return;
            }
            out.clear();
        }
    });
}
