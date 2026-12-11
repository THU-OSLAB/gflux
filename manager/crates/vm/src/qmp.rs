//! Bounded JSON QMP requests over host-specific transports.
use std::collections::BTreeMap;
use std::io;
#[cfg(windows)]
use std::net::{SocketAddr, TcpListener};
use std::path::Path;
#[cfg(unix)]
use std::path::PathBuf;
use std::pin::Pin;
use std::task::{Context, Poll};
use std::time::Duration;

use serde_json::{Value, json};
use tokio::io::{
    AsyncBufRead, AsyncBufReadExt, AsyncRead, AsyncWrite, AsyncWriteExt, BufReader, ReadBuf,
    ReadHalf, WriteHalf, split,
};
#[cfg(windows)]
use tokio::net::TcpStream;
#[cfg(unix)]
use tokio::net::UnixStream;
use tokio::time::{Instant, sleep, timeout_at};

const MAX_MESSAGE: usize = 64 * 1024;
const REQUEST_TIMEOUT: Duration = Duration::from_secs(5);
const CONNECT_RETRY: Duration = Duration::from_millis(10);

pub enum Endpoint {
    #[cfg(unix)]
    Unix(PathBuf),
    #[cfg(windows)]
    Tcp(SocketAddr),
}

impl Endpoint {
    pub fn allocate(directory: &Path) -> io::Result<Self> {
        #[cfg(unix)]
        {
            Ok(Self::Unix(directory.join("qmp.sock")))
        }
        #[cfg(windows)]
        {
            let listener = TcpListener::bind(("127.0.0.1", 0))?;
            Ok(Self::Tcp(listener.local_addr()?))
        }
    }

    pub fn qemu_arg(&self) -> String {
        match self {
            #[cfg(unix)]
            Self::Unix(path) => format!("unix:{},server=on,wait=off", path.display()),
            #[cfg(windows)]
            Self::Tcp(address) => format!("tcp:{address},server=on,wait=off"),
        }
    }

    async fn connect(&self) -> io::Result<Stream> {
        match self {
            #[cfg(unix)]
            Self::Unix(path) => Ok(Stream::Unix(UnixStream::connect(path).await?)),
            #[cfg(windows)]
            Self::Tcp(address) => {
                let stream = timeout(Duration::from_millis(100), TcpStream::connect(*address))
                    .await
                    .map_err(|_| {
                        io::Error::new(io::ErrorKind::TimedOut, "QMP connect timed out")
                    })??;
                Ok(Stream::Tcp(stream))
            }
        }
    }
}

impl Drop for Endpoint {
    fn drop(&mut self) {
        #[cfg(unix)]
        {
            let Self::Unix(path) = self;
            let _ = std::fs::remove_file(path);
        }
    }
}

enum Stream {
    #[cfg(unix)]
    Unix(UnixStream),
    #[cfg(windows)]
    Tcp(TcpStream),
}

impl AsyncRead for Stream {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        match self.get_mut() {
            #[cfg(unix)]
            Self::Unix(stream) => Pin::new(stream).poll_read(cx, buf),
            #[cfg(windows)]
            Self::Tcp(stream) => Pin::new(stream).poll_read(cx, buf),
        }
    }
}

impl AsyncWrite for Stream {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        match self.get_mut() {
            #[cfg(unix)]
            Self::Unix(stream) => Pin::new(stream).poll_write(cx, buf),
            #[cfg(windows)]
            Self::Tcp(stream) => Pin::new(stream).poll_write(cx, buf),
        }
    }
    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.get_mut() {
            #[cfg(unix)]
            Self::Unix(stream) => Pin::new(stream).poll_flush(cx),
            #[cfg(windows)]
            Self::Tcp(stream) => Pin::new(stream).poll_flush(cx),
        }
    }
    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.get_mut() {
            #[cfg(unix)]
            Self::Unix(stream) => Pin::new(stream).poll_shutdown(cx),
            #[cfg(windows)]
            Self::Tcp(stream) => Pin::new(stream).poll_shutdown(cx),
        }
    }
}

fn timeout_error() -> io::Error {
    io::Error::new(io::ErrorKind::TimedOut, "QMP message deadline exceeded")
}

/// Read one bounded JSON line; partial buffered input survives across reads.
async fn read_message<R: AsyncBufRead + Unpin>(
    reader: &mut R,
    deadline: Instant,
) -> io::Result<Value> {
    let mut bytes = Vec::new();
    loop {
        let available = timeout_at(deadline, reader.fill_buf())
            .await
            .map_err(|_| timeout_error())??;
        if available.is_empty() {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "QMP connection closed",
            ));
        }
        let (take, done) = match available.iter().position(|&byte| byte == b'\n') {
            Some(index) => (index + 1, true),
            None => (available.len(), false),
        };
        for &byte in &available[..take] {
            if byte != b'\r' && byte != b'\n' {
                bytes.push(byte);
                if bytes.len() > MAX_MESSAGE {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "QMP message exceeds 64 KiB",
                    ));
                }
            }
        }
        reader.consume(take);
        if done {
            return serde_json::from_slice(&bytes)
                .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error));
        }
    }
}

pub struct Client {
    reader: BufReader<ReadHalf<Stream>>,
    writer: WriteHalf<Stream>,
    next_id: u64,
}

impl Client {
    pub async fn connect(endpoint: &Endpoint) -> io::Result<Self> {
        let deadline = Instant::now() + REQUEST_TIMEOUT;
        let stream = loop {
            match endpoint.connect().await {
                Ok(stream) => break stream,
                Err(_) if Instant::now() < deadline => {
                    sleep(CONNECT_RETRY).await;
                }
                Err(error) => return Err(error),
            }
        };
        let (reader, writer) = split(stream);
        let mut client = Self {
            reader: BufReader::new(reader),
            writer,
            next_id: 0,
        };
        if read_message(&mut client.reader, deadline)
            .await?
            .get("QMP")
            .is_none()
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "missing QMP greeting",
            ));
        }
        client.execute("qmp_capabilities").await?;
        Ok(client)
    }

    pub async fn execute(&mut self, command: &str) -> io::Result<Value> {
        self.next_id += 1;
        let id = self.next_id;
        let request = json!({"execute": command, "id": id});
        let deadline = Instant::now() + REQUEST_TIMEOUT;
        let write = timeout_at(deadline, async {
            self.writer
                .write_all(format!("{request}\n").as_bytes())
                .await?;
            self.writer.flush().await
        });
        write.await.map_err(|_| timeout_error())??;
        loop {
            let response = read_message(&mut self.reader, deadline).await?;
            if response.get("id").and_then(Value::as_u64) != Some(id) {
                continue;
            }
            if let Some(error) = response.get("error") {
                return Err(io::Error::other(format!("QMP {command} failed: {error}")));
            }
            return response.get("return").cloned().ok_or_else(|| {
                io::Error::new(io::ErrorKind::InvalidData, "QMP response has no return")
            });
        }
    }

    pub async fn cpu_threads(&mut self, expected: usize) -> io::Result<BTreeMap<usize, u32>> {
        parse_cpu_threads(&self.execute("query-cpus-fast").await?, expected)
    }

    pub async fn resume(&mut self) -> io::Result<()> {
        self.execute("cont").await.map(|_| ())
    }
}

fn parse_cpu_threads(value: &Value, expected: usize) -> io::Result<BTreeMap<usize, u32>> {
    let mut result = BTreeMap::new();
    for cpu in value
        .as_array()
        .ok_or_else(|| io::Error::other("invalid QMP CPU array"))?
    {
        let index = cpu
            .get("cpu-index")
            .and_then(Value::as_u64)
            .and_then(|n| usize::try_from(n).ok());
        let tid = cpu
            .get("thread-id")
            .and_then(Value::as_u64)
            .and_then(|n| u32::try_from(n).ok());
        match (index, tid) {
            (Some(index), Some(tid))
                if index < expected && tid != 0 && !result.contains_key(&index) =>
            {
                result.insert(index, tid);
            }
            _ => return Err(io::Error::other("invalid or duplicate QMP CPU identity")),
        }
    }
    if result.len() != expected {
        return Err(io::Error::other("QMP VM CPU count mismatch"));
    }
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validates_cpu_identity() {
        assert_eq!(
            parse_cpu_threads(&json!([{"cpu-index":0,"thread-id":42}]), 1).unwrap()[&0],
            42
        );
        for value in [
            json!([{"cpu-index":0,"thread-id":0}]),
            json!([{"cpu-index":2,"thread-id":1}]),
            json!([{"cpu-index":0,"thread-id":1},{"cpu-index":0,"thread-id":2}]),
        ] {
            assert!(parse_cpu_threads(&value, 1).is_err());
        }
    }

    #[tokio::test(flavor = "current_thread")]
    async fn parses_structured_messages_and_bounds_input() {
        let deadline = Instant::now() + Duration::from_secs(5);
        let mut reader = BufReader::new(&b"{\"return\":{},\"id\":1}\r\n"[..]);
        assert_eq!(read_message(&mut reader, deadline).await.unwrap()["id"], 1);
        let oversized = vec![b'x'; MAX_MESSAGE + 1];
        let mut reader = BufReader::new(&oversized[..]);
        assert!(read_message(&mut reader, deadline).await.is_err());
        let mut reader = BufReader::new(&b"not json\n"[..]);
        assert!(read_message(&mut reader, deadline).await.is_err());
    }
}
