#![cfg(target_os = "linux")]
use serde_json::{Value, json};
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::PathBuf;
use std::thread;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use vm::qmp::{Client, Endpoint};

struct Socket(PathBuf);
impl Socket {
    fn new() -> Self {
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        Self(std::env::temp_dir().join(format!(
            "gflux-qmp-test-{}-{nonce}.sock",
            std::process::id()
        )))
    }
}
impl Drop for Socket {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.0);
    }
}

fn request(stream: &mut BufReader<UnixStream>) -> Value {
    let mut line = String::new();
    stream.read_line(&mut line).unwrap();
    serde_json::from_str(&line).unwrap()
}
#[tokio::test(flavor = "current_thread")]
async fn ignores_events_and_other_request_ids_before_resuming() {
    let socket = Socket::new();
    let listener = UnixListener::bind(&socket.0).unwrap();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        writeln!(stream, "{}", json!({"QMP": {"version": {}}})).unwrap();
        let mut stream = BufReader::new(stream);
        for command in ["qmp_capabilities", "query-cpus-fast", "cont"] {
            let req = request(&mut stream);
            assert_eq!(req["execute"], command);
            let response = if command == "query-cpus-fast" {
                json!([{"cpu-index": 0, "thread-id": 42}])
            } else {
                json!({})
            };
            writeln!(
                stream.get_mut(),
                "{}",
                json!({"event":"TEST","data":{"return":"not a response"}})
            )
            .unwrap();
            writeln!(stream.get_mut(), "{}", json!({"return": {}, "id": 1000})).unwrap();
            writeln!(
                stream.get_mut(),
                "{}",
                json!({"return": response, "id": req["id"]})
            )
            .unwrap();
            stream.get_mut().flush().unwrap();
        }
    });
    let endpoint = Endpoint::Unix(socket.0.clone());
    let mut client = Client::connect(&endpoint).await.unwrap();
    assert_eq!(client.cpu_threads(1).await.unwrap()[&0], 42);
    client.resume().await.unwrap();
    server.join().unwrap();
}
#[tokio::test(flavor = "current_thread")]
async fn propagates_command_error_without_sending_cont() {
    let socket = Socket::new();
    let listener = UnixListener::bind(&socket.0).unwrap();
    let server = thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        stream
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        writeln!(stream, "{}", json!({"QMP":{}})).unwrap();
        let mut stream = BufReader::new(stream);
        let req = request(&mut stream);
        writeln!(stream.get_mut(), "{}", json!({"return":{},"id":req["id"]})).unwrap();
        let req = request(&mut stream);
        assert_eq!(req["execute"], "query-cpus-fast");
        writeln!(
            stream.get_mut(),
            "{}",
            json!({"error":{"class":"GenericError","desc":"test failure"},"id":req["id"]})
        )
        .unwrap();
        stream.get_mut().flush().unwrap();
    });
    let endpoint = Endpoint::Unix(socket.0.clone());
    let mut client = Client::connect(&endpoint).await.unwrap();
    assert!(
        client
            .cpu_threads(1)
            .await
            .unwrap_err()
            .to_string()
            .contains("test failure")
    );
    server.join().unwrap();
}
