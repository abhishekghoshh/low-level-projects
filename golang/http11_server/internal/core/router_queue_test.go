package core

import (
	"fmt"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// Per-route concurrency queue tests (C test_route_queue_timeout.c):
// gated handler over loopback TCP — queued admission on release
// (200), timeout fallback (429 + Retry-After), shutdown wakeup
// (503 + Retry-After: 1). Raw unix-socket clients only.

type gate struct {
	mu      sync.Mutex
	cond    *sync.Cond
	entered bool
	release bool
	manual  bool
	holdMs  int
	calls   atomic.Int32
}

func newGate(manual bool, holdMs int) *gate {
	g := &gate{manual: manual, holdMs: holdMs}
	g.cond = sync.NewCond(&g.mu)
	return g
}

func (g *gate) handler(ctx *Context, res *Response) {
	g.calls.Add(1)
	if g.manual {
		g.mu.Lock()
		g.entered = true
		g.cond.Broadcast()
		for !g.release {
			g.cond.Wait()
		}
		g.mu.Unlock()
	} else if g.holdMs > 0 {
		time.Sleep(time.Duration(g.holdMs) * time.Millisecond)
	}
	res.SetJSON(200, `{"ok":true}`)
}

func (g *gate) waitEntered(t *testing.T) {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	g.mu.Lock()
	for !g.entered {
		if time.Now().After(deadline) {
			g.mu.Unlock()
			t.Fatal("gated handler never entered")
		}
		// timed wait via goroutine-free poll on cond with timeout hack:
		// unlock, sleep, relock (test-only, correctness over elegance)
		g.mu.Unlock()
		time.Sleep(2 * time.Millisecond)
		g.mu.Lock()
	}
	g.mu.Unlock()
}

func (g *gate) releaseGate() {
	g.mu.Lock()
	g.release = true
	g.cond.Broadcast()
	g.mu.Unlock()
}

// httpCall records one loopback GET outcome (written by its goroutine).
type httpCall struct {
	addr    string
	path    string
	status  int
	retry   string
	gotResp bool
}

func (c *httpCall) run() {
	fd, err := dialRaw(c.addr)
	if err != nil {
		return
	}
	defer closeFD2(fd)
	req := fmt.Sprintf("GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", c.path)
	if err := writeAllRaw(fd, req); err != nil {
		return
	}
	raw := readAllRaw(fd)
	c.gotResp = raw != ""
	var code int
	if _, err := fmt.Sscanf(raw, "HTTP/1.1 %d", &code); err == nil {
		c.status = code
	}
	for _, line := range strings.Split(raw, "\r\n") {
		if strings.HasPrefix(strings.ToLower(line), "retry-after:") {
			c.retry = strings.TrimSpace(line[len("Retry-After:"):])
		}
	}
}

// dialRaw/writeAllRaw/readAllRaw are minimal raw-socket helpers
// (unix syscalls via this package's wrappers).
func dialRaw(addr string) (int, error) {
	ipStr, portStr, _ := strings.Cut(addr, ":")
	ip, ok := ParseIPv4(ipStr)
	if !ok {
		return -1, fmt.Errorf("bad ip %q", ipStr)
	}
	var port int
	fmt.Sscanf(portStr, "%d", &port)
	fd, err := Socket()
	if err != nil {
		return -1, err
	}
	SetClientTimeouts(fd)
	if err := ConnectFD(fd, ip, port); err != nil {
		CloseFD(fd)
		return -1, err
	}
	return fd, nil
}

func closeFD2(fd int) { CloseFD(fd) }

func writeAllRaw(fd int, s string) error { return SendAll(fd, []byte(s)) }

func readAllRaw(fd int) string {
	var sb strings.Builder
	buf := make([]byte, 4096)
	for {
		n, err := RecvFdTimeout(fd, buf)
		if n > 0 {
			sb.Write(buf[:n])
		}
		if err != nil || n == 0 {
			break
		}
	}
	return sb.String()
}

func startQueuedApp(t *testing.T, g *gate, maxConc, waitMs int) (*App, string, chan error) {
	t.Helper()
	app, err := NewApp(0)
	if err != nil {
		t.Fatalf("NewApp: %v", err)
	}
	app.AddRouteWithPolicy("GET", "/work", g.handler, maxConc, waitMs)
	done := make(chan error, 1)
	go func() { done <- app.Run() }()
	t.Cleanup(func() {
		app.Stop()
		select {
		case <-done:
		case <-time.After(6 * time.Second):
			t.Error("Run did not return after Stop")
		}
	})
	return app, app.ListenAddr(), done
}

func TestQueuedRequestAdmittedOnRelease(t *testing.T) {
	g := newGate(true, 0)
	_, addr, _ := startQueuedApp(t, g, 1, 500)

	c1 := &httpCall{addr: addr, path: "/work"}
	var wg sync.WaitGroup
	wg.Add(1)
	go func() { defer wg.Done(); c1.run() }()
	g.waitEntered(t)

	c2 := &httpCall{addr: addr, path: "/work"}
	wg.Add(1)
	go func() { defer wg.Done(); c2.run() }()
	time.Sleep(120 * time.Millisecond) // queued, inside the 500ms wait
	g.releaseGate()
	wg.Wait()

	if c1.status != 200 || c2.status != 200 {
		t.Fatalf("queued admission: c1=%d c2=%d want 200/200", c1.status, c2.status)
	}
	if g.calls.Load() != 2 {
		t.Errorf("handler invocations = %d want 2", g.calls.Load())
	}
}

func TestQueuedRequestTimesOut429(t *testing.T) {
	g := newGate(true, 0)
	_, addr, _ := startQueuedApp(t, g, 1, 80)

	c1 := &httpCall{addr: addr, path: "/work"}
	var wg sync.WaitGroup
	wg.Add(1)
	go func() { defer wg.Done(); c1.run() }()
	g.waitEntered(t)

	c2 := &httpCall{addr: addr, path: "/work"}
	wg.Add(1)
	go func() { defer wg.Done(); c2.run() }()
	time.Sleep(250 * time.Millisecond) // past the 80ms wait, c1 still holds
	g.releaseGate()
	wg.Wait()

	if c1.status != 200 {
		t.Errorf("c1 = %d want 200", c1.status)
	}
	if c2.status != 429 {
		t.Fatalf("c2 = %d want 429 (Retry-After=%q)", c2.status, c2.retry)
	}
	// Retry-After = ceil(wait_ms/1000), min 1 -> 80ms -> "1".
	if c2.retry != "1" {
		t.Errorf("Retry-After = %q want 1", c2.retry)
	}
	if g.calls.Load() != 1 {
		t.Errorf("handler invocations = %d want 1 (timed-out waiter never ran)", g.calls.Load())
	}
}

func TestQueuedWaiterWakes503OnStop(t *testing.T) {
	g := newGate(true, 0)
	app, addr, _ := startQueuedApp(t, g, 1, 5000)

	c1 := &httpCall{addr: addr, path: "/work"}
	var wg sync.WaitGroup
	wg.Add(1)
	go func() { defer wg.Done(); c1.run() }()
	g.waitEntered(t)

	c2 := &httpCall{addr: addr, path: "/work"}
	wg.Add(1)
	go func() { defer wg.Done(); c2.run() }()
	time.Sleep(100 * time.Millisecond) // c2 parked in the route queue

	// Release c1 from a helper so Stop's join can complete; c2 must
	// wake with 503 + Retry-After: 1 (strict — C's second test).
	go func() {
		time.Sleep(200 * time.Millisecond)
		g.releaseGate()
	}()
	app.Stop()
	wg.Wait()

	if c2.status != 503 {
		t.Fatalf("c2 = %d want 503 on stop (retry=%q gotResp=%v)", c2.status, c2.retry, c2.gotResp)
	}
	if c2.retry != "1" {
		t.Errorf("503 Retry-After = %q want 1", c2.retry)
	}
	if g.calls.Load() != 1 {
		t.Errorf("handler invocations = %d want 1", g.calls.Load())
	}
	if c1.status != 200 {
		t.Errorf("c1 = %d want 200 (released holder finishes)", c1.status)
	}
}

func TestRouteImmediate429ZeroWaitAndUnbounded(t *testing.T) {
	// Zero wait: saturated -> immediate 429 without queueing.
	g := newGate(true, 0)
	_, addr, _ := startQueuedApp(t, g, 1, 0)

	c1 := &httpCall{addr: addr, path: "/work"}
	var wg sync.WaitGroup
	wg.Add(1)
	go func() { defer wg.Done(); c1.run() }()
	g.waitEntered(t)

	start := time.Now()
	c2 := &httpCall{addr: addr, path: "/work"}
	c2.run()
	if c2.status != 429 {
		t.Fatalf("zero-wait saturated = %d want immediate 429", c2.status)
	}
	if time.Since(start) > time.Second {
		t.Errorf("zero-wait 429 took %v (must be immediate)", time.Since(start))
	}
	g.releaseGate()
	wg.Wait()

	// Unbounded route (AddRoute): never gated.
	app, err := NewApp(0)
	if err != nil {
		t.Fatal(err)
	}
	defer app.Stop()
	app.AddRoute("GET", "/free", func(ctx *Context, res *Response) {
		res.SetJSON(200, `{"ok":true}`)
	})
	done := make(chan error, 1)
	go func() { done <- app.Run() }()
	defer func() {
		app.Stop()
		<-done
	}()
	var wg2 sync.WaitGroup
	codes := make([]int, 8)
	for i := range codes {
		wg2.Add(1)
		go func(idx int) {
			defer wg2.Done()
			c := &httpCall{addr: app.ListenAddr(), path: "/free"}
			c.run()
			codes[idx] = c.status
		}(i)
	}
	wg2.Wait()
	for i, code := range codes {
		if code != 200 {
			t.Errorf("unbounded concurrent %d = %d want 200", i, code)
		}
	}
}
