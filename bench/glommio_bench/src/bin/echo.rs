// Echo server for bench/: glommio_echo PORT WORKERS [MODE, ignored]
use futures_lite::{AsyncReadExt, AsyncWriteExt};

fn main() {
    glommio_bench::serve(&bench_common::args(), |mut sock| async move {
        let mut buf = vec![0u8; 16384];
        loop {
            match sock.read(&mut buf).await {
                Ok(0) | Err(_) => return,
                Ok(n) => {
                    if sock.write_all(&buf[..n]).await.is_err() {
                        return;
                    }
                }
            }
        }
    });
}
