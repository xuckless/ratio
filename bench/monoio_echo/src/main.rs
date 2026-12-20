// Echo server for bench/: monoio_echo PORT WORKERS [MODE, ignored]
use monoio::buf::IoBuf;
use monoio::io::{AsyncReadRent, AsyncWriteRentExt};

fn main() {
    monoio_echo::serve(&bench_common::args(), |mut sock| async move {
        let mut buf = vec![0u8; 16384];
        loop {
            let (res, b) = sock.read(buf).await;
            let n = match res {
                Ok(0) | Err(_) => return,
                Ok(n) => n,
            };
            let (res, b) = sock.write_all(b.slice(..n)).await;
            if res.is_err() {
                return;
            }
            buf = b.into_inner();
        }
    });
}
