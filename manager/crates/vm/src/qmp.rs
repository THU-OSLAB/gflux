//! Bounded JSON QMP requests over a Unix socket.
use std::collections::BTreeMap;
use std::io;
use std::path::{Path, PathBuf};
use std::time::Duration;

use serde_json::{Value, json};
use tokio::io::{
    AsyncBufRead, AsyncBufReadExt, AsyncWriteExt, BufReader, ReadHalf, WriteHalf, split,
};
use tokio::net::UnixStream;
use tokio::time::{Instant, sleep, timeout_at};

const MAX_MESSAGE: usize = 64 * 1024;
const REQUEST_TIMEOUT: Duration = Duration::from_secs(5);
const CONNECT_RETRY: Duration = Duration::from_millis(10);

/// The QMP socket of one VM; the file is removed when the endpoint drops.
pub struct Endpoint(pub PathBuf);

impl Endpoint {
    pub fn allocate(directory: &Path) -> io::Result<Self> {
        Ok(Self(directory.join("qmp.sock")))
    }

    pub fn qemu_arg(&self) -> String {
        format!("unix:{},server=on,wait=off", self.0.display())
    }

    async fn connect(&self) -> io::Result<UnixStream> {
        UnixStream::connect(&self.0).await
    }
}

impl Drop for Endpoint {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.0);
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
    reader: BufReader<ReadHalf<UnixStream>>,
    writer: WriteHalf<UnixStream>,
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

/// Connect to a paused VM, pin each VM CPU thread to its host CPU, and resume.
pub async fn pin_and_resume(
    endpoint: &Endpoint,
    cpus: usize,
    host_cpus: &[usize],
    quiet: bool,
) -> io::Result<()> {
    let mut qmp = Client::connect(endpoint).await?;
    let threads = qmp.cpu_threads(cpus).await?;
    for (index, cpu) in host_cpus.iter().copied().enumerate() {
        platform::pin_thread(threads[&index], cpu)?;
        if !quiet {
            eprintln!(
                "gflux-manager: pinned VM CPU {index} tid={} to host cpu{cpu}",
                threads[&index]
            );
        }
    }
    qmp.resume().await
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
