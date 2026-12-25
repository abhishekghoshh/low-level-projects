//! HTTP/1.1 wire parsing and response framing.
//!
//! Port of C `src/core/http.c` + the constants/types in
//! `include/http.h`. This module owns everything about *bytes on the
//! wire*: request-line/header/query parsing, chunked *and*
//! Content-Length body decoding, keep-alive resolution, response
//! header/body serialization (Content-Length XOR chunked), the
//! 1024-byte chunk splitter for buffered chunked responses, the MIME
//! table, and static-file serving.
//!
//! Limits mirror `http.h` exactly (see the constants below). Parsing
//! is total and lossy-free where C was: invalid `%` escapes stay
//! literal, header lines without a colon are skipped, header/query
//! tables silently stop growing at their caps — all C behaviours,
//! kept on purpose rather than "fixed", because the shell smoke and
//! the frontend were tuned against them.

use std::io;
use std::os::unix::io::RawFd;
use std::path::Path;

use super::socket;

/// Max stored headers per request/response (C `HTTP_MAX_HEADERS`).
pub const MAX_HEADERS: usize = 64;
/// Max stored query pairs per request (C `HTTP_MAX_QUERY_PARAMS`).
pub const MAX_QUERY_PARAMS: usize = 32;
/// Max method-token bytes incl. conceptual NUL (C `HTTP_MAX_METHOD_LEN`).
pub const MAX_METHOD_LEN: usize = 16;
/// Max path/target bytes incl. conceptual NUL (C `HTTP_MAX_PATH_LEN`).
pub const MAX_PATH_LEN: usize = 1024;
/// Request body cap in bytes; larger → `ParseError::Oversized` (C -2).
pub const MAX_BODY_SIZE: usize = 4 * 1024 * 1024;
/// Graceful drain budget in seconds (C `HTTP_SHUTDOWN_DRAIN_SECONDS`).
pub const SHUTDOWN_DRAIN_SECONDS: u64 = 5;

/// Why a request parse failed; mirrors the C `0 / -1 / -2` return codes.
#[derive(Debug)]
pub enum ParseError {
    /// Generic parse/IO failure (C `-1`): malformed line, EOF mid-request,
    /// recv error/timeout. The server closes the connection silently.
    Failed(io::Error),
    /// Body exceeds [`MAX_BODY_SIZE`] (C `-2`): the server answers
    /// `400 {"error":"Payload too large"}` and closes.
    Oversized,
}

impl std::fmt::Display for ParseError {
    /// Human-readable parse failure (logs only; never sent to clients).
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            ParseError::Failed(e) => write!(f, "request parse failed: {e}"),
            ParseError::Oversized => write!(f, "request body too large"),
        }
    }
}

impl std::error::Error for ParseError {}

impl From<io::Error> for ParseError {
    /// Wrap an io error as a generic parse failure (C `-1` paths).
    fn from(e: io::Error) -> ParseError {
        ParseError::Failed(e)
    }
}

fn failed(msg: &str) -> ParseError {
    // Build a generic parse failure from a static message.
    ParseError::Failed(io::Error::new(io::ErrorKind::InvalidData, msg.to_string()))
}

/// A fully parsed HTTP request (C `http_request_t`).
///
/// `raw_target` is the target exactly as sent;
/// `path` is URL-decoded with the query stripped (routing key).
/// Strings are lossy UTF-8 (invalid bytes in headers/path become
/// U+FFFD rather than failing the parse — C kept raw bytes; see §9).
#[derive(Debug, Clone)]
pub struct Request {
    pub method: String,
    pub raw_target: String,
    pub path: String,
    pub version: String,
    pub headers: Vec<(String, String)>,
    pub query: Vec<(String, String)>,
    pub body: Vec<u8>,
    pub keep_alive: bool,
    pub client_ip: String,
}

impl Request {
    /// Empty request; keep-alive defaults to true (HTTP/1.1), C parity.
    pub fn new() -> Request {
        Request {
            method: String::new(),
            raw_target: String::new(),
            path: String::new(),
            version: String::new(),
            headers: Vec::new(),
            query: Vec::new(),
            body: Vec::new(),
            keep_alive: true,
            client_ip: String::new(),
        }
    }

    /// Case-insensitive header lookup, first match wins (C parity).
    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(k, _)| k.eq_ignore_ascii_case(name))
            .map(|(_, v)| v.as_str())
    }

    /// Case-sensitive query lookup, first match wins (C parity).
    pub fn query(&self, key: &str) -> Option<&str> {
        self.query
            .iter()
            .find(|(k, _)| k == key)
            .map(|(_, v)| v.as_str())
    }
}

impl Default for Request {
    /// Default = [`Request::new`] (empty, keep-alive true).
    fn default() -> Request {
        Request::new()
    }
}

/// An HTTP response under construction (C `http_response_t`).
///
/// `chunked` switches sending from Content-Length framing to chunked
/// framing. The extension over C is `sent`: when the static fallback
/// has already written the response directly to the socket, dispatch
/// sets it so the server loop does not send a second (empty 200)
/// response — the C code signalled this with `status_code = 0`, which
/// also suppressed after-interceptors; we keep the `sent` flag but let
/// after-hooks still run (they no-op on `sent`, see rest.rs).
#[derive(Debug, Clone)]
pub struct Response {
    pub status_code: i32,
    pub status_text: String,
    pub headers: Vec<(String, String)>,
    pub body: Vec<u8>,
    pub chunked: bool,
    /// True once the response bytes have been written to the socket
    /// by the static fallback (server loop must not re-send).
    pub sent: bool,
}

impl Response {
    /// `200 OK`, no headers/body (C `http_response_init`).
    pub fn new() -> Response {
        Response {
            status_code: 200,
            status_text: "OK".to_string(),
            headers: Vec::new(),
            body: Vec::new(),
            chunked: false,
            sent: false,
        }
    }

    /// Set status code + reason phrase (C `http_response_set_status`).
    pub fn set_status(&mut self, code: i32, text: &str) {
        self.status_code = code;
        self.status_text = text.to_string();
    }

    /// Set a header, replacing any existing one case-insensitively;
    /// beyond [`MAX_HEADERS`] entries the set is silently dropped (C parity).
    pub fn set_header(&mut self, name: &str, value: &str) {
        if let Some(slot) = self
            .headers
            .iter_mut()
            .find(|(k, _)| k.eq_ignore_ascii_case(name))
        {
            slot.1 = value.to_string();
            return;
        }
        if self.headers.len() < MAX_HEADERS {
            self.headers.push((name.to_string(), value.to_string()));
        }
    }

    /// Case-insensitive header lookup, first match wins.
    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(k, _)| k.eq_ignore_ascii_case(name))
            .map(|(_, v)| v.as_str())
    }

    /// Copy `body` and set Content-Type when given (C `http_response_set_body`).
    pub fn set_body(&mut self, content_type: Option<&str>, body: &[u8]) {
        self.body.clear();
        self.body.extend_from_slice(body);
        if let Some(ct) = content_type {
            self.set_header("Content-Type", ct);
        }
    }

    /// Set a JSON response: phrase by code + `application/json` body.
    ///
    /// Phrase table is C's exactly: 201 Created, 204 No Content,
    /// 400 Bad Request, 404 Not Found, 500 Internal Server Error,
    /// everything else (incl. 406 set directly elsewhere, 200)
    /// "OK" unless the caller set a status explicitly afterwards.
    /// Empty JSON becomes `"{}"` (C).
    pub fn set_json(&mut self, status_code: i32, json: &str) {
        let text = match status_code {
            201 => "Created",
            204 => "No Content",
            400 => "Bad Request",
            404 => "Not Found",
            500 => "Internal Server Error",
            _ => "OK",
        };
        self.set_status(status_code, text);
        let body = if json.is_empty() { "{}" } else { json };
        self.set_body(Some("application/json; charset=utf-8"), body.as_bytes());
    }
}

impl Default for Response {
    /// Default = [`Response::new`] (200 OK, empty).
    fn default() -> Response {
        Response::new()
    }
}

/// Trim ASCII whitespace from both ends (C `trim_ws`).
pub fn trim_ws(s: &str) -> &str {
    s.trim_matches(|c: char| c.is_ascii_whitespace())
}

/// URL-decode in place semantics: `+`→space, `%XX`→byte (hex).
///
/// Invalid `%` sequences (non-hex following digits) are copied
/// literally — C `url_decode_inplace` behaviour. Returns a String;
/// decoded bytes that are not valid UTF-8 become U+FFFD (documented
/// deviation: C kept raw bytes in a C string).
pub fn url_decode(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out: Vec<u8> = Vec::with_capacity(bytes.len());
    let mut i = 0usize;
    while i < bytes.len() {
        match bytes[i] {
            b'+' => {
                out.push(b' ');
                i += 1;
            }
            b'%' if i + 2 < bytes.len()
                && (bytes[i + 1] as char).is_ascii_hexdigit()
                && (bytes[i + 2] as char).is_ascii_hexdigit() =>
            {
                let hex = std::str::from_utf8(&bytes[i + 1..i + 3]).unwrap_or("00");
                out.push(u8::from_str_radix(hex, 16).unwrap_or(b'%'));
                i += 3;
            }
            b => {
                out.push(b);
                i += 1;
            }
        }
    }
    String::from_utf8_lossy(&out).into_owned()
}

/// Parse a query string (`a=1&b=2`) into decoded pairs (C parity).
///
/// Pairs without `=` are skipped (C `strchr` check); keys and values
/// are URL-decoded; at most [`MAX_QUERY_PARAMS`] pairs are kept.
/// Empty segments (`&&`) yield no pair with `=` and are skipped.
pub fn parse_query_string(qs: &str) -> Vec<(String, String)> {
    let mut out: Vec<(String, String)> = Vec::new();
    if qs.is_empty() {
        return out;
    }
    for pair in qs.split('&') {
        if out.len() >= MAX_QUERY_PARAMS {
            break;
        }
        let Some(eq) = pair.find('=') else { continue };
        out.push((url_decode(&pair[..eq]), url_decode(&pair[eq + 1..])));
    }
    out
}

/// True iff a Transfer-Encoding value contains a `chunked` token.
///
/// Comma-separated tokens, whitespace-trimmed, case-insensitive —
/// C `strcasestr_token_chunked`, ported exactly.
pub fn has_chunked_token(hdr: &str) -> bool {
    hdr.split(',')
        .any(|tok| trim_ws(tok).eq_ignore_ascii_case("chunked"))
}

/// Read one CRLF-or-LF terminated line off the socket as a String.
///
/// Wrapper over [`socket::read_line`] (byte-wise recv): `Ok(None)`
/// means clean EOF before any byte; partial-then-EOF returns the
/// partial line (the parser then typically fails on missing tokens).
fn read_line_str(fd: RawFd) -> Result<Option<String>, ParseError> {
    match socket::read_line(fd, 8192)? {
        None => Ok(None),
        Some(bytes) => Ok(Some(String::from_utf8_lossy(&bytes).into_owned())),
    }
}

/// Decode a chunked request body (C `read_chunked_body`).
///
/// Per chunk: hex size line (`;ext` stripped, whitespace tolerated)
/// → payload → trailing CRLF (consumed via read_line like C).
/// A 0-size chunk ends the body; trailer lines are consumed to the
/// blank line. Total > [`MAX_BODY_SIZE`] → [`ParseError::Oversized`]
/// (returned as soon as the offending size line is seen, C parity —
/// the rest of the body is *not* drained, but the connection closes
/// anyway because the server answers 400 then closes).
fn read_chunked_body(fd: RawFd) -> Result<Vec<u8>, ParseError> {
    let mut body: Vec<u8> = Vec::new();
    loop {
        let size_line = match read_line_str(fd)? {
            Some(l) => l,
            None => return Err(failed("eof in chunk size")),
        };
        let size_part = trim_ws(size_line.split(';').next().unwrap_or(""));
        if size_part.is_empty() {
            return Err(failed("empty chunk size"));
        }
        let chunk_size =
            u64::from_str_radix(size_part, 16).map_err(|_| failed("bad chunk size"))? as usize;
        if chunk_size == 0 {
            // Consume trailers to the blank line (C parity).
            loop {
                let trailer = match read_line_str(fd)? {
                    Some(l) => l,
                    None => return Err(failed("eof in chunk trailers")),
                };
                if trailer == "\r\n" || trailer == "\n" {
                    break;
                }
            }
            return Ok(body);
        }
        if body.len() + chunk_size > MAX_BODY_SIZE {
            return Err(ParseError::Oversized);
        }
        let payload = socket::recv_exact(fd, chunk_size)?;
        if payload.len() != chunk_size {
            return Err(failed("eof in chunk payload"));
        }
        body.extend_from_slice(&payload);
        // Consume the chunk-trailing CRLF. C reads a line (up to 3
        // bytes buffered); we read a line the same way.
        match read_line_str(fd)? {
            Some(_) => {}
            None => return Err(failed("eof after chunk")),
        }
    }
}

/// Parse one request (line, headers, body) from a socket.
///
/// Port of `http_parse_request`, step for step:
/// 1. `getpeername` fills `client_ip` (via [`socket::peer_ip`]).
/// 2. Request line: first three whitespace-separated tokens are
///    method/target/version (`" \t\r\n"` delimiters like C strtok);
///    all three required. Method is capped at [`MAX_METHOD_LEN`]-1
///    bytes, target/path at [`MAX_PATH_LEN`]-1 (C snprintf bounds).
/// 3. Target split at first `?`: left = path, right = query string
///    (parsed by [`parse_query_string`]). Path is URL-decoded.
/// 4. Headers to the blank line: colon-split, key/value trimmed,
///    lines without a colon skipped, table capped at [`MAX_HEADERS`].
/// 5. Keep-alive: HTTP/1.0 ⇒ only `Connection: keep-alive`;
///    everything else ⇒ unless `Connection: close` (case-insensitive).
/// 6. Body: chunked wins when Transfer-Encoding has a `chunked`
///    token; else Content-Length exact read, capped at
///    [`MAX_BODY_SIZE`] ([`ParseError::Oversized`] beyond that).
pub fn parse_request(fd: RawFd) -> Result<Request, ParseError> {
    let mut req = Request::new();
    req.client_ip = socket::peer_ip(fd);

    let line = match read_line_str(fd)? {
        Some(l) => l,
        None => return Err(failed("eof before request line")),
    };
    let mut toks = line.split([' ', '\t', '\r', '\n']);
    // strtok skips runs of delimiters; split() yields empties for
    // runs — filter them to match strtok tokenization.
    let method = toks.by_ref().find(|t| !t.is_empty());
    let target = toks.by_ref().find(|t| !t.is_empty());
    let version = toks.by_ref().find(|t| !t.is_empty());
    let (Some(method), Some(target), Some(version)) = (method, target, version) else {
        return Err(failed("malformed request line"));
    };
    req.method = method.chars().take(MAX_METHOD_LEN - 1).collect();
    req.raw_target = target.chars().take(MAX_PATH_LEN - 1).collect();
    req.version = version.chars().take(MAX_PATH_LEN - 1).collect();

    let (path_part, query_part) = match req.raw_target.find('?') {
        Some(q) => {
            let (p, rest) = req.raw_target.split_at(q);
            (p.to_string(), Some(rest[1..].to_string()))
        }
        None => (req.raw_target.clone(), None),
    };
    if let Some(qs) = query_part {
        req.query = parse_query_string(&qs);
    }
    req.path = url_decode(&path_part)
        .chars()
        .take(MAX_PATH_LEN - 1)
        .collect();

    loop {
        let header_line = match read_line_str(fd)? {
            Some(l) => l,
            None => return Err(failed("eof in headers")),
        };
        if header_line == "\r\n" || header_line == "\n" {
            break;
        }
        let Some(colon) = header_line.find(':') else {
            continue; // C skips colon-less lines
        };
        let key = trim_ws(&header_line[..colon]).to_string();
        let value = trim_ws(&header_line[colon + 1..]).to_string();
        if req.headers.len() < MAX_HEADERS {
            req.headers.push((key, value));
        }
    }

    let conn = req.header("Connection").map(str::to_string);
    if req.version == "HTTP/1.0" {
        req.keep_alive = conn
            .as_deref()
            .map(|c| c.eq_ignore_ascii_case("keep-alive"))
            .unwrap_or(false);
    } else {
        req.keep_alive = !conn
            .as_deref()
            .map(|c| c.eq_ignore_ascii_case("close"))
            .unwrap_or(false);
    }

    let te = req.header("Transfer-Encoding").map(str::to_string);
    let cl = req.header("Content-Length").map(str::to_string);
    if let Some(te_val) = te.as_deref()
        && has_chunked_token(te_val)
    {
        req.body = read_chunked_body(fd)?;
        return Ok(req);
    }
    if let Some(cl_val) = cl.as_deref() {
        // C: strtoull — non-numeric parses degrade to 0. We mirror:
        // unparseable Content-Length means "no body bytes to read".
        let content_len: usize = cl_val.trim().parse().unwrap_or(0);
        if content_len > MAX_BODY_SIZE {
            return Err(ParseError::Oversized);
        }
        if content_len > 0 {
            let body = socket::recv_exact(fd, content_len)?;
            if body.len() != content_len {
                return Err(failed("eof in body"));
            }
            req.body = body;
        }
    }
    Ok(req)
}

/// Serialize and send only the status line + headers (C `http_send_headers`).
///
/// Emits `Content-Length` XOR `Transfer-Encoding: chunked`, then
/// `Connection: keep-alive|close`, then user headers — skipping any
/// user-supplied Content-Length/Transfer-Encoding/Connection (framing
/// is owned here, C parity). Header bytes are built in one buffer and
/// sent with a single `send_all` like C's 8 KiB header_buf.
pub fn send_headers(fd: RawFd, res: &Response, keep_alive: bool) -> io::Result<()> {
    let mut out = String::new();
    out.push_str(&format!(
        "HTTP/1.1 {} {}\r\n",
        res.status_code, res.status_text
    ));
    if res.chunked {
        out.push_str("Transfer-Encoding: chunked\r\n");
    } else {
        out.push_str(&format!("Content-Length: {}\r\n", res.body.len()));
    }
    out.push_str(if keep_alive {
        "Connection: keep-alive\r\n"
    } else {
        "Connection: close\r\n"
    });
    for (k, v) in &res.headers {
        if k.eq_ignore_ascii_case("Content-Length")
            || k.eq_ignore_ascii_case("Transfer-Encoding")
            || k.eq_ignore_ascii_case("Connection")
        {
            continue;
        }
        out.push_str(&format!("{k}: {v}\r\n"));
        if out.len() > 8192 {
            break; // C stops writing headers at the buffer bound
        }
    }
    out.push_str("\r\n");
    socket::send_all(fd, out.as_bytes())
}

/// Send one chunked-transfer frame: `<hex>\r\n<data>\r\n`.
///
/// `len == 0` is a NO-OP (never a premature terminator) — C
/// `http_send_chunk` contract, kept so streaming loops can call it
/// unconditionally.
pub fn send_chunk(fd: RawFd, data: &[u8]) -> io::Result<()> {
    if data.is_empty() {
        return Ok(());
    }
    let header = format!("{:x}\r\n", data.len());
    socket::send_all(fd, header.as_bytes())?;
    socket::send_all(fd, data)?;
    socket::send_all(fd, b"\r\n")
}

/// Terminate a chunked response body with `0\r\n\r\n` (C `http_finish_chunked`).
pub fn finish_chunked(fd: RawFd) -> io::Result<()> {
    socket::send_all(fd, b"0\r\n\r\n")
}

/// Send a complete response: headers + framed buffered body.
///
/// Chunked responses split the buffered body into ≤1024-byte frames
/// (C `http_send_response` chunked arm — this is what gives the list
/// endpoint its observable 1024-byte framing) and finish with the
/// terminating chunk; other responses send Content-Length + raw body.
pub fn send_response(fd: RawFd, res: &Response, keep_alive: bool) -> io::Result<()> {
    send_headers(fd, res, keep_alive)?;
    if res.chunked {
        for frame in res.body.chunks(1024) {
            send_chunk(fd, frame)?;
        }
        return finish_chunked(fd);
    }
    if !res.body.is_empty() {
        socket::send_all(fd, &res.body)?;
    }
    Ok(())
}

/// Extension → MIME table, port of C `http_guess_mime_type`.
///
/// Case-insensitive on the suffix after the last `.`; unknown or
/// extensionless paths → `application/octet-stream`. Note `text/*`
/// entries here are deliberately *without* the `; charset=utf-8`
/// that `set_json` uses — this table is C's, verbatim (incl. the
/// `txt` entry C gained relative to the older Rust port; see the
/// test for the exact expectations).
pub fn guess_mime_type(path: &str) -> &'static str {
    let lower = path.rsplit('.').next().unwrap_or("");
    // Careful: a path with no dot yields the whole string as "suffix";
    // C's strrchr returns NULL then. Require an actual dot.
    if !path.contains('.') {
        return "application/octet-stream";
    }
    if lower.eq_ignore_ascii_case("html") || lower.eq_ignore_ascii_case("htm") {
        "text/html; charset=utf-8"
    } else if lower.eq_ignore_ascii_case("css") {
        "text/css; charset=utf-8"
    } else if lower.eq_ignore_ascii_case("js") || lower.eq_ignore_ascii_case("mjs") {
        "application/javascript; charset=utf-8"
    } else if lower.eq_ignore_ascii_case("json") {
        "application/json; charset=utf-8"
    } else if lower.eq_ignore_ascii_case("png") {
        "image/png"
    } else if lower.eq_ignore_ascii_case("jpg") || lower.eq_ignore_ascii_case("jpeg") {
        "image/jpeg"
    } else if lower.eq_ignore_ascii_case("gif") {
        "image/gif"
    } else if lower.eq_ignore_ascii_case("svg") {
        "image/svg+xml"
    } else if lower.eq_ignore_ascii_case("ico") {
        "image/x-icon"
    } else if lower.eq_ignore_ascii_case("txt") {
        "text/plain; charset=utf-8"
    } else {
        "application/octet-stream"
    }
}

/// Outcome of a static-file attempt (C `0 / 1 / -1` returns).
pub enum StaticOutcome {
    /// File found and fully sent (response already on the wire).
    Sent,
    /// Not a file under the static root — fall through to 404.
    NotFound,
    /// `..` in the path — 400 already sent (with `Connection: close`,
    /// C `http_serve_static_file` arity: keep_alive arg is unused on
    /// this branch in C too).
    InvalidPath,
    /// Send/read IO failure (C `-1`).
    IoError(io::Error),
}

/// Serve a file from a static root (C `http_serve_static_file`).
///
/// `"/"` → `/index.html`; any `..` substring in the (already decoded)
/// path → `400 {"error":"Invalid path"}` sent with `Connection:
/// close`; missing file or directory → [`StaticOutcome::NotFound`]
/// (caller falls through to its 404); otherwise the file bytes are
/// sent with [`guess_mime_type`] and the caller's `keep_alive`.
/// Files are read fully into memory (C did the same) — fine for a
/// frontend-sized asset tree; see §9.
pub fn serve_static_file(
    fd: RawFd,
    root_dir: &Path,
    url_path: &str,
    keep_alive: bool,
) -> StaticOutcome {
    let rel = if url_path == "/" {
        "/index.html"
    } else {
        url_path
    };
    if rel.contains("..") {
        let mut res = Response::new();
        res.set_json(400, "{\"error\":\"Invalid path\"}");
        return match send_response(fd, &res, false) {
            Ok(()) => StaticOutcome::InvalidPath,
            Err(e) => StaticOutcome::IoError(e),
        };
    }
    let rel_trimmed = rel.trim_start_matches('/');
    let full = root_dir.join(rel_trimmed);
    let is_file = std::fs::metadata(&full)
        .map(|m| m.is_file())
        .unwrap_or(false);
    if !is_file {
        return StaticOutcome::NotFound;
    }
    match std::fs::read(&full) {
        Ok(bytes) => {
            let mut res = Response::new();
            let mime = guess_mime_type(&full.to_string_lossy());
            res.set_body(Some(mime), &bytes);
            match send_response(fd, &res, keep_alive) {
                Ok(()) => StaticOutcome::Sent,
                Err(e) => StaticOutcome::IoError(e),
            }
        }
        Err(e) => StaticOutcome::IoError(e),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Create a connected socketpair; return (write-end, read-end).
    /// WHY unsafe: socketpair() fills two fresh fds owned by us.
    fn pair() -> (crate::core::socket::OwnedFd, crate::core::socket::OwnedFd) {
        let mut fds = [0; 2];
        let rc = unsafe { libc::socketpair(libc::AF_UNIX, libc::SOCK_STREAM, 0, fds.as_mut_ptr()) };
        assert_eq!(rc, 0);
        (
            unsafe { crate::core::socket::OwnedFd::from_raw_fd(fds[0]) },
            unsafe { crate::core::socket::OwnedFd::from_raw_fd(fds[1]) },
        )
    }

    /// Feed raw bytes into one end, parse from the other.
    fn parse_bytes(raw: &[u8]) -> Result<Request, ParseError> {
        let (w, r) = pair();
        let wfd = w.as_raw_fd();
        let owned: Vec<u8> = raw.to_vec();
        std::thread::spawn(move || {
            let _ = crate::core::socket::send_all(wfd, &owned);
            // Keep `w` alive in this thread until the write finishes.
            std::mem::forget(w);
        });
        let rfd = r.as_raw_fd();
        let res = parse_request(rfd);
        std::mem::forget(r);
        res
    }

    #[test]
    fn parse_simple_get_with_query_and_headers() {
        let req = parse_bytes(
            b"GET /api/todos?search=hi+there&done=false HTTP/1.1\r\nHost: x\r\nAccept: text/plain\r\n\r\n",
        )
        .unwrap();
        assert_eq!(req.method, "GET");
        assert_eq!(req.path, "/api/todos");
        assert_eq!(req.raw_target, "/api/todos?search=hi+there&done=false");
        assert_eq!(req.version, "HTTP/1.1");
        assert!(req.keep_alive);
        assert_eq!(req.header("accept"), Some("text/plain"));
        assert_eq!(req.header("HOST"), Some("x"));
        assert_eq!(req.query("search"), Some("hi there")); // '+' -> space
        assert_eq!(req.query("done"), Some("false"));
        assert_eq!(req.query("missing"), None);
        assert!(req.body.is_empty());
    }

    #[test]
    fn parse_post_content_length() {
        let body = br#"{"title":"x"}"#;
        let raw = format!(
            "POST /api/todos HTTP/1.1\r\nContent-Length: {}\r\nContent-Type: application/json\r\n\r\n",
            body.len()
        );
        let mut raw = raw.into_bytes();
        raw.extend_from_slice(body);
        let req = parse_bytes(&raw).unwrap();
        assert_eq!(req.body, body.to_vec());
    }

    #[test]
    fn parse_chunked_with_extensions_and_trailers() {
        let body = "{\"title\":\"chunked\"}";
        let raw = format!(
            "POST /api/todos HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n{:x};foo=bar\r\n{}\r\n0\r\nX-Trailer: yes\r\n\r\n",
            body.len(),
            body
        );
        let req = parse_bytes(raw.as_bytes()).unwrap();
        assert_eq!(String::from_utf8_lossy(&req.body), body);
    }

    #[test]
    fn parse_chunked_split_chunks_and_crlf_consumed() {
        let raw = b"POST /x HTTP/1.1\r\nTransfer-Encoding: CHUNKED\r\n\r\n3\r\nabc\r\n2;x=y\r\nde\r\n0\r\n\r\n";
        let req = parse_bytes(raw).unwrap();
        assert_eq!(req.body, b"abcde".to_vec());
    }

    #[test]
    fn keep_alive_rules() {
        // HTTP/1.0 default close.
        let req = parse_bytes(b"GET / HTTP/1.0\r\n\r\n").unwrap();
        assert!(!req.keep_alive);
        // HTTP/1.0 + keep-alive token.
        let req = parse_bytes(b"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n").unwrap();
        assert!(req.keep_alive);
        // HTTP/1.1 + close.
        let req = parse_bytes(b"GET / HTTP/1.1\r\nConnection: close\r\n\r\n").unwrap();
        assert!(!req.keep_alive);
        // HTTP/1.1 default.
        let req = parse_bytes(b"GET / HTTP/1.1\r\n\r\n").unwrap();
        assert!(req.keep_alive);
    }

    #[test]
    fn url_decode_and_query_edges() {
        assert_eq!(url_decode("%2e%2e"), "..");
        assert_eq!(url_decode("/a%20b"), "/a b");
        assert_eq!(url_decode("/%zz"), "/%zz"); // invalid stays literal
        assert_eq!(url_decode("a+b"), "a b");
        assert_eq!(url_decode("%"), "%");
        let req = parse_bytes(b"GET /x?a=1&novalue&b=%41%42 HTTP/1.1\r\n\r\n").unwrap();
        assert_eq!(req.query("a"), Some("1"));
        assert_eq!(req.query("novalue"), None); // no '=' skipped
        assert_eq!(req.query("b"), Some("AB"));
        let req = parse_bytes(b"GET /%2e%2e/secret HTTP/1.1\r\n\r\n").unwrap();
        assert_eq!(req.path, "/../secret");
    }

    #[test]
    fn oversized_content_length_rejected() {
        let raw = format!(
            "POST /api/todos HTTP/1.1\r\nContent-Length: {}\r\n\r\n",
            MAX_BODY_SIZE + 1
        );
        match parse_bytes(raw.as_bytes()) {
            Err(ParseError::Oversized) => {}
            other => panic!("expected Oversized, got {other:?}"),
        }
    }

    #[test]
    fn oversized_chunked_rejected() {
        let raw = format!(
            "POST /api/todos HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n{:x}\r\n",
            MAX_BODY_SIZE + 1
        );
        match parse_bytes(raw.as_bytes()) {
            Err(ParseError::Oversized) => {}
            other => panic!("expected Oversized, got {other:?}"),
        }
    }

    #[test]
    fn malformed_request_line_fails() {
        assert!(parse_bytes(b"GET\r\n\r\n").is_err());
        assert!(parse_bytes(b"\r\n\r\n").is_err());
    }

    #[test]
    fn mime_table_matches_c() {
        assert_eq!(guess_mime_type("a.HTML"), "text/html; charset=utf-8");
        assert_eq!(guess_mime_type("s.css"), "text/css; charset=utf-8");
        assert_eq!(
            guess_mime_type("a.js"),
            "application/javascript; charset=utf-8"
        );
        assert_eq!(
            guess_mime_type("a.mjs"),
            "application/javascript; charset=utf-8"
        );
        assert_eq!(guess_mime_type("d.json"), "application/json; charset=utf-8");
        assert_eq!(guess_mime_type("p.PNG"), "image/png");
        assert_eq!(guess_mime_type("p.jpg"), "image/jpeg");
        assert_eq!(guess_mime_type("p.jpeg"), "image/jpeg");
        assert_eq!(guess_mime_type("g.gif"), "image/gif");
        assert_eq!(guess_mime_type("v.svg"), "image/svg+xml");
        assert_eq!(guess_mime_type("f.ico"), "image/x-icon");
        assert_eq!(guess_mime_type("n.txt"), "text/plain; charset=utf-8");
        assert_eq!(guess_mime_type("d.bin"), "application/octet-stream");
        assert_eq!(guess_mime_type("noext"), "application/octet-stream");
    }

    #[test]
    fn response_framing_bytes_on_socketpair() {
        // Content-Length framing.
        let (w, r) = pair();
        let wfd = w.as_raw_fd();
        let mut res = Response::new();
        res.set_json(201, "{\"id\":1}");
        // User-supplied framing headers must be skipped by send_headers.
        res.set_header("Content-Length", "999");
        res.set_header("Transfer-Encoding", "identity");
        res.set_header("Connection", "banana");
        send_response(wfd, &res, true).unwrap();
        let got = crate::core::socket::recv_exact(r.as_raw_fd(), 0).unwrap();
        assert!(got.is_empty());
        // Read with a plain recv loop until we have the head.
        let mut buf = Vec::new();
        let mut tmp = [0u8; 512];
        loop {
            // WHY unsafe: tmp is a live stack buffer; recv writes at
            // most its size.
            let n = unsafe {
                libc::recv(
                    r.as_raw_fd(),
                    tmp.as_mut_ptr() as *mut libc::c_void,
                    tmp.len(),
                    0,
                )
            };
            if n <= 0 {
                break;
            }
            buf.extend_from_slice(&tmp[..n as usize]);
            if buf.windows(4).any(|w| w == b"\r\n\r\n") && buf.len() >= 100 {
                break;
            }
            if buf.len() > 4096 {
                break;
            }
        }
        let text = String::from_utf8_lossy(&buf);
        assert!(text.starts_with("HTTP/1.1 201 Created\r\n"), "{text:?}");
        assert!(text.contains("Content-Length: 8\r\n"), "{text:?}");
        assert!(text.contains("Connection: keep-alive\r\n"), "{text:?}");
        assert!(!text.contains("999"), "{text:?}");
        assert!(!text.contains("Transfer-Encoding"), "{text:?}");
        assert!(
            text.contains("Content-Type: application/json; charset=utf-8\r\n"),
            "{text:?}"
        );
        std::mem::forget(w);
        std::mem::forget(r);
    }

    #[test]
    fn chunked_framing_bytes_on_socketpair() {
        let (w, r) = pair();
        let wfd = w.as_raw_fd();
        let mut res = Response::new();
        res.chunked = true;
        res.set_body(Some("application/json; charset=utf-8"), b"hello");
        send_headers(wfd, &res, false).unwrap();
        send_chunk(wfd, b"").unwrap(); // no-op, must not emit terminator
        send_chunk(wfd, b"hello").unwrap();
        finish_chunked(wfd).unwrap();
        // Collect everything available.
        let mut buf = Vec::new();
        let mut tmp = [0u8; 512];
        // Tiny settle: sends on a socketpair are synchronous enough
        // that a few recvs drain them; loop until terminator seen.
        for _ in 0..20 {
            let n = unsafe {
                libc::recv(
                    r.as_raw_fd(),
                    tmp.as_mut_ptr() as *mut libc::c_void,
                    tmp.len(),
                    0,
                )
            };
            if n <= 0 {
                break;
            }
            buf.extend_from_slice(&tmp[..n as usize]);
            if buf.ends_with(b"0\r\n\r\n") {
                break;
            }
        }
        let text = String::from_utf8_lossy(&buf);
        assert!(text.starts_with("HTTP/1.1 200 OK\r\n"), "{text:?}");
        assert!(text.contains("Transfer-Encoding: chunked\r\n"), "{text:?}");
        assert!(!text.contains("Content-Length"), "{text:?}");
        assert!(text.contains("Connection: close\r\n"), "{text:?}");
        assert!(text.contains("5\r\nhello\r\n0\r\n\r\n"), "{text:?}");
        std::mem::forget(w);
        std::mem::forget(r);
    }

    #[test]
    fn set_json_status_phrases() {
        let mut r = Response::new();
        r.set_json(201, "{}");
        assert_eq!(r.status_text, "Created");
        r.set_json(204, "");
        assert_eq!(r.status_text, "No Content");
        assert_eq!(r.body, b"{}".to_vec()); // empty -> "{}" (C)
        r.set_json(400, "{}");
        assert_eq!(r.status_text, "Bad Request");
        r.set_json(404, "{}");
        assert_eq!(r.status_text, "Not Found");
        r.set_json(500, "{}");
        assert_eq!(r.status_text, "Internal Server Error");
        r.set_json(200, "{}");
        assert_eq!(r.status_text, "OK");
        r.set_json(418, "{}");
        assert_eq!(r.status_text, "OK"); // unknown codes use OK (C)
    }

    #[test]
    fn set_header_replaces_case_insensitively() {
        let mut r = Response::new();
        r.set_header("X-One", "1");
        r.set_header("x-one", "2");
        assert_eq!(r.headers.len(), 1);
        assert_eq!(r.header("X-ONE"), Some("2"));
    }
}
