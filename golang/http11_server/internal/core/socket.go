package core

import (
	"errors"
	"fmt"
	"time"

	"golang.org/x/sys/unix"
)

// This file is the raw-syscall socket layer: the direct Go translation
// of the socket calls scattered through C http.c (socket/bind/listen/
// accept/recv/send/setsockopt/getpeername/shutdown/close). Every call
// goes through golang.org/x/sys/unix — there is no net package socket
// usage anywhere in this project.
//
// EINTR policy: signals (e.g. SIGINT during shutdown) interrupt blocked
// syscalls on Unix. C loops on EINTR in recv/send; Go does the same here
// so a stray signal never surfaces as a spurious parse/send failure.
// (Reads also surface EAGAIN/EWOULDBLOCK when a socket timeout fires —
// those are real errors and are returned, matching C's -1 paths.)

// Retry EINTR around any (fd, err) syscall result: why a tiny helper —
// accept/recv/send are the three blocking calls that must never fail
// just because a signal arrived; centralizing the loop keeps each
// wrapper's real logic readable.
func isEINTR(err error) bool {
	return errors.Is(err, unix.EINTR)
}

// recvFd is one recv() syscall: recv(fd, buf, 0) — C's recv(fd,&c,1,0)
// and recv_exact's recv(fd, buf+total, len-total, 0). golang.org/x/sys/
// unix exports Recv only on some platforms/build tags; Read is the
// portable SO_STREAM recv (flags==0 semantics) used here.
func recvFd(fd int, buf []byte) (int, error) {
	return unix.Read(fd, buf)
}

// sendFd is one send() syscall: send(fd, data, 0). unix.Write is the
// portable equivalent on stream sockets (no MSG_* flags needed).
// MSG_NOSIGNAL equivalent: a dead peer yields EPIPE here; Go's runtime
// raises SIGPIPE only on stdout/stderr writes (fds 1/2), never on
// socket writes, so no signal handling is needed for these sends.
func sendFd(fd int, data []byte) (int, error) {
	return unix.Write(fd, data)
}

// Socket creates a TCP listening-style socket: socket(AF_INET,
// SOCK_STREAM, 0) exactly as C http_server_init does. The caller owns
// the returned fd and must Close it.
func Socket() (int, error) {
	fd, err := unix.Socket(unix.AF_INET, unix.SOCK_STREAM, 0)
	if err != nil {
		return -1, err
	}
	return fd, nil
}

// SetReuseAddr sets SO_REUSEADDR on fd (C setsockopt SO_REUSEADDR=1) so
// a restarted server can rebind a port still draining in TIME_WAIT
// instead of failing with EADDRINUSE.
func SetReuseAddr(fd int) error {
	return unix.SetsockoptInt(fd, unix.SOL_SOCKET, unix.SO_REUSEADDR, 1)
}

// Bind binds fd to addr (C bind() with a sockaddr_in). Port 0 asks the
// kernel to assign an ephemeral port — read it back with PortOf.
func Bind(fd int, addr *unix.SockaddrInet4) error {
	return unix.Bind(fd, addr)
}

// Listen marks fd passive with the given backlog (C listen(fd, backlog)).
func Listen(fd, backlog int) error {
	return unix.Listen(fd, backlog)
}

// Accept accepts one pending connection (C accept()). EINTR is retried
// here so an interruptive signal does not tear down the accept loop;
// other errors (EINVAL from a shut-down listener, EMFILE, ...) are
// returned for the caller to treat as fatal — matching C, which breaks
// out of its loop on any non-EINTR accept failure.
func Accept(fd int) (int, *unix.SockaddrInet4, error) {
	for {
		cfd, sa, err := unix.Accept(fd)
		if isEINTR(err) {
			continue
		}
		if err != nil {
			return -1, nil, err
		}
		inet, _ := sa.(*unix.SockaddrInet4)
		return cfd, inet, nil
	}
}

// ReadLine reads one line (through '\n') byte-wise via recv(fd, &c, 1, 0)
// — deliberately identical to C's read_line.
//
// Why byte-at-a-time? A buffered reader (bufio) would recv() more than
// one line per syscall and could swallow bytes belonging to the NEXT
// pipelined keep-alive request on the same connection, which a later
// buffered reader could not recover. recv(1) guarantees we stop exactly
// at the line boundary and leave pipelined bytes in the kernel socket
// buffer for the next ParseRequest. The cost (one syscall per byte) is
// acceptable for a teaching server and is precisely the C behavior.
//
// Returns the line bytes read (including '\n' when present, with no
// trailing NUL), n==0 only on clean EOF before any byte, and an error
// on recv failure (EINTR retried; timeouts/EAGAIN are real errors).
//
// Buffer-cap semantics (C parity note): C read into fixed buffers
// (4096 request/header lines, 512 chunk-size lines, 4096 trailer
// lines) and STOPPED at cap-1 WITHOUT consuming the rest of an
// over-long line — the remainder stayed in the socket buffer and was
// then misparsed as the next line (a C quirk). Go instead keeps
// consuming to the real '\n' (cap 8192 is a safety valve far above any
// legitimate line here) and truncates only the RETURNED slice's
// interpretation downstream. For every well-formed request the two
// are identical; for a >4096-byte line Go is strictly saner (it
// parses the intended line instead of desynchronizing the stream).
// Chunk-size lines in particular must reach their '\n': a >512-byte
// chunk-size line would desync C's parser onto a payload fragment.
func ReadLine(fd int) ([]byte, error) {
	var buf [1]byte
	var line []byte
	for {
		var n int
		var err error
		for {
			n, err = recvFd(fd, buf[:])
			if isEINTR(err) {
				continue
			}
			break
		}
		if err != nil {
			return line, err
		}
		if n == 0 {
			return line, nil // EOF: line may be partial, "" means clean EOF
		}
		line = append(line, buf[0])
		if buf[0] == '\n' {
			return line, nil
		}
		// Safety valve (see parity note above): stop storing past
		// 8192 bytes but KEEP consuming to '\n' so the stream stays
		// synchronized even for a pathological line.
		if len(line) >= 8192 {
			// Consume the remainder of the line without storing.
			for {
				var m int
				var err error
				for {
					m, err = recvFd(fd, buf[:])
					if isEINTR(err) {
						continue
					}
					break
				}
				if err != nil || m == 0 {
					return line, err
				}
				if buf[0] == '\n' {
					return line, nil
				}
			}
		}
	}
}

// RecvExact reads exactly len(buf) bytes (C recv_exact): loops recv
// until the buffer is full, EOF, or error. Returns bytes read (< len
// only on EOF) so callers can distinguish short reads, as C did.
func RecvExact(fd int, buf []byte) (int, error) {
	total := 0
	for total < len(buf) {
		var n int
		var err error
		for {
			n, err = recvFd(fd, buf[total:])
			if isEINTR(err) {
				continue
			}
			break
		}
		if err != nil {
			return total, err
		}
		if n == 0 {
			return total, nil // EOF
		}
		total += n
	}
	return total, nil
}

// SendAll writes all of data (C send_all): loops send until every byte
// is queued. EINTR is retried; a 0-byte send (shouldn't happen on a
// stream socket) is treated as an error to avoid a busy spin.
func SendAll(fd int, data []byte) error {
	sent := 0
	for sent < len(data) {
		var n int
		var err error
		for {
			n, err = sendFd(fd, data[sent:])
			if isEINTR(err) {
				continue
			}
			break
		}
		if err != nil {
			return err
		}
		if n == 0 {
			return fmt.Errorf("send: 0 bytes written")
		}
		sent += n
	}
	return nil
}

// SetClientTimeouts configures per-connection socket timeouts exactly
// as C set_client_timeouts: SO_RCVTIMEO 5s (idle keep-alive reads time
// out and the connection thread exits) and SO_SNDTIMEO 10s (a stuck
// peer cannot pin a thread past the shutdown budget). Errors are
// deliberately ignored, as in C — best-effort hardening only.
func SetClientTimeouts(fd int) {
	_ = unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_RCVTIMEO,
		&unix.Timeval{Sec: 5, Usec: 0})
	_ = unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_SNDTIMEO,
		&unix.Timeval{Sec: 10, Usec: 0})
}

// timeoutVal builds a timeval for d (test clients reuse it for
// SO_RCVTIMEO so a hung server fails the test fast instead of hanging
// the suite).
func timeoutVal(d time.Duration) unix.Timeval {
	return unix.Timeval{Sec: int64(d / time.Second), Usec: int32((d % time.Second) / time.Microsecond)}
}

// PeerIP returns the peer IPv4 string via getpeername (C
// http_parse_request fills client_ip the same way). Returns "" when
// the peer address is unavailable (e.g. a socketpair in tests, where
// AF_UNIX has no IPv4 peer) — callers treat "" as "unknown".
func PeerIP(fd int) string {
	sa, err := unix.Getpeername(fd)
	if err != nil {
		return ""
	}
	if inet, ok := sa.(*unix.SockaddrInet4); ok {
		return ip4String(inet.Addr)
	}
	return ""
}

// PortOf returns the bound local port via getsockname — needed when the
// server binds port 0 (kernel-assigned ephemeral port) so tests and the
// startup banner can learn the real port. Returns 0 on failure.
func PortOf(fd int) int {
	sa, err := unix.Getsockname(fd)
	if err != nil {
		return 0
	}
	if inet, ok := sa.(*unix.SockaddrInet4); ok {
		return int(inet.Port)
	}
	return 0
}

// ip4String formats a 4-byte IPv4 address as dotted quad without the
// net package (C used inet_ntop).
func ip4String(a [4]byte) string {
	return fmt.Sprintf("%d.%d.%d.%d", a[0], a[1], a[2], a[3])
}

// Inet4 constructs a SockaddrInet4 for ip/port (C's struct sockaddr_in
// literal). ip must be 4 bytes; use ParseIPv4 or pass [4]byte{127,0,0,1}.
func Inet4(ip [4]byte, port int) *unix.SockaddrInet4 {
	return &unix.SockaddrInet4{Port: port, Addr: ip}
}

// ConnectFD connects fd to ip:port (client-side connect() — C tests
// and wakeAccept use raw connect; the server itself never dials).
// EINTR is retried as with the other blocking calls.
func ConnectFD(fd int, ip [4]byte, port int) error {
	for {
		err := unix.Connect(fd, Inet4(ip, port))
		if isEINTR(err) {
			continue
		}
		return err
	}
}

// CloseFD closes fd (thin unix.Close wrapper for call sites that
// hold raw fds — tests and the self-connect wakeup).
func CloseFD(fd int) error { return unix.Close(fd) }

// RecvFdTimeout is one recv() with the fd's SO_RCVTIMEO in effect
// (test clients): returns bytes read or the errno (EAGAIN on
// timeout, 0,n==0 on EOF).
func RecvFdTimeout(fd int, buf []byte) (int, error) { return recvFd(fd, buf) }

// ParseIPv4 parses a dotted-quad IPv4 literal (C inet_pton(AF_INET,...)
// equivalent for the literals this server uses). Returns ok=false for
// anything malformed — deliberately stricter than a general parser:
// exactly four decimal octets 0-255.
func ParseIPv4(s string) ([4]byte, bool) {
	var out [4]byte
	parts := 0
	start := 0
	for i := 0; i <= len(s); i++ {
		if i == len(s) || s[i] == '.' {
			if parts >= 4 {
				return out, false
			}
			seg := s[start:i]
			if seg == "" || len(seg) > 3 {
				return out, false
			}
			v := 0
			for _, c := range seg {
				if c < '0' || c > '9' {
					return out, false
				}
				v = v*10 + int(c-'0')
			}
			if v > 255 {
				return out, false
			}
			out[parts] = byte(v)
			parts++
			start = i + 1
		}
	}
	return out, parts == 4
}

// AnyIPv4 is INADDR_ANY (0.0.0.0): bind every interface, as C does.
var AnyIPv4 = [4]byte{0, 0, 0, 0}

// LoopbackIPv4 is 127.0.0.1, used by tests.
var LoopbackIPv4 = [4]byte{127, 0, 0, 1}
