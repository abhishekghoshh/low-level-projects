package core

import (
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// Drain/registry + global-cap tests (C test_http_drain.c): dense
// growth past 64 slots (80 concurrent clients), swap-remove on mixed
// short/long-lived clients, clean timed drain, drain-timeout
// force-shutdown (forced count, peer EOF), plus the global thread
// cap (accept-loop parking, raise-wakes, stop-wakes).
// Raw unix sockets only.

func dummyHandler(fd int, req *Request, res *Response) {
	res.SetJSON(200, `{"status":"ok"}`)
}

func startDummyServer(t *testing.T, backlog int) (*Server, string, chan error) {
	t.Helper()
	srv, err := NewServer(0, backlog, dummyHandler)
	if err != nil {
		t.Fatalf("NewServer: %v", err)
	}
	done := make(chan error, 1)
	returned := make(chan struct{})
	go func() {
		done <- srv.Run()
		close(returned)
	}()
	t.Cleanup(func() {
		srv.Destroy()
		// Run may already have returned (test consumed done); only
		// wait if it has not — avoids a false 6s hang on re-wait.
		select {
		case <-returned:
		case <-time.After(6 * time.Second):
			t.Error("Run did not return after Destroy")
		}
	})
	return srv, srv.ListenAddr(), done
}

// fdZero clears an FdSet (unix.Select helper; x/sys/unix has no exported ctor).
func fdZero(s *unix.FdSet) {
	for i := range s.Bits {
		s.Bits[i] = 0
	}
}

// fdSet marks fd in an FdSet (unix.Select helper).
func fdSet(s *unix.FdSet, fd int) {
	s.Bits[fd/64] |= 1 << (uint(fd) % 64)
}

func connectLoopback(t *testing.T, addr string) int {
	t.Helper()
	ipStr, portStr, _ := strings.Cut(addr, ":")
	ip, ok := ParseIPv4(ipStr)
	if !ok {
		t.Fatalf("bad addr %q", addr)
	}
	var port int
	// itoa inverse without strconv ceremony: reuse fmt-free parse.
	port = atoi(portStr)
	// Connect may race the accept loop goroutine starting. Retry
	// with a FRESH socket per attempt on ECONNREFUSED (listener not
	// up yet); EINTR means the handshake may still complete, so
	// poll SO_ERROR instead of re-connecting (EALREADY).
	var fd int
	var cerr error
	for attempt := 0; attempt < 20; attempt++ {
		fd, cerr = Socket()
		if cerr != nil {
			t.Fatalf("Socket: %v", cerr)
		}
		_ = unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_RCVTIMEO,
			&unix.Timeval{Sec: 5, Usec: 0})
		cerr = ConnectFD(fd, ip, port)
		if cerr == unix.EINTR {
			// Handshake in flight: wait for writability, then SO_ERROR.
			var wfds unix.FdSet
			fdZero(&wfds)
			fdSet(&wfds, fd)
			tv := unix.NsecToTimeval(int64(2 * time.Second))
			sel, serr := unix.Select(fd+1, nil, &wfds, nil, &tv)
			if serr == nil && sel > 0 {
				if soerr, gerr := unix.GetsockoptInt(fd, unix.SOL_SOCKET, unix.SO_ERROR); gerr == nil && soerr == 0 {
					cerr = nil
				}
			}
		}
		if cerr == nil {
			break
		}
		_ = unix.Close(fd)
		fd = -1
		if cerr != unix.ECONNREFUSED {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if cerr != nil || fd < 0 {
		t.Fatalf("Connect %s: %v", addr, cerr)
	}
	t.Cleanup(func() { unix.Close(fd) })
	return fd
}

func atoi(s string) int {
	n := 0
	for _, c := range s {
		if c < '0' || c > '9' {
			break
		}
		n = n*10 + int(c-'0')
	}
	return n
}

func waitForActive(t *testing.T, srv *Server, minActive int, minCap int, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		srv.clientsMu.Lock()
		n, cp := srv.activeClients, cap(srv.clientFds)
		srv.clientsMu.Unlock()
		if n >= minActive && cp >= minCap {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	srv.clientsMu.Lock()
	n, cp := srv.activeClients, cap(srv.clientFds)
	srv.clientsMu.Unlock()
	t.Fatalf("timed out waiting active>=%d cap>=%d (active=%d cap=%d)", minActive, minCap, n, cp)
}

func TestDrainGrowthRemovalAndCleanDrain(t *testing.T) {
	srv, addr, _ := startDummyServer(t, 256)

	// 80 IDLE connections (no request): goroutines park in recv, so
	// registrations pile past the initial 64-slot growth step.
	const burst = 80
	fds := make([]int, 0, burst)
	for i := 0; i < burst; i++ {
		fds = append(fds, connectLoopback(t, addr))
	}
	// Scheduler/backlog may batch accepts: assert the floor (C parity).
	waitForActive(t, srv, 20, 128, 5*time.Second)

	// Quick side client: non-tail (dense swap-remove) exercise.
	qfd := connectLoopback(t, addr)
	req := "GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"
	_ = SendAll(qfd, []byte(req))
	_, _ = RecvFdTimeout(qfd, make([]byte, 256))
	_ = unix.Close(qfd)

	// Close all idle burst clients; their goroutines deregister.
	for _, fd := range fds {
		_ = unix.Close(fd)
	}
	srv.ShutdownListener()

	forced, timedOut := srv.WaitClientsTimeout(2000)
	if timedOut {
		t.Errorf("clean drain timed out (forced=%d)", forced)
	}
	if forced != 0 {
		t.Errorf("clean drain forced=%d want 0", forced)
	}
	srv.clientsMu.Lock()
	remaining, cp := srv.activeClients, cap(srv.clientFds)
	srv.clientsMu.Unlock()
	if remaining != 0 {
		t.Errorf("remaining=%d want 0", remaining)
	}
	if cp < 128 {
		t.Errorf("registry cap=%d want >=128 (grew past 64)", cp)
	}
}

func TestDrainTimeoutForceShutdown(t *testing.T) {
	srv, addr, _ := startDummyServer(t, 128)

	const linger = 6
	fds := make([]int, linger)
	for i := range fds {
		fds[i] = connectLoopback(t, addr) // idle: park in recv
	}
	waitForActive(t, srv, linger, 0, 2*time.Second)
	srv.clientsMu.Lock()
	registered := srv.activeClients
	srv.clientsMu.Unlock()
	if registered != linger {
		t.Fatalf("registered=%d want %d", registered, linger)
	}

	srv.ShutdownListener()

	forced, timedOut := srv.WaitClientsTimeout(150)
	if !timedOut {
		t.Errorf("drain of idle lingerers must time out")
	}
	if forced != linger {
		t.Errorf("forced=%d want %d (every lingering socket)", forced, linger)
	}
	if got := srv.ActiveClients(); got != 0 {
		t.Errorf("active after forced drain = %d want 0", got)
	}
	// Peers see EOF (server shutdown(SHUT_RDWR), never server close
	// from the drain side — the goroutines performed the sole close).
	for i, fd := range fds {
		buf := make([]byte, 1)
		n, err := unix.Read(fd, buf)
		if n > 0 {
			t.Errorf("linger %d: read n=%d err=%v want EOF/err", i, n, err)
		}
		_ = unix.Close(fd)
	}
}

func TestGlobalThreadCapParkingAndRaise(t *testing.T) {
	srv, addr, _ := startDummyServer(t, 64)
	srv.SetMaxThreads(2)

	// Fill both slots with idle conns (parked in recv).
	a := connectLoopback(t, addr)
	b := connectLoopback(t, addr)
	waitForActive(t, srv, 2, 0, 2*time.Second)

	// Third connection: accept() returns it, then the loop parks on
	// the cap holding the fd (never dropped). The peer must NOT get
	// a handler goroutine yet — ActiveClients stays 2.
	c := connectLoopback(t, addr)
	// Give the accept loop ample time to (incorrectly) admit c.
	time.Sleep(300 * time.Millisecond)
	srv.clientsMu.Lock()
	active := srv.activeClients
	srv.clientsMu.Unlock()
	if active != 2 {
		t.Fatalf("at-cap active=%d want 2 (third must park, not spawn)", active)
	}

	// c's request bytes wait in the kernel until admitted; after a
	// slot frees (close a), the parked loop admits c and serves it.
	_ = SendAll(c, []byte("GET /health HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"))
	_ = unix.Close(a)
	buf := make([]byte, 4096)
	var raw strings.Builder
	got := false
	for i := 0; i < 50 && !got; i++ {
		n, err := unix.Read(c, buf)
		if n > 0 {
			raw.Write(buf[:n])
			if strings.Contains(raw.String(), `"status":"ok"`) {
				got = true
			}
			continue
		}
		if err != nil {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if !got || !strings.Contains(raw.String(), `"status":"ok"`) {
		t.Fatalf("parked connection not served after slot freed: got=%v raw=%.120q", got, raw.String())
	}
	_ = unix.Close(b)
	_ = unix.Close(c)

	// Raising the cap wakes a parked accept loop immediately (C
	// clients_under_cap broadcast): cap 1 with one idle conn, park a
	// second, raise to 0 (unbounded), assert admission.
	srv2, addr2, _ := startDummyServer(t, 64)
	srv2.SetMaxThreads(1)
	x := connectLoopback(t, addr2)
	waitForActive(t, srv2, 1, 0, 2*time.Second)
	y := connectLoopback(t, addr2)
	time.Sleep(200 * time.Millisecond)
	if got := srv2.ActiveClients(); got != 1 {
		t.Fatalf("cap=1 active=%d want 1 (second parked)", got)
	}
	srv2.SetMaxThreads(0) // unbounded: broadcast admits y now
	waitForActive(t, srv2, 2, 0, 2*time.Second)
	_ = unix.Close(x)
	_ = unix.Close(y)
}

func TestGlobalCapStopWakesParkedAccept(t *testing.T) {
	srv, addr, done := startDummyServer(t, 64)
	srv.SetMaxThreads(1)
	a := connectLoopback(t, addr)
	waitForActive(t, srv, 1, 0, 2*time.Second)
	b := connectLoopback(t, addr) // parks the accept loop at cap
	time.Sleep(200 * time.Millisecond)

	// Shutting the listener down must wake the parked accept loop
	// (it observes !running, closes the held fd, exits) — Stop must
	// not hang behind the cap.
	srv.ShutdownListener()
	select {
	case err := <-done:
		if err != nil {
			t.Errorf("Run err = %v want nil (clean stop)", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("Run did not return after ShutdownListener with parked accept")
	}
	// The parked fd was closed by the loop (never registered): b's
	// read sees EOF/error, and a is still registered until drained.
	_ = unix.Close(a)
	_ = unix.Close(b)
}

func TestWaitClientsTimeoutZeroImmediate(t *testing.T) {
	srv, addr, _ := startDummyServer(t, 64)
	fd := connectLoopback(t, addr)
	waitForActive(t, srv, 1, 0, 2*time.Second)
	// Zero budget with a live client: expires immediately, forces 1.
	forced, timedOut := srv.WaitClientsTimeout(0)
	if !timedOut || forced != 1 {
		t.Errorf("zero-budget drain: forced=%d timedOut=%v want 1/true", forced, timedOut)
	}
	_ = unix.Close(fd)
	// Clean now: zero budget, no clients -> no timeout, no force.
	forced, timedOut = srv.WaitClientsTimeout(0)
	if timedOut || forced != 0 {
		t.Errorf("empty drain: forced=%d timedOut=%v want 0/false", forced, timedOut)
	}
}
