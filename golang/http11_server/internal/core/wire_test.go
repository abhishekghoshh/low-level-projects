package core_test

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"

	"http11_server/internal/core"
)

// rawClient is a from-scratch TCP client: unix.Socket + Connect +
// Send/Recv only (no net package). It proves the server speaks real
// HTTP/1.1 on a real TCP socket to a client that shares no stdlib code
// path with it.
type rawClient struct {
	fd int
}

func dialRaw(t *testing.T, addr string) *rawClient {
	t.Helper()
	ip, port := splitAddr(t, addr)
	fd, err := unix.Socket(unix.AF_INET, unix.SOCK_STREAM, 0)
	if err != nil {
		t.Fatalf("Socket: %v", err)
	}
	tv := unix.Timeval{Sec: 5, Usec: 0}
	_ = unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_RCVTIMEO, &tv)
	_ = unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_SNDTIMEO, &tv)
	if err := unix.Connect(fd, &unix.SockaddrInet4{Port: port, Addr: ip}); err != nil {
		unix.Close(fd)
		t.Fatalf("Connect %s: %v", addr, err)
	}
	return &rawClient{fd: fd}
}

func splitAddr(t *testing.T, addr string) ([4]byte, int) {
	t.Helper()
	i := strings.LastIndex(addr, ":")
	if i < 0 {
		t.Fatalf("bad addr %q", addr)
	}
	ip, ok := core.ParseIPv4(addr[:i])
	if !ok {
		t.Fatalf("bad ip %q", addr[:i])
	}
	var port int
	if _, err := fmt.Sscanf(addr[i+1:], "%d", &port); err != nil {
		t.Fatalf("bad port %q", addr[i+1:])
	}
	return ip, port
}

func (c *rawClient) Close() { _ = unix.Close(c.fd) }

// sendAll writes the full literal request.
func (c *rawClient) sendAll(t *testing.T, s string) {
	t.Helper()
	data := []byte(s)
	for len(data) > 0 {
		n, err := unix.Write(c.fd, data)
		if err != nil {
			t.Fatalf("client write: %v", err)
		}
		data = data[n:]
	}
}

// readHeaders reads until \r\n\r\n (byte at a time via Read).
func (c *rawClient) readHeaders(t *testing.T) string {
	t.Helper()
	var sb strings.Builder
	buf := make([]byte, 1)
	for !strings.HasSuffix(sb.String(), "\r\n\r\n") {
		n, err := unix.Read(c.fd, buf)
		if err != nil {
			t.Fatalf("read headers: %v (got %q)", err, sb.String())
		}
		if n == 0 {
			break
		}
		sb.WriteByte(buf[0])
	}
	return sb.String()
}

// readBodyCL reads exactly n body bytes (Content-Length framing).
func (c *rawClient) readBodyCL(t *testing.T, n int) string {
	t.Helper()
	buf := make([]byte, n)
	got := 0
	for got < n {
		m, err := unix.Read(c.fd, buf[got:])
		if err != nil {
			t.Fatalf("read body: %v", err)
		}
		if m == 0 {
			break
		}
		got += m
	}
	return string(buf[:got])
}

// readAllUntilEOF reads to EOF (Connection: close responses).
func (c *rawClient) readAllUntilEOF(t *testing.T) string {
	t.Helper()
	var sb strings.Builder
	buf := make([]byte, 4096)
	for {
		n, err := unix.Read(c.fd, buf)
		if n > 0 {
			sb.Write(buf[:n])
		}
		if err != nil || n == 0 {
			break
		}
	}
	return sb.String()
}

// readChunkedBody de-chunks a response body (test-side decoder).
func (c *rawClient) readChunkedBody(t *testing.T) string {
	t.Helper()
	var sb strings.Builder
	for {
		line := c.readLineRaw(t)
		var size int
		if _, err := fmt.Sscanf(line, "%x", &size); err != nil {
			t.Fatalf("bad chunk size line %q: %v", line, err)
		}
		if size == 0 {
			// trailing CRLF
			_ = c.readLineRaw(t)
			break
		}
		buf := make([]byte, size)
		got := 0
		for got < size {
			n, err := unix.Read(c.fd, buf[got:])
			if err != nil {
				t.Fatalf("chunk read: %v", err)
			}
			got += n
		}
		sb.Write(buf)
		_ = c.readLineRaw(t) // chunk trailing CRLF
	}
	return sb.String()
}

func (c *rawClient) readLineRaw(t *testing.T) string {
	t.Helper()
	var sb strings.Builder
	buf := make([]byte, 1)
	for {
		n, err := unix.Read(c.fd, buf)
		if err != nil {
			t.Fatalf("readLine: %v", err)
		}
		if n == 0 {
			break
		}
		sb.WriteByte(buf[0])
		if buf[0] == '\n' {
			break
		}
	}
	return sb.String()
}

// exchangeClose sends a Connection: close request and reads to EOF.
func exchangeClose(t *testing.T, addr, req string) string {
	t.Helper()
	c := dialRaw(t, addr)
	defer c.Close()
	c.sendAll(t, req)
	return c.readAllUntilEOF(t)
}

// parseCL extracts Content-Length from a raw header block.
func parseCL(t *testing.T, headers string) int {
	t.Helper()
	for _, line := range strings.Split(headers, "\r\n") {
		if strings.HasPrefix(strings.ToLower(line), "content-length:") {
			var n int
			_, _ = fmt.Sscanf(strings.TrimSpace(line[len("Content-Length:"):]), "%d", &n)
			return n
		}
	}
	t.Fatalf("no Content-Length in %q", headers)
	return -1
}

// testPub builds a temp public/ with index/css/js.
func testPub(t *testing.T) string {
	t.Helper()
	pub := filepath.Join(t.TempDir(), "public")
	if err := os.MkdirAll(pub, 0o755); err != nil {
		t.Fatal(err)
	}
	files := map[string]string{
		"index.html": "<html>TODO Manager</html>",
		"styles.css": "body{}",
		"app.js":     "console.log(1)",
	}
	for name, content := range files {
		if err := os.WriteFile(filepath.Join(pub, name), []byte(content), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	return pub
}

// startApp binds an App on 127.0.0.1:0 (ephemeral) and serves in a
// goroutine; cleanup stops it (exercising accept-wakeup on macOS).
func startApp(t *testing.T, pub string) (*core.App, string) {
	t.Helper()
	app, err := core.NewApp(0)
	if err != nil {
		t.Fatalf("NewApp: %v", err)
	}
	app.SetStaticDir(pub)
	app.AddRoute("GET", "/api/todos", func(ctx *core.Context, res *core.Response) {
		res.SetJSON(200, `{"items":[],"total":0,"page":1,"per_page":0,"total_pages":1}`)
		res.Chunked = true
	})
	app.AddRoute("POST", "/api/todos", func(ctx *core.Context, res *core.Response) {
		res.SetJSON(201, string(ctx.Request.Body))
	})
	app.AddRoute("GET", "/api/todos/:id", func(ctx *core.Context, res *core.Response) {
		id, _ := ctx.PathParam("id")
		res.SetJSON(200, `{"id":`+id+`}`)
	})
	done := make(chan error, 1)
	go func() { done <- app.Run() }()
	t.Cleanup(func() {
		app.Stop()
		select {
		case <-done:
		case <-time.After(6 * time.Second):
			t.Error("Run did not return after Stop (accept wakeup failed?)")
		}
	})
	return app, app.ListenAddr()
}

func TestWireStatusLineAndCL(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	raw := exchangeClose(t, addr, "GET /api/todos/7 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	if !strings.HasPrefix(raw, "HTTP/1.1 200 OK\r\n") {
		t.Fatalf("status line = %.80q", raw)
	}
	hdrEnd := strings.Index(raw, "\r\n\r\n")
	hdr, body := raw[:hdrEnd], raw[hdrEnd+4:]
	if !strings.Contains(hdr, "Connection: close") {
		t.Errorf("Connection header = %q", hdr)
	}
	if cl := parseCL(t, hdr); cl != len(body) {
		t.Errorf("Content-Length %d != body %q", cl, body)
	}
	if body != `{"id":7}` {
		t.Errorf("body = %q", body)
	}
}

func TestWireChunkedListFraming(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	c := dialRaw(t, addr)
	defer c.Close()
	c.sendAll(t, "GET /api/todos HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	hdr := c.readHeaders(t)
	if !strings.Contains(hdr, "Transfer-Encoding: chunked") {
		t.Fatalf("chunked header missing: %q", hdr)
	}
	if strings.Contains(hdr, "Content-Length") {
		t.Errorf("chunked must not carry CL: %q", hdr)
	}
	body := c.readChunkedBody(t)
	if !strings.Contains(body, `"total":0`) {
		t.Errorf("dechunked body = %q", body)
	}
}

func TestWireKeepAliveSecondRequest(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	c := dialRaw(t, addr)
	defer c.Close()
	c.sendAll(t, "GET /api/todos/1 HTTP/1.1\r\nHost: x\r\n\r\n")
	hdr := c.readHeaders(t)
	if !strings.Contains(hdr, "Connection: keep-alive") {
		t.Fatalf("expected keep-alive: %q", hdr)
	}
	body := c.readBodyCL(t, parseCL(t, hdr))
	if body != `{"id":1}` {
		t.Fatalf("first body = %q", body)
	}
	// Second request on the SAME connection.
	c.sendAll(t, "GET /api/todos/2 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	hdr2 := c.readHeaders(t)
	body2 := c.readBodyCL(t, parseCL(t, hdr2))
	if body2 != `{"id":2}` {
		t.Errorf("second body = %q headers %q", body2, hdr2)
	}
}

func TestWireHTTP10Closes(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	raw := exchangeClose(t, addr, "GET /api/todos/3 HTTP/1.0\r\n\r\n")
	if !strings.HasPrefix(raw, "HTTP/1.1 200 OK\r\n") || !strings.Contains(raw, "Connection: close") {
		t.Fatalf("1.0 response = %.200q", raw)
	}
	if !strings.Contains(raw, `{"id":3}`) {
		t.Errorf("body missing: %q", raw)
	}
}

func TestWireMalformedCloses(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	raw := exchangeClose(t, addr, "GARBAGE\r\n\r\n")
	if raw != "" {
		t.Errorf("malformed request must close silently, got %q", raw)
	}
}

func TestWireOversizedCL(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	raw := exchangeClose(t, addr,
		"POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Length: 4194305\r\nConnection: close\r\n\r\n")
	// No body bytes were sent, so the 400 body arrives in full.
	if !strings.HasPrefix(raw, "HTTP/1.1 400 Bad Request\r\n") || !strings.Contains(raw, "Payload too large") {
		t.Fatalf("oversized CL = %.300q", raw)
	}
}

func TestWireChunkedPOST(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	body := `{"title":"chunked-in"}`
	half := len(body) / 2
	req := "POST /api/todos HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n" +
		fmt.Sprintf("%x;foo=bar\r\n%s\r\n", half, body[:half]) +
		fmt.Sprintf("%x\r\n%s\r\n", len(body)-half, body[half:]) +
		"0\r\nX-Trailer: 1\r\n\r\n"
	raw := exchangeClose(t, addr, req)
	if !strings.HasPrefix(raw, "HTTP/1.1 201 Created\r\n") || !strings.Contains(raw, "chunked-in") {
		t.Fatalf("chunked POST = %.300q", raw)
	}
}

func TestWireStaticAndTraversal(t *testing.T) {
	_, addr := startApp(t, testPub(t))
	raw := exchangeClose(t, addr, "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	if !strings.Contains(raw, "TODO Manager") || !strings.Contains(raw, "text/html") {
		t.Fatalf("static / = %.300q", raw)
	}
	raw = exchangeClose(t, addr, "GET /../src/db.c HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	if !strings.HasPrefix(raw, "HTTP/1.1 400 Bad Request\r\n") || !strings.Contains(raw, "Invalid path") {
		t.Fatalf("traversal = %.300q", raw)
	}
	raw = exchangeClose(t, addr, "GET /%2e%2e/src/db.c HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	if !strings.Contains(raw, "Invalid path") {
		t.Fatalf("escaped traversal = %.300q", raw)
	}
	raw = exchangeClose(t, addr, "GET /nope.txt HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
	if !strings.HasPrefix(raw, "HTTP/1.1 404 Not Found\r\n") || !strings.Contains(raw, `"Not Found"`) {
		t.Fatalf("unknown static = %.300q", raw)
	}
}

func TestWireGracefulStopWakesAccept(t *testing.T) {
	// startApp's cleanup already asserts Run returns; here we assert
	// Stop is prompt with an idle keep-alive client attached.
	app, addr := startApp(t, testPub(t))
	c := dialRaw(t, addr)
	c.sendAll(t, "GET /api/todos/1 HTTP/1.1\r\nHost: x\r\n\r\n")
	hdr := c.readHeaders(t)
	_ = c.readBodyCL(t, parseCL(t, hdr))
	start := time.Now()
	done := make(chan struct{})
	go func() { app.Stop(); close(done) }()
	select {
	case <-done:
		if el := time.Since(start); el > 4*time.Second {
			t.Errorf("Stop took %v with idle client, want << 5s drain", el)
		}
	case <-time.After(6 * time.Second):
		t.Fatal("Stop hung with idle keep-alive client")
	}
	c.Close()
	// New connections after stop must be refused.
	fd, err := unix.Socket(unix.AF_INET, unix.SOCK_STREAM, 0)
	if err == nil {
		ip, port := splitAddr(t, addr)
		if cerr := unix.Connect(fd, &unix.SockaddrInet4{Port: port, Addr: ip}); cerr == nil {
			t.Error("connect succeeded after Stop")
		}
		unix.Close(fd)
	}
}
