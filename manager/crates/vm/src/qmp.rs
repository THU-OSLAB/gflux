//! Bounded JSON QMP requests over host-specific transports.
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::io::{self, Read, Write};
#[cfg(windows)]
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::path::Path;
use std::time::{Duration, Instant};
#[cfg(unix)]
use std::{os::unix::net::UnixStream, path::PathBuf};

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
            let _ = directory;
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
    fn connect(&self) -> io::Result<Stream> {
        match self {
            #[cfg(unix)]
            Self::Unix(path) => Ok(Stream::Unix(UnixStream::connect(path)?)),
            #[cfg(windows)]
            Self::Tcp(address) => Ok(Stream::Tcp(TcpStream::connect_timeout(
                address,
                Duration::from_millis(100),
            )?)),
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
impl Stream {
    fn timeout(&self, timeout: Duration) -> io::Result<()> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => {
                s.set_read_timeout(Some(timeout))?;
                s.set_write_timeout(Some(timeout))
            }
            #[cfg(windows)]
            Self::Tcp(s) => {
                s.set_read_timeout(Some(timeout))?;
                s.set_write_timeout(Some(timeout))
            }
        }
    }
}
impl Read for Stream {
    fn read(&mut self, data: &mut [u8]) -> io::Result<usize> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => s.read(data),
            #[cfg(windows)]
            Self::Tcp(s) => s.read(data),
        }
    }
}
impl Write for Stream {
    fn write(&mut self, data: &[u8]) -> io::Result<usize> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => s.write(data),
            #[cfg(windows)]
            Self::Tcp(s) => s.write(data),
        }
    }
    fn flush(&mut self) -> io::Result<()> {
        match self {
            #[cfg(unix)]
            Self::Unix(s) => s.flush(),
            #[cfg(windows)]
            Self::Tcp(s) => s.flush(),
        }
    }
}
fn read_message(reader: &mut impl Read, deadline: Instant) -> io::Result<Value> {
    let mut bytes = Vec::new();
    let mut byte = [0; 1];
    while bytes.len() < 64 * 1024 {
        if Instant::now() >= deadline {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "QMP message deadline exceeded",
            ));
        }
        gflux_manager_host::platform::process::interrupted()?;
        match reader.read_exact(&mut byte) {
            Ok(()) => {}
            Err(error)
                if matches!(
                    error.kind(),
                    io::ErrorKind::WouldBlock
                        | io::ErrorKind::TimedOut
                        | io::ErrorKind::Interrupted
                ) =>
            {
                continue;
            }
            Err(error) => return Err(error),
        }
        if byte[0] == b'\n' {
            return serde_json::from_slice(&bytes)
                .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e));
        }
        if byte[0] != b'\r' {
            bytes.push(byte[0]);
        }
    }
    Err(io::Error::new(
        io::ErrorKind::InvalidData,
        "QMP message exceeds 64 KiB",
    ))
}
pub struct Client {
    stream: Stream,
    next_id: u64,
}
impl Client {
    pub fn connect(endpoint: &Endpoint) -> io::Result<Self> {
        let deadline = Instant::now() + Duration::from_secs(5);
        let stream = loop {
            gflux_manager_host::platform::process::interrupted()?;
            match endpoint.connect() {
                Ok(stream) => break stream,
                Err(_) if Instant::now() < deadline => {
                    std::thread::sleep(Duration::from_millis(10))
                }
                Err(error) => return Err(error),
            }
        };
        stream.timeout(Duration::from_secs(1))?;
        let mut client = Self { stream, next_id: 0 };
        if read_message(&mut client.stream, deadline)?
            .get("QMP")
            .is_none()
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "missing QMP greeting",
            ));
        }
        client.execute("qmp_capabilities")?;
        Ok(client)
    }
    pub fn execute(&mut self, command: &str) -> io::Result<Value> {
        self.next_id += 1;
        let id = self.next_id;
        let request = json!({"execute": command, "id": id});
        let deadline = Instant::now() + Duration::from_secs(5);
        self.stream.timeout(Duration::from_secs(1))?;
        writeln!(self.stream, "{request}")?;
        self.stream.flush()?;
        loop {
            gflux_manager_host::platform::process::interrupted()?;
            let response = read_message(&mut self.stream, deadline)?;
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
    pub fn cpu_threads(&mut self, expected: usize) -> io::Result<BTreeMap<usize, u32>> {
        parse_cpu_threads(&self.execute("query-cpus-fast")?, expected)
    }
    pub fn resume(&mut self) -> io::Result<()> {
        self.execute("cont").map(|_| ())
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
        return Err(io::Error::other("QMP vCPU count mismatch"));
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
    #[test]
    fn parses_structured_messages_and_bounds_input() {
        let deadline = Instant::now() + Duration::from_secs(5);
        assert_eq!(
            read_message(&mut &b"{\"return\":{},\"id\":1}\r\n"[..], deadline).unwrap()["id"],
            1
        );
        assert!(read_message(&mut &vec![b'x'; 64 * 1024][..], deadline).is_err());
        assert!(read_message(&mut &b"not json\n"[..], deadline).is_err());
    }
}

#[cfg(test)]
mod timeout_tests {
    use super::*;
    struct InterleavedTimeout {
        bytes: std::io::Cursor<Vec<u8>>,
        timeout: bool,
    }
    impl Read for InterleavedTimeout {
        fn read(&mut self, output: &mut [u8]) -> io::Result<usize> {
            self.timeout = !self.timeout;
            if self.timeout {
                return Err(io::Error::from(io::ErrorKind::WouldBlock));
            }
            self.bytes.read(output)
        }
    }
    #[test]
    fn retains_partial_message_across_socket_read_timeouts() {
        let mut reader = InterleavedTimeout {
            bytes: std::io::Cursor::new(b"{\"QMP\":{}}\r\n".to_vec()),
            timeout: false,
        };
        assert!(
            read_message(&mut reader, Instant::now() + Duration::from_secs(1))
                .unwrap()
                .get("QMP")
                .is_some()
        );
    }
}
