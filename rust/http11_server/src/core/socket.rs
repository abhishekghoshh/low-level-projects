//! Raw OS file-descriptor wrapper and syscall helpers.
//!
//! This module owns *every* socket syscall in the framework segment —
//! the port of the hand-rolled parts of C `src/core/http.c` that talk
//! to the kernel directly: `socket`/`bind`/`listen`/`accept` for the
//! listener, `recv`/`send` loops for connection I/O, `setsockopt` for
//! `SO_REUSEADDR` and per-client timeouts, `getpeername`+`inet_ntop`
//! for the client IP, and `shutdown`/`close` for teardown. No std
//! networking types are used anywhere: a socket is just a raw OS fd
//! wrapped in [`OwnedFd`] (RAII `close()` on drop) and manipulated
//! through the `libc` crate.
//!
//! Why the read path reads *byte at a time*: HTTP/1.1 keep-alive means
//! the next request may already sit in the kernel buffer (pipelining),
//! and a buffered reader would swallow bytes belonging to it. The C
//! server's `read_line` therefore does `recv(fd, &c, 1, 0)` per byte
//! until `'\n'`; we port that exactly (see [`read_line`]). Body reads
//! use [`recv_exact`], which only ever reads the known body length.
//!
//! Every `unsafe` block below documents WHY: `libc` is a raw FFI
//! surface with no Rust safety guarantees, so each call site states
//! what invariant makes it sound (valid fd, sized buffers, NUL
//! termination, etc.).

use std::io;
use std::os::unix::io::RawFd;

/// RAII wrapper for a raw OS file descriptor.
///
/// WHY unsafe impls live here: a raw fd is just an `i32` with an
/// ownership convention — exactly one owner must `close()` it once.
/// Wrapping it in a type whose `Drop` closes it makes the convention
/// enforceable by the type system, mirroring the C server's manual
/// `close(fd)` discipline (where a missed close is a leak and a double
/// close is UB). [`OwnedFd::from_raw_fd`] is `unsafe` because the
/// caller must guarantee the fd is valid and exclusively owned; every
/// call site in this crate takes a fresh fd directly from
/// `socket()`/`accept()` so that invariant holds by construction.
pub struct OwnedFd {
    fd: RawFd,
}

impl OwnedFd {
    /// Take ownership of a raw fd returned by `socket()`/`accept()`.
    ///
    /// # Safety
    /// `fd` must be a valid, open file descriptor whose ownership is
    /// being transferred to this wrapper (it will be `close()`d on
    /// drop exactly once, and must not be closed by anyone else).
    pub unsafe fn from_raw_fd(fd: RawFd) -> OwnedFd {
        OwnedFd { fd }
    }

    /// Borrow the raw fd as a plain `i32` (for `libc` calls and for
    /// the server's shutdown tracking table).
    pub fn as_raw_fd(&self) -> RawFd {
        self.fd
    }

    /// Release ownership, returning the raw fd without closing it.
    ///
    /// The caller becomes responsible for `close()`ing it (used when
    /// handing a client fd to shutdown tracking, which closes it in
    /// `stop()` — see `core::server`).
    pub fn into_raw_fd(self) -> RawFd {
        let fd = self.fd;
        std::mem::forget(self);
        fd
    }
}

impl Drop for OwnedFd {
    /// Close the fd exactly once when the last owner goes away.
    fn drop(&mut self) {
        // WHY unsafe is sound here: self.fd is a valid owned fd (see
        // from_raw_fd contract) and Drop runs exactly once, so close()
        // cannot double-close. Errors are ignored: a failed close on
        // teardown has no useful recovery (the fd is gone either way
        // as far as the process is concerned).
        unsafe {
            libc::close(self.fd);
        }
    }
}

/// Create a TCP listening socket bound to `INADDR_ANY:port`.
///
/// Port of the `socket`+`setsockopt(SO_REUSEADDR)`+`bind`+`listen`
/// sequence in C `http_server_init`. `port == 0` asks the kernel for
/// an ephemeral port (tests read it back with [`local_port`]);
/// `backlog <= 0` falls back to 64 like C.
pub fn bind_listen(port: u16, backlog: i32) -> io::Result<OwnedFd> {
    let backlog = if backlog > 0 { backlog } else { 64 };

    // WHY unsafe: socket() is a raw syscall; AF_INET/SOCK_STREAM/0 are
    // kernel constants, no pointers are involved, and a negative
    // return is just an error code (mapped to io::Error below).
    let fd = unsafe { libc::socket(libc::AF_INET, libc::SOCK_STREAM, 0) };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    // From here the fd is owned by `sock`; if bind/listen fails, Drop
    // closes it — the RAII analogue of C's close(srv->listen_fd) on
    // the error paths.
    // SAFETY: fresh fd from socket(), exclusively ours (see OwnedFd).
    let sock = unsafe { OwnedFd::from_raw_fd(fd) };

    let one: libc::c_int = 1;
    // WHY unsafe: opt points to a live local c_int for the call's
    // duration and len is its exact size; setsockopt only reads it.
    unsafe {
        libc::setsockopt(
            sock.as_raw_fd(),
            libc::SOL_SOCKET,
            libc::SO_REUSEADDR,
            &one as *const libc::c_int as *const libc::c_void,
            std::mem::size_of::<libc::c_int>() as libc::socklen_t,
        );
    }

    // sockaddr_in for INADDR_ANY:port. sin_family is AF_INET,
    // sin_addr.s_addr is INADDR_ANY (0, host==network order), and
    // sin_port must be in network byte order (htons) — the classic
    // three-line C bind setup, field for field.
    let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
    addr.sin_family = libc::AF_INET as libc::sa_family_t;
    addr.sin_addr.s_addr = libc::INADDR_ANY;
    addr.sin_port = libc::htons(port);

    // WHY unsafe: &addr is a live, fully-initialized sockaddr_in whose
    // size matches len; bind() only reads it during the call.
    let rc = unsafe {
        libc::bind(
            sock.as_raw_fd(),
            &addr as *const libc::sockaddr_in as *const libc::sockaddr,
            std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t,
        )
    };
    if rc < 0 {
        return Err(io::Error::last_os_error());
    }

    // WHY unsafe: backlog is a plain integer argument; listen() has
    // no pointer arguments to get wrong.
    let rc = unsafe { libc::listen(sock.as_raw_fd(), backlog) };
    if rc < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(sock)
}

/// Block in `accept()` until a client connects; EINTR-safe.
///
/// Port of the C accept loop head: `accept(listen_fd, NULL, NULL)`,
/// retrying on EINTR (a signal interrupted the syscall — e.g. SIGTERM
/// arriving while the main thread polls elsewhere; here it simply
/// means "try again").
///
/// WHY this can block forever after `stop()` calls shutdown+close on
/// the listener: POSIX does *not* guarantee that shutdown wakes a
/// blocked accept on every OS (macOS in particular may ignore it).
/// `core::server::stop` therefore ALSO performs a self-connect to
/// wake accept deterministically; see docs/09. That part is the
/// caller-visible contract of `stop()`, not of this helper.
pub fn accept(listen_fd: RawFd) -> io::Result<OwnedFd> {
    loop {
        // WHY unsafe: a listening fd and NULL out-params are the
        // documented C idiom; accept only writes through the pointers
        // when non-NULL, and returns a brand-new fd we take ownership
        // of. No aliasing: the kernel number is exclusively ours.
        let fd = unsafe { libc::accept(listen_fd, std::ptr::null_mut(), std::ptr::null_mut()) };
        if fd >= 0 {
            // SAFETY: fresh fd from accept(), not yet shared.
            return Ok(unsafe { OwnedFd::from_raw_fd(fd) });
        }
        let err = io::Error::last_os_error();
        if err.kind() == io::ErrorKind::Interrupted {
            continue; // EINTR: retry (C parity)
        }
        return Err(err);
    }
}

/// The port a bound socket is actually listening on, via `getsockname`.
///
/// Needed when binding port 0: the kernel assigns an ephemeral port
/// and `getsockname` is the only way to learn it (tests rely on this).
/// The returned port is converted back with `ntohs` (network → host).
pub fn local_port(fd: RawFd) -> io::Result<u16> {
    let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
    let mut len = std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t;
    // WHY unsafe: addr is a live zeroed sockaddr_in buffer with len
    // set to its size; getsockname fills it and updates len. Reading
    // sin_port afterwards is sound because rc==0 means it was filled.
    let rc = unsafe {
        libc::getsockname(
            fd,
            &mut addr as *mut libc::sockaddr_in as *mut libc::sockaddr,
            &mut len,
        )
    };
    if rc < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(libc::ntohs(addr.sin_port))
}

/// Set per-client socket timeouts: 5s receive, 10s send.
///
/// Port of C `set_client_timeouts`: idle keep-alive reads time out
/// after 5s (the parse fails, the client thread exits) and sends
/// time out after 10s so a stuck peer cannot pin a thread past the
/// shutdown drain budget. Failure is non-fatal (the C code ignores
/// the setsockopt result too) — the socket still works, just without
/// the timeout safety net.
pub fn set_client_timeouts(fd: RawFd) {
    // timeval{5s, 0} for SO_RCVTIMEO.
    let mut tv: libc::timeval = unsafe { std::mem::zeroed() };
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    // WHY unsafe: &tv is a live timeval whose size matches len;
    // setsockopt copies it synchronously during the call.
    unsafe {
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_RCVTIMEO,
            &tv as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
    }
    tv.tv_sec = 10;
    // WHY unsafe: same as above — &tv is live and correctly sized.
    unsafe {
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_SNDTIMEO,
            &tv as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        );
    }
}

/// Read one line (through `'\n'`) byte-by-byte with `recv(fd, &c, 1, 0)`.
///
/// Byte-wise reads are deliberate (C `read_line` parity): a larger
/// recv could consume bytes of a pipelined next request that must
/// stay in the kernel buffer for the next keep-alive iteration.
/// Returns:
/// - `Ok(Some(line))` — bytes up to and including `'\n'` (or a short
///   final line at EOF when some bytes were read);
/// - `Ok(None)` — clean EOF before any byte (peer closed politely);
/// - `Err(..)` — recv failure (timeout, reset, ...); EINTR retries.
///
/// Trailing `\n` (and `\r\n`) is kept on the returned bytes; callers
/// trim as needed, exactly like the C parser which keeps the line
/// buffer and compares against `"\r\n"`/`"\n"` for the blank line.
pub fn read_line(fd: RawFd, cap: usize) -> io::Result<Option<Vec<u8>>> {
    let mut buf: Vec<u8> = Vec::new();
    loop {
        let mut byte = [0u8; 1];
        // WHY unsafe: byte is a live 1-byte stack buffer; recv writes
        // at most 1 byte into it. On rc==1 the byte is initialized.
        let n = unsafe { libc::recv(fd, byte.as_mut_ptr() as *mut libc::c_void, 1, 0) };
        if n == 0 {
            // EOF: distinguish "nothing read" (clean close between
            // requests) from "partial line then EOF" (return what
            // we have, like C's `(idx == 0) ? 0 : idx`).
            if buf.is_empty() {
                return Ok(None);
            }
            return Ok(Some(buf));
        }
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue; // EINTR retry (C parity)
            }
            return Err(err);
        }
        buf.push(byte[0]);
        if byte[0] == b'\n' || buf.len() >= cap {
            return Ok(Some(buf));
        }
    }
}

/// Read exactly `len` bytes; EINTR-safe.
///
/// Port of C `recv_exact`. Returns fewer than `len` bytes only on EOF
/// (peer closed mid-body); the caller treats a short read as a parse
/// failure. Never reads *more* than `len`, which is what makes
/// Content-Length framing safe on keep-alive connections.
pub fn recv_exact(fd: RawFd, len: usize) -> io::Result<Vec<u8>> {
    let mut buf = vec![0u8; len];
    let mut got = 0usize;
    while got < len {
        // WHY unsafe: the slice [got..len] is initialized (vec![0])
        // and exclusively borrowed for the call; recv writes at most
        // the requested count into buf+got.
        let n = unsafe {
            libc::recv(
                fd,
                buf.as_mut_ptr().add(got) as *mut libc::c_void,
                len - got,
                0,
            )
        };
        if n == 0 {
            break; // EOF: short read, caller decides
        }
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(err);
        }
        got += n as usize;
    }
    buf.truncate(got);
    Ok(buf)
}

/// Send all `data` bytes; EINTR-safe.
///
/// Port of C `send_all`: loops over partial sends until everything is
/// written. (The C code uses plain `send()` without MSG_NOSIGNAL —
/// safe here because `main` ignores SIGPIPE process-wide, exactly
/// like the C `signal(SIGPIPE, SIG_IGN)`; a dead peer then yields
/// EPIPE instead of killing the process.)
pub fn send_all(fd: RawFd, data: &[u8]) -> io::Result<()> {
    let mut sent = 0usize;
    while sent < data.len() {
        // WHY unsafe: data is a live slice; send reads at most
        // data.len()-sent bytes starting at the sent offset. The
        // pointer arithmetic stays inside the slice bounds.
        let n = unsafe {
            libc::send(
                fd,
                data.as_ptr().add(sent) as *const libc::c_void,
                data.len() - sent,
                0,
            )
        };
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(err);
        }
        if n == 0 {
            // send() returning 0 with len>0 should not happen; treat
            // as a broken pipe rather than spinning forever.
            return Err(io::Error::new(io::ErrorKind::BrokenPipe, "send returned 0"));
        }
        sent += n as usize;
    }
    Ok(())
}

/// Peer IPv4 address of a connected socket, via `getpeername`.
///
/// Port of the `getpeername`+`inet_ntop` block at the top of C
/// `http_parse_request`. The `libc` crate does not expose
/// `inet_ntop` on every platform, so the dotted-quad is formatted by
/// hand from the four address bytes (`sin_addr.s_addr` in network
/// order) — byte-identical output, same fallback semantics: an empty
/// string when peer info is unavailable (e.g. a socketpair in unit
/// tests), matching C's zero-initialized `client_ip` on failure.
pub fn peer_ip(fd: RawFd) -> String {
    let mut addr: libc::sockaddr_in = unsafe { std::mem::zeroed() };
    let mut len = std::mem::size_of::<libc::sockaddr_in>() as libc::socklen_t;
    // WHY unsafe: addr/len are live and correctly sized; getpeername
    // fills addr only when it returns 0. On failure we return "" and
    // never read addr.
    let rc = unsafe {
        libc::getpeername(
            fd,
            &mut addr as *mut libc::sockaddr_in as *mut libc::sockaddr,
            &mut len,
        )
    };
    if rc < 0 {
        return String::new();
    }
    // sin_addr.s_addr is in network byte order (big-endian on the
    // wire): the FIRST octet is the LOWEST-address byte in memory
    // (127.0.0.1 -> bytes [127,0,0,1]). On a little-endian host the
    // stored u32 reads 0x0100007f, so `to_le_bytes()` (memory order)
    // yields the dotted-quad order directly.
    let be_bytes = addr.sin_addr.s_addr.to_le_bytes();
    format!(
        "{}.{}.{}.{}",
        be_bytes[0], be_bytes[1], be_bytes[2], be_bytes[3]
    )
}

/// Half-close `how` on a socket (SO_RCV/SO_SND directions).
///
/// Thin port of the `shutdown(fd, ...)` calls in C `http_server_stop`:
/// `SHUT_RD` wakes an idle reader without disturbing an in-flight
/// response; `SHUT_RDWR` force-closes a straggler. Errors are ignored
/// (the fd may already be closed by its owner thread — a race the C
/// code also tolerates by ignoring the result).
pub fn shutdown_fd(fd: RawFd, how: libc::c_int) {
    // WHY unsafe: plain integer arguments, no pointers; result
    // intentionally ignored (see doc comment).
    unsafe {
        libc::shutdown(fd, how);
    }
}

/// Like [`shutdown_fd`] but reports the outcome, for the timed
/// drain's force-count (C `force_shutdown_active_sockets_locked`
/// counts a socket as forced when `shutdown()` succeeds OR fails
/// with `ENOTCONN` — the slot was lingering at the deadline
/// either way; callers check `raw_os_error() == ENOTCONN`).
pub fn try_shutdown_fd(fd: RawFd, how: libc::c_int) -> io::Result<()> {
    // WHY unsafe: plain integer arguments, no pointers; the fd is
    // owned by a live client thread or the listener (caller's
    // tracking invariant), never dereferenced here.
    let rc = unsafe { libc::shutdown(fd, how) };
    if rc == 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}
