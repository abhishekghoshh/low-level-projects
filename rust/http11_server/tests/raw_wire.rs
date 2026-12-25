//! Raw-wire integration tests: real listening socket + libc client.
//!
//! Starts the from-scratch server bound to 127.0.0.1:0 (ephemeral
//! port learned via getsockname) on a thread, then drives it with a
//! hand-rolled libc-socket client (socket/connect/send/recv — no
//! std networking helpers anywhere), asserting literal wire bytes:
//! status lines, Content-Length, chunked framing + terminator,
//! keep-alive reuse, HTTP/1.0 close, malformed-request close,
//! oversized → 400, chunked POST, traversal → 400, static serving,
//! 404 JSON, and full CRUD + reorder. Mirrors the C raw-socket suite.

use std::collections::HashMap;
use std::os::unix::io::RawFd;
use std::sync::Arc;
use std::time::Duration;

use http11_server::business::db::TodoStore;
use http11_server::business::interceptors::AppState;
use http11_server::business::{interceptors, todo_handlers};
use http11_server::core::rest::App;

/// RAII raw-fd closer for test client sockets.
struct Fd(RawFd);

impl Fd {
    /// Take ownership of a fresh socket() fd.
    fn new(fd: RawFd) -> Fd {
        Fd(fd)
    }

    /// The raw fd number.
    fn raw(&self) -> RawFd {
        self.0
    }
}

impl Drop for Fd {
    /// Close the fd exactly once.
    fn drop(&mut self) {
        // WHY unsafe: fd is a fresh socket() fd owned by this wrapper.
        unsafe {
            libc::close(self.0);
        }
    }
}

/// Connect a blocking TCP client socket to 127.0.0.1:port (libc only).
fn connect(port: u16) -> Fd {
    // WHY unsafe: socket/connect with a fully-initialized sockaddr_in
    // (127.0.0.1:port in network byte order) — the classic setup.
    let fd = unsafe { libc::socket(libc::AF_INET, libc::SOCK_STREAM, 0) };
    assert!(fd >= 0, "socket() failed");
    let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
    addr.sin_family = libc::AF_INET as libc::sa_family_t;
    addr.sin_port = libc::htons(port);
    addr.sin_addr.s_addr = libc::htonl(0x7f00_0001); // 127.0.0.1
    let rc = unsafe {
        libc::connect(
            fd,
            &addr as *const libc::sockaddr_in as *const libc::sockaddr,
            std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
        )
    };
    assert_eq!(rc, 0, "connect to 127.0.0.1:{port} failed");
    // 2s recv timeout so a buggy server fails the test instead of
    // hanging it.
    let mut tv: libc::timeval = unsafe { std::mem::zeroed() };
    tv.tv_sec = 2;
    unsafe {
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_RCVTIMEO,
            &tv as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
    }
    Fd::new(fd)
}

/// Send all bytes (EINTR-safe loop).
fn send_all(fd: RawFd, data: &[u8]) {
    let mut sent = 0usize;
    while sent < data.len() {
        // WHY unsafe: data is a live slice; send reads at most the
        // remaining count from the sent offset.
        let n = unsafe {
            libc::send(
                fd,
                data.as_ptr().add(sent) as *const libc::c_void,
                data.len() - sent,
                0,
            )
        };
        if n < 0 {
            let e = std::io::Error::last_os_error();
            if e.kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            panic!("send failed: {e}");
        }
        sent += n as usize;
    }
}

/// Read until EOF or `want` bytes collected / timeout. Returns text.
fn read_until_close(fd: RawFd, max: usize) -> String {
    let mut buf: Vec<u8> = Vec::new();
    let mut tmp = [0u8; 4096];
    loop {
        // WHY unsafe: tmp is a live stack buffer; recv writes at
        // most its size.
        let n = unsafe { libc::recv(fd, tmp.as_mut_ptr() as *mut libc::c_void, tmp.len(), 0) };
        if n <= 0 {
            break;
        }
        buf.extend_from_slice(&tmp[..n as usize]);
        if buf.len() >= max {
            break;
        }
    }
    String::from_utf8_lossy(&buf).into_owned()
}

/// Read exactly one HTTP response (headers + framed body) from fd.
/// Handles both Content-Length and chunked framing; returns raw text
/// including the terminating chunk for chunked bodies. Also returns
/// whether the server closed the connection afterwards is caller's
/// concern (they check via a second recv).
fn read_response(fd: RawFd) -> String {
    // Read until header terminator.
    let mut buf: Vec<u8> = Vec::new();
    let mut tmp = [0u8; 4096];
    let header_end = loop {
        // WHY unsafe: tmp is live; recv writes at most its size.
        let n = unsafe { libc::recv(fd, tmp.as_mut_ptr() as *mut libc::c_void, tmp.len(), 0) };
        assert!(n >= 0, "recv failed: {}", std::io::Error::last_os_error());
        assert!(
            n > 0,
            "EOF before headers complete: {:?}",
            String::from_utf8_lossy(&buf)
        );
        buf.extend_from_slice(&tmp[..n as usize]);
        if let Some(pos) = find(&buf, b"\r\n\r\n") {
            break pos + 4;
        }
    };
    let head = String::from_utf8_lossy(&buf[..header_end]).into_owned();
    let (_, headers) = parse_headers(&head);
    if let Some(te) = headers.get("transfer-encoding")
        && te.to_ascii_lowercase().contains("chunked")
    {
        // Read chunks until the 0-chunk terminator.
        loop {
            let text = String::from_utf8_lossy(&buf);
            if text.ends_with("0\r\n\r\n") {
                break;
            }
            // WHY unsafe: tmp is live; recv writes at most size.
            let n = unsafe { libc::recv(fd, tmp.as_mut_ptr() as *mut libc::c_void, tmp.len(), 0) };
            if n <= 0 {
                break;
            }
            buf.extend_from_slice(&tmp[..n as usize]);
        }
        return String::from_utf8_lossy(&buf).into_owned();
    }
    let cl: usize = headers
        .get("content-length")
        .and_then(|v| v.parse().ok())
        .unwrap_or(0);
    while buf.len() - header_end < cl {
        // WHY unsafe: tmp is live; recv writes at most its size.
        let n = unsafe { libc::recv(fd, tmp.as_mut_ptr() as *mut libc::c_void, tmp.len(), 0) };
        if n <= 0 {
            break;
        }
        buf.extend_from_slice(&tmp[..n as usize]);
    }
    String::from_utf8_lossy(&buf).into_owned()
}

/// Naive substring search (test helper; no memchr dep).
fn find(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    haystack.windows(needle.len()).position(|w| w == needle)
}

/// Split a raw response head into (status line, lowercased headers).
fn parse_headers(raw: &str) -> (String, HashMap<String, String>) {
    let head = raw.split("\r\n\r\n").next().unwrap_or("");
    let mut lines = head.lines();
    let status_line = lines.next().unwrap_or("").to_string();
    let mut headers = HashMap::new();
    for line in lines {
        if let Some((k, v)) = line.split_once(':') {
            headers.insert(k.trim().to_ascii_lowercase(), v.trim().to_string());
        }
    }
    (status_line, headers)
}

/// Test server handle: App on a thread + its ephemeral port.
struct TestServer {
    port: u16,
    app: Arc<App>,
    state: Arc<AppState>,
    handle: Option<std::thread::JoinHandle<()>>,
}

impl TestServer {
    /// Build the app (in-memory store via rusqlite) with C
    /// interceptor order (logger → cache → negotiation → headers)
    /// + C capped routes, bind port 0, spawn accept loop.
    fn spawn() -> TestServer {
        Self::spawn_with(|_| {})
    }

    /// Like `spawn`, with a customization hook applied before the
    /// accept thread starts (caps, extra routes).
    fn spawn_with<F: FnOnce(&mut App)>(customize: F) -> TestServer {
        let store = TodoStore::from_connection(rusqlite::Connection::open_in_memory().unwrap())
            .expect("in-memory store");
        let state = Arc::new(AppState::new(Arc::new(store)));
        let mut app = App::new(0);
        app.set_static_dir(public_dir());
        app.set_state(Arc::clone(&state) as Arc<dyn std::any::Any + Send + Sync>);
        app.add_interceptor(
            "request-logger",
            Some(interceptors::log_before),
            Some(interceptors::log_after),
        );
        app.add_interceptor(
            "cache",
            Some(interceptors::cache_before),
            Some(interceptors::cache_after),
        );
        app.add_interceptor(
            "content-negotiation",
            Some(interceptors::content_negotiation_before),
            Some(interceptors::content_negotiation_after),
        );
        app.add_interceptor("common-headers", Some(interceptors::headers_before), None);
        app.add_route_with_limit("GET", "/api/todos", todo_handlers::list_todos, 16);
        app.add_route_with_limit("PUT", "/api/todos/reorder", todo_handlers::reorder_todos, 8);
        app.add_route_with_limit("GET", "/api/todos/:id", todo_handlers::get_todo, 32);
        app.add_route_with_policy("POST", "/api/todos", todo_handlers::create_todo, 8, 250);
        app.add_route_with_limit("PUT", "/api/todos/:id", todo_handlers::update_todo, 8);
        app.add_route_with_limit("DELETE", "/api/todos/:id", todo_handlers::delete_todo, 8);
        customize(&mut app);

        let port = app.port();
        assert!(port != 0, "ephemeral port must be learned via getsockname");
        let app = Arc::new(app);
        let accept_app = Arc::clone(&app);
        let handle = std::thread::Builder::new()
            .name("test-accept".into())
            .spawn(move || {
                let _ = accept_app.start_shared();
            })
            .expect("spawn accept thread");
        TestServer {
            port,
            app,
            state,
            handle: Some(handle),
        }
    }

    /// Graceful stop + join in C teardown order (stop → timed
    /// drain → destroy server → destroy LRU pool (joins SWR
    /// workers) → WAL checkpoint). Must complete well inside the
    /// budget.
    fn shutdown(mut self) {
        self.app.stop_shared();
        let _ = self.app.wait_clients_timeout(2000);
        self.app.destroy_server();
        self.state.cache.destroy();
        self.state.store.checkpoint_wal();
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

/// `public/` dir of this crate (for static serving tests).
fn public_dir() -> std::path::PathBuf {
    std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("public")
}

/// One-shot request with `Connection: close`, read to EOF.
fn request_close(port: u16, raw: &str) -> String {
    let c = connect(port);
    send_all(c.raw(), raw.as_bytes());
    read_until_close(c.raw(), 1_000_000)
}

#[test]
fn chunked_request_with_extension_and_trailer() {
    let srv = TestServer::spawn();
    let body = "{\"title\":\"chunked-wire\",\"priority\":2}";
    let req = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n\
         {:x}; foo=bar\r\n{}\r\n0\r\nX-Trailer: yes\r\n\r\n",
        body.len(),
        body
    );
    let resp = request_close(srv.port, &req);
    assert!(resp.starts_with("HTTP/1.1 201"), "resp={resp}");
    assert!(resp.contains("chunked-wire"), "resp={resp}");
    // Split-across-chunks variant.
    let part1 = "{\"title\":\"two-";
    let part2 = "chunks\",\"done\":false}";
    let req2 = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n\
         {:x}\r\n{}\r\n{:x}\r\n{}\r\n0\r\n\r\n",
        part1.len(),
        part1,
        part2.len(),
        part2
    );
    let resp2 = request_close(srv.port, &req2);
    assert!(resp2.starts_with("HTTP/1.1 201"), "resp2={resp2}");
    assert!(resp2.contains("two-chunks"), "resp2={resp2}");
    srv.shutdown();
}

#[test]
fn list_response_is_chunked_without_content_length() {
    let srv = TestServer::spawn();
    let body = "{\"title\":\"listed\"}";
    let seed = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n{:x}\r\n{}\r\n0\r\n\r\n",
        body.len(),
        body
    );
    let _ = request_close(srv.port, &seed);

    let resp = request_close(
        srv.port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let (status_line, headers) = parse_headers(&resp);
    assert!(status_line.contains("200"), "{status_line}");
    assert_eq!(
        headers.get("transfer-encoding").map(String::as_str),
        Some("chunked"),
        "headers={headers:?}"
    );
    assert!(
        !headers.contains_key("content-length"),
        "chunked list must not carry Content-Length: {headers:?}"
    );
    assert!(resp.contains("listed"), "{resp}");
    assert!(
        resp.ends_with("0\r\n\r\n"),
        "chunked terminator missing: {resp:?}"
    );

    // Non-list endpoint keeps Content-Length (entity GET).
    let resp = request_close(
        srv.port,
        "GET /api/todos/1 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let (_, headers) = parse_headers(&resp);
    assert!(
        headers.contains_key("content-length"),
        "entity GET should carry Content-Length: {headers:?}"
    );
    srv.shutdown();
}

#[test]
fn literal_wire_framing_status_and_lengths() {
    let srv = TestServer::spawn();
    let body = "{\"title\":\"wire\"}";
    let req = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        body.len(),
        body
    );
    let resp = request_close(srv.port, &req);
    assert!(resp.starts_with("HTTP/1.1 201 Created\r\n"), "{resp:?}");
    assert!(resp.contains("Connection: close\r\n"), "{resp:?}");
    assert!(
        resp.contains("X-Framework: FromScratchC-REST/1.0\r\n"),
        "{resp:?}"
    );
    let (_, headers) = parse_headers(&resp);
    let cl: usize = headers["content-length"].parse().unwrap();
    let (_, payload) = resp.split_once("\r\n\r\n").unwrap();
    assert_eq!(
        payload.len(),
        cl,
        "body must match Content-Length: {resp:?}"
    );
    srv.shutdown();
}

#[test]
fn keep_alive_second_request_same_connection() {
    let srv = TestServer::spawn();
    let c = connect(srv.port);
    send_all(c.raw(), b"GET /api/todos HTTP/1.1\r\nHost: x\r\n\r\n");
    let r1 = read_response(c.raw());
    assert!(r1.starts_with("HTTP/1.1 200"), "{r1}");
    assert!(r1.contains("Connection: keep-alive"), "{r1}");
    // Second request on the SAME connection.
    send_all(
        c.raw(),
        b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let r2 = read_response(c.raw());
    assert!(r2.starts_with("HTTP/1.1 200"), "{r2}");
    assert!(r2.contains("TODO Manager"), "static index: {r2}");
    srv.shutdown();
}

#[test]
fn http10_closes_and_malformed_closes() {
    let srv = TestServer::spawn();
    // HTTP/1.0 without keep-alive: server must close after response.
    let resp = request_close(srv.port, "GET /api/todos HTTP/1.0\r\nHost: x\r\n\r\n");
    assert!(resp.starts_with("HTTP/1.1 200"), "{resp}");
    assert!(resp.contains("Connection: close"), "{resp}");
    // Malformed request line: connection closed with no response.
    let resp = request_close(srv.port, "GARBAGE\r\n\r\n");
    assert!(resp.is_empty(), "malformed must close silently: {resp:?}");
    // Server still alive for the next connection.
    let resp = request_close(
        srv.port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 200"), "{resp}");
    srv.shutdown();
}

#[test]
fn oversized_body_gets_400_payload_too_large() {
    let srv = TestServer::spawn();
    let raw = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Length: {}\r\n\r\n",
        http11_server::core::http::MAX_BODY_SIZE + 1
    );
    let resp = request_close(srv.port, &raw);
    assert!(resp.starts_with("HTTP/1.1 400"), "{resp}");
    assert!(resp.contains("Payload too large"), "{resp}");
    srv.shutdown();
}

#[test]
fn traversal_and_unknown_and_static() {
    let srv = TestServer::spawn();
    // `..` substring -> 400 Invalid path (decoded upstream).
    let resp = request_close(
        srv.port,
        "GET /../src/main.rs HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 400"), "{resp}");
    assert!(resp.contains("{\"error\":\"Invalid path\"}"), "{resp}");
    assert!(!resp.contains("fn main"), "traversal leaked: {resp}");
    // Percent-encoded dots decode to `..` -> same 400.
    let resp = request_close(
        srv.port,
        "GET /%2e%2e/src/main.rs HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 400"), "{resp}");
    // GET / serves index.html.
    let resp = request_close(
        srv.port,
        "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 200"), "{resp}");
    assert!(resp.contains("TODO Manager"), "{resp}");
    assert!(resp.contains("text/html"), "{resp}");
    // Unknown path -> 404 JSON.
    let resp = request_close(
        srv.port,
        "GET /no-such-thing HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 404"), "{resp}");
    assert!(resp.contains("{\"error\":\"Not Found\"}"), "{resp}");
    srv.shutdown();
}

#[test]
fn negotiation_over_the_wire() {
    let srv = TestServer::spawn();
    let body = "{\"title\":\"wire-neg\"}";
    let seed = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        body.len(),
        body
    );
    let _ = request_close(srv.port, &seed);

    let plain = request_close(
        srv.port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\nConnection: close\r\n\r\n",
    );
    assert!(plain.contains("text/plain"), "{plain}");
    assert!(plain.contains("count:"), "{plain}");
    assert!(plain.contains("wire-neg"), "{plain}");
    assert!(plain.contains("Vary: Accept"), "{plain}");

    let xml = request_close(
        srv.port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: application/xml\r\nConnection: close\r\n\r\n",
    );
    assert!(xml.contains("406"), "{xml}");
    assert!(xml.contains("Vary: Accept"), "{xml}");
    assert!(xml.contains("406 Not Acceptable"), "{xml}");
    srv.shutdown();
}

#[test]
fn full_crud_and_reorder_over_raw_sockets() {
    let srv = TestServer::spawn();
    let port = srv.port;
    // CREATE a, b.
    let mk = |title: &str| -> i64 {
        let body = format!("{{\"title\":\"{title}\"}}");
        let req = format!(
            "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
             Content-Length: {}\r\nConnection: close\r\n\r\n{}",
            body.len(),
            body
        );
        let resp = request_close(port, &req);
        assert!(resp.starts_with("HTTP/1.1 201"), "{resp}");
        let id: i64 = resp
            .split("\"id\":")
            .nth(1)
            .unwrap()
            .split(',')
            .next()
            .unwrap()
            .trim()
            .parse()
            .unwrap();
        id
    };
    let a = mk("ra");
    let b = mk("rb");

    // REORDER b,a (done=false): list order must become b,a.
    let body = format!("{{\"done\":false,\"ids\":[{b},{a}]}}");
    let req = format!(
        "PUT /api/todos/reorder HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        body.len(),
        body
    );
    let resp = request_close(port, &req);
    assert!(resp.contains("\"reordered\":true"), "{resp}");

    let list = request_close(
        port,
        "GET /api/todos?page=1&per_page=1 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let first: i64 = list
        .split("\"id\":")
        .nth(1)
        .unwrap()
        .split(',')
        .next()
        .unwrap()
        .trim()
        .parse()
        .unwrap();
    assert_eq!(first, b, "reorder first={first} want {b}: {list}");

    // UPDATE a -> done:true; GET reflects it.
    let body = "{\"done\":true}";
    let req = format!(
        "PUT /api/todos/{a} HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        body.len(),
        body
    );
    let resp = request_close(port, &req);
    assert!(resp.contains("\"done\":true"), "{resp}");

    // DELETE a -> {"deleted":true}; GET -> 404 TODO not found.
    let req = format!("DELETE /api/todos/{a} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    let resp = request_close(port, &req);
    assert!(resp.contains("\"deleted\":true"), "{resp}");
    let req = format!("GET /api/todos/{a} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    let resp = request_close(port, &req);
    assert!(resp.starts_with("HTTP/1.1 404"), "{resp}");
    assert!(resp.contains("TODO not found"), "{resp}");
    srv.shutdown();
}

#[test]
fn graceful_shutdown_closes_port() {
    let srv = TestServer::spawn();
    let port = srv.port;
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.contains("200"), "{resp}");
    srv.shutdown();
    // Port must now refuse new connections (bounded wait).
    let deadline = std::time::Instant::now() + Duration::from_secs(3);
    loop {
        // WHY unsafe: socket/connect probe with the same loopback
        // setup as connect(); fd closed immediately.
        let fd = unsafe { libc::socket(libc::AF_INET, libc::SOCK_STREAM, 0) };
        let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
        addr.sin_family = libc::AF_INET as libc::sa_family_t;
        addr.sin_port = libc::htons(port);
        addr.sin_addr.s_addr = libc::htonl(0x7f00_0001);
        let rc = unsafe {
            libc::connect(
                fd,
                &addr as *const libc::sockaddr_in as *const libc::sockaddr,
                std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
            )
        };
        unsafe {
            libc::close(fd);
        }
        if rc != 0 {
            break; // refused: port closed
        }
        assert!(
            std::time::Instant::now() < deadline,
            "port still open after shutdown"
        );
        std::thread::sleep(Duration::from_millis(50));
    }
}

// ---------------------------------------------------------------------------
// Cache-feature integration tests (C test_http11_server.sh Test 5 +
// test_route_queue_timeout.c / test_http_drain.c shapes, over real wires).
// ---------------------------------------------------------------------------

/// Seed one todo via chunked POST (Connection: close) and return its id.
fn seed_todo(port: u16, title: &str) -> i64 {
    let body = format!("{{\"title\":\"{title}\"}}");
    let req = format!(
        "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        body.len(),
        body
    );
    let resp = request_close(port, &req);
    assert!(resp.starts_with("HTTP/1.1 201"), "seed failed: {resp}");
    resp.split("\"id\":")
        .nth(1)
        .unwrap()
        .split(',')
        .next()
        .unwrap()
        .trim()
        .parse()
        .unwrap()
}

#[test]
fn cache_control_etag_last_modified_and_304_over_wire() {
    let srv = TestServer::spawn();
    let port = srv.port;
    let id = seed_todo(port, "cache-wire");

    // List validators.
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let (status, headers) = parse_headers(&resp);
    assert!(status.contains("200"), "{status}");
    assert_eq!(
        headers.get("cache-control").map(String::as_str),
        Some("public, max-age=0, must-revalidate, stale-while-revalidate=30"),
        "headers={headers:?}"
    );
    let lm = headers
        .get("last-modified")
        .cloned()
        .expect("list Last-Modified");
    assert!(lm.ends_with("GMT"), "LM={lm}");
    let etag = headers.get("etag").cloned().expect("list ETag");
    assert!(etag.starts_with("W/\""), "etag={etag}");
    assert!(headers.contains_key("vary"), "Vary present");
    assert_eq!(headers.get("x-cache").map(String::as_str), Some("MISS"));

    // If-None-Match -> 304 with preservation + empty non-chunked body.
    let req = format!(
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: {etag}\r\nConnection: close\r\n\r\n"
    );
    let resp = request_close(port, &req);
    assert!(resp.starts_with("HTTP/1.1 304"), "{resp:?}");
    let (_, h304) = parse_headers(&resp);
    assert_eq!(h304.get("etag"), Some(&etag));
    assert_eq!(h304.get("last-modified"), Some(&lm));
    assert_eq!(
        h304.get("cache-control").map(String::as_str),
        Some("public, max-age=0, must-revalidate, stale-while-revalidate=30")
    );
    assert_eq!(h304.get("content-length").map(String::as_str), Some("0"));
    assert!(
        !h304.contains_key("transfer-encoding"),
        "304 must not be chunked"
    );

    // Variant isolation: plain-text ETag differs from JSON ETag.
    let plain = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\nConnection: close\r\n\r\n",
    );
    let (_, ph) = parse_headers(&plain);
    let petag = ph.get("etag").cloned().expect("plain ETag");
    assert_ne!(petag, etag, "plain vs JSON validators must differ");
    let req = format!(
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\nIf-None-Match: {petag}\r\nConnection: close\r\n\r\n"
    );
    assert!(request_close(port, &req).starts_with("HTTP/1.1 304"));
    // JSON tag does not validate the plain variant.
    let req = format!(
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\nIf-None-Match: {etag}\r\nConnection: close\r\n\r\n"
    );
    assert!(request_close(port, &req).starts_with("HTTP/1.1 200"));

    // IMS fallback + precedence + malformed-ignored.
    let req = format!(
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: {lm}\r\nConnection: close\r\n\r\n"
    );
    assert!(
        request_close(port, &req).starts_with("HTTP/1.1 304"),
        "IMS==LM"
    );
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 304"), "future IMS: {resp:?}");
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: not-a-date\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 200"), "malformed IMS ignored");
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: \"stale\"\r\nIf-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 200"), "INM precedence: {resp:?}");

    // Single: private/max-age=5 + body-derived LM.
    let one = request_close(
        port,
        &format!("GET /api/todos/{id} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"),
    );
    let (_, oh) = parse_headers(&one);
    assert_eq!(
        oh.get("cache-control").map(String::as_str),
        Some("private, max-age=5, must-revalidate, stale-while-revalidate=15")
    );
    assert!(oh.contains_key("last-modified"), "single LM: {oh:?}");
    assert!(oh.get("etag").unwrap().starts_with("W/\""));

    // Mutation: no-store (and it invalidates the LRU — see OIC test).
    let body = "{\"done\":true}";
    let req = format!(
        "PUT /api/todos/{id} HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n\
         Content-Length: {}\r\nConnection: close\r\n\r\n{}",
        body.len(),
        body
    );
    let resp = request_close(port, &req);
    let (_, mh) = parse_headers(&resp);
    assert_eq!(
        mh.get("cache-control").map(String::as_str),
        Some("no-store")
    );

    srv.shutdown();
}

#[test]
fn request_directives_suppress_304_over_wire() {
    let srv = TestServer::spawn();
    let port = srv.port;
    let _ = seed_todo(port, "directives");
    let list = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let (_, headers) = parse_headers(&list);
    let etag = headers.get("etag").unwrap().clone();

    for (cc, want) in [
        ("no-cache", 200),
        ("max-age=0", 200),
        ("no-store", 200),
        ("max-age=60", 304),   // non-blocking: validators govern
        ("max-stale=60", 304), // inert at an origin
    ] {
        let req = format!(
            "GET /api/todos HTTP/1.1\r\nHost: x\r\nIf-None-Match: {etag}\r\nCache-Control: {cc}\r\nConnection: close\r\n\r\n"
        );
        let resp = request_close(port, &req);
        assert!(
            resp.starts_with(&format!("HTTP/1.1 {want}")),
            "CC={cc} want {want}: {resp:?}"
        );
    }
    srv.shutdown();
}

#[test]
fn only_if_cached_hit_then_mutation_miss_over_wire() {
    let srv = TestServer::spawn();
    let port = srv.port;
    let _ = seed_todo(port, "oic-wire");
    // Populate.
    let _ = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    // HIT (+ Age, stored ETag; list max-age=0 + age 0/1 -> plain HIT).
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 200"), "{resp:?}");
    let (_, h) = parse_headers(&resp);
    assert_eq!(h.get("x-cache").map(String::as_str), Some("HIT"));
    assert!(h.contains_key("age"), "Age present: {h:?}");
    assert!(h.contains_key("etag"), "stored ETag: {h:?}");
    assert!(resp.contains("oic-wire"), "HIT body is the stored 200");

    // Mutate -> prefix invalidation -> MISS 504.
    let _ = seed_todo(port, "oic-invalidate");
    let resp = request_close(
        port,
        "GET /api/todos HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n",
    );
    assert!(resp.starts_with("HTTP/1.1 504"), "{resp:?}");
    let (_, h) = parse_headers(&resp);
    assert_eq!(h.get("cache-control").map(String::as_str), Some("no-store"));
    assert_eq!(h.get("x-cache").map(String::as_str), Some("MISS"));
    assert!(!h.contains_key("etag"), "504 must not carry ETag");
    srv.shutdown();
}

#[test]
fn single_swr_stale_revalidating_then_hit_over_wire() {
    let srv = TestServer::spawn();
    let port = srv.port;
    let id = seed_todo(port, "swr-wire");
    // Populate the single entry.
    let one = request_close(
        port,
        &format!("GET /api/todos/{id} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"),
    );
    assert!(one.starts_with("HTTP/1.1 200"));
    // Age the entry past max-age (5s) but inside SWR (5..=20]:
    // rewind stored_at via a direct LRU put of the stored snapshot
    // with stored_at = now-10 (same shape the origin stored).
    let key = format!("GET:/api/todos/{id}:0");
    {
        let mut snap = srv.state.cache.get(&key).expect("populated entry present");
        snap.stored_at = http11_server::core::lru_cache::now_unix_seconds() - 10;
        srv.state.cache.put(&key, &snap);
    }
    let resp = request_close(
        port,
        &format!(
            "GET /api/todos/{id} HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n"
        ),
    );
    assert!(resp.starts_with("HTTP/1.1 200"), "{resp:?}");
    let (_, h) = parse_headers(&resp);
    assert_eq!(
        h.get("x-cache").map(String::as_str),
        Some("STALE-REVALIDATING")
    );
    let age: i64 = h.get("age").unwrap().parse().unwrap();
    assert!(age >= 9, "aged entry age={age}");

    // Background refresh lands -> subsequent HIT with small Age.
    let deadline = std::time::Instant::now() + Duration::from_secs(5);
    let mut hit_age: Option<i64> = None;
    while std::time::Instant::now() < deadline {
        let resp = request_close(
            port,
            &format!(
                "GET /api/todos/{id} HTTP/1.1\r\nHost: x\r\nCache-Control: only-if-cached\r\nConnection: close\r\n\r\n"
            ),
        );
        let (_, h) = parse_headers(&resp);
        let a: i64 = h.get("age").and_then(|v| v.parse().ok()).unwrap_or(-1);
        if h.get("x-cache").map(String::as_str) == Some("HIT") && a <= 2 {
            hit_age = Some(a);
            break;
        }
        std::thread::sleep(Duration::from_millis(20));
    }
    assert!(hit_age.is_some(), "SWR refresh must land a fresh HIT");
    srv.shutdown();
}

/// Gate for the `/work` test handler: counts entries, holds
/// entrants until released (manual barrier mode). Each queue test
/// installs a FRESH gate into the handler's `OnceLock` slot before
/// spawning its server (tests in this file may run in parallel, so
/// the slot is swapped under a lock and each server's handler
/// reads the gate current at ITS dispatch time — the C harness
/// used per-test `user_data` gates; the OnceLock + lock pairing
/// here preserves that isolation because tests install their gate
/// before any request reaches the handler).
struct Gate {
    lock: std::sync::Mutex<(bool, bool, usize)>, // (entered, released, invocations)
    cond: std::sync::Condvar,
}

impl Gate {
    fn new() -> Gate {
        Gate {
            lock: std::sync::Mutex::new((false, false, 0)),
            cond: std::sync::Condvar::new(),
        }
    }

    fn wait_until_entered(&self) {
        let mut g = self.lock.lock().unwrap();
        while !g.0 {
            g = self.cond.wait(g).unwrap();
        }
    }

    fn release(&self) {
        let mut g = self.lock.lock().unwrap();
        g.1 = true;
        self.cond.notify_all();
    }

    fn invocations(&self) -> usize {
        self.lock.lock().unwrap().2
    }
}

static GATE: std::sync::Mutex<Option<Arc<Gate>>> = std::sync::Mutex::new(None);

/// Serializes the three queue tests: they share the handler's
/// gate slot (plain `fn` handlers have no `user_data` in Rust, so
/// the C harness's per-test gate pointer becomes this slot).
/// Holding this mutex for a test's whole body guarantees its
/// `/work` requests can only ever reach its own gate, even though
/// cargo runs tests in parallel. (C ran its queue scenarios
/// sequentially in one process, so no such lock was needed there.)
static QUEUE_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

fn install_gate() -> Arc<Gate> {
    let g = Arc::new(Gate::new());
    *GATE.lock().unwrap() = Some(Arc::clone(&g));
    g
}

fn gate_handler(
    _ctx: &http11_server::core::rest::Context,
    res: &mut http11_server::core::http::Response,
) {
    let gate = {
        let slot = GATE.lock().unwrap();
        slot.as_ref().expect("gate installed").clone()
    };
    let mut g = gate.lock.lock().unwrap();
    g.2 += 1;
    g.0 = true;
    gate.cond.notify_all();
    while !g.1 {
        g = gate.cond.wait(g).unwrap();
    }
    drop(g);
    res.set_json(200, "{\"ok\":true}");
}

/// One gated server: `/work` capped at 1 with the given queue wait.
/// Returns the server plus its fresh gate.
fn gated_spawn(wait_timeout_ms: u64) -> (TestServer, Arc<Gate>) {
    let gate = install_gate();
    let srv = TestServer::spawn_with(move |app| {
        app.add_route_with_policy("GET", "/work", gate_handler, 1, wait_timeout_ms);
    });
    (srv, gate)
}

fn get_status_and_retry(port: u16, path: &str) -> (i32, bool) {
    let req = format!("GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    let resp = request_close(port, &req);
    let status: i32 = resp
        .split_whitespace()
        .nth(1)
        .and_then(|s| s.parse().ok())
        .unwrap_or(0);
    let has_retry = resp.to_ascii_lowercase().contains("retry-after:");
    (status, has_retry)
}

#[test]
fn route_queue_admits_waiter_on_release_200() {
    let _queue_guard = QUEUE_TEST_LOCK.lock().unwrap();
    let (srv, gate) = gated_spawn(500);
    let port = srv.port;
    // c1 holds the sole permit (manual barrier).
    let c1 = std::thread::spawn(move || get_status_and_retry(port, "/work"));
    gate.wait_until_entered();
    // c2 queues behind c1; release after 120ms (< 500ms budget).
    let c2 = std::thread::spawn(move || get_status_and_retry(port, "/work"));
    std::thread::sleep(Duration::from_millis(120));
    gate.release();
    let (s1, _) = c1.join().unwrap();
    let (s2, _) = c2.join().unwrap();
    assert_eq!(s1, 200);
    assert_eq!(s2, 200, "queued waiter admitted on release");
    assert_eq!(gate.invocations(), 2);
    srv.shutdown();
}

#[test]
fn route_queue_timeout_429_with_retry_after() {
    let _queue_guard = QUEUE_TEST_LOCK.lock().unwrap();
    let (srv, gate) = gated_spawn(80);
    let port = srv.port;
    let c1 = std::thread::spawn(move || get_status_and_retry(port, "/work"));
    gate.wait_until_entered();
    let c2 = std::thread::spawn(move || get_status_and_retry(port, "/work"));
    // Exceed the 80ms budget while c1 still holds the slot.
    std::thread::sleep(Duration::from_millis(250));
    gate.release();
    let (s1, _) = c1.join().unwrap();
    let (s2, retry2) = c2.join().unwrap();
    assert_eq!(s1, 200);
    assert_eq!(s2, 429, "waiter past wait_timeout_ms -> 429");
    assert!(retry2, "429 carries Retry-After");
    assert_eq!(
        gate.invocations(),
        1,
        "timed-out waiter never ran the handler"
    );
    srv.shutdown();
}

#[test]
fn route_queue_shutdown_wakes_waiter_with_503() {
    let _queue_guard = QUEUE_TEST_LOCK.lock().unwrap();
    let (srv, gate) = gated_spawn(30_000);
    let port = srv.port;
    let c1 = std::thread::spawn(move || get_status_and_retry(port, "/work"));
    gate.wait_until_entered();
    let c2 = std::thread::spawn(move || get_status_and_retry(port, "/work"));
    std::thread::sleep(Duration::from_millis(150)); // c2 parked in the queue
    // Release c1 from a helper so stop()'s join can drain it, while
    // rest_app_stop broadcasts slot_freed -> c2 answers 503.
    let rel_gate = gate.clone();
    let rel = std::thread::spawn(move || {
        std::thread::sleep(Duration::from_millis(200));
        rel_gate.release();
    });
    srv.app.stop_shared();
    let _ = rel.join();
    let (s2, retry2) = c2.join().unwrap();
    let (s1, _) = c1.join().unwrap();
    assert!(
        s2 == 503 || s2 == 0,
        "shutdown waiter -> 503 (or force-close 0), got {s2}"
    );
    if s2 == 503 {
        assert!(retry2, "503 carries Retry-After: 1");
    }
    assert_eq!(s1, 200);
    assert_eq!(gate.invocations(), 1);
    // Finish teardown (stop already ran; drain/destroy/pool/DB).
    let _ = srv.app.wait_clients_timeout(2000);
    srv.app.destroy_server();
    srv.state.cache.destroy();
    srv.state.store.checkpoint_wal();
}

#[test]
fn global_thread_cap_parks_third_connection_over_wire() {
    // Cap 2 at the server level: the third TCP connect completes in
    // the backlog but gets no client thread (no response) until the
    // cap is raised; the parked fd is held, never dropped.
    let srv = TestServer::spawn_with(|app| app.set_max_threads(2));
    let port = srv.port;
    // Two keep-alive connections fill both slots (each sends one
    // request, reads its response, stays open).
    let mut conns = Vec::new();
    for _ in 0..2 {
        let c = connect(port);
        send_all(c.raw(), b"GET /api/todos HTTP/1.1\r\nHost: x\r\n\r\n");
        let r = read_response(c.raw());
        assert!(r.starts_with("HTTP/1.1 200"), "{r}");
        conns.push(c);
    }
    // Third connection: backlog-completed but parked at the cap —
    // no response within a short window.
    let third = connect(port);
    send_all(
        third.raw(),
        b"GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    );
    let mut tv: libc::timeval = unsafe { std::mem::zeroed() };
    tv.tv_usec = 300_000;
    // WHY unsafe: tv is a live timeval whose size matches len.
    unsafe {
        libc::setsockopt(
            third.raw(),
            libc::SOL_SOCKET,
            libc::SO_RCVTIMEO,
            &tv as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
    }
    let mut buf = [0u8; 64];
    // WHY unsafe: buf is a live stack buffer; recv writes at most its size.
    let n = unsafe {
        libc::recv(
            third.raw(),
            buf.as_mut_ptr() as *mut libc::c_void,
            buf.len(),
            0,
        )
    };
    assert!(
        n <= 0,
        "parked connection must get no response yet, got {n}"
    );
    // Raise the cap: the parked accept loop admits promptly.
    srv.app.set_max_threads(0);
    // Restore a generous timeout and read the queued response.
    let mut tv2: libc::timeval = unsafe { std::mem::zeroed() };
    tv2.tv_sec = 3;
    // WHY unsafe: same timeval contract as above.
    unsafe {
        libc::setsockopt(
            third.raw(),
            libc::SOL_SOCKET,
            libc::SO_RCVTIMEO,
            &tv2 as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
    }
    let resp = read_until_close(third.raw(), 1_000_000);
    assert!(
        resp.starts_with("HTTP/1.1 200"),
        "admitted after raise: {resp:?}"
    );
    drop(conns);
    drop(third);
    srv.shutdown();
}
