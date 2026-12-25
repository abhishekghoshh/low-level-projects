package core

import (
	"errors"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// socketPairForParse creates an AF_UNIX socketpair, feeds raw request
// bytes from a goroutine writer (ParseRequest reads byte-wise, so the
// writer must not block the test), and keeps the read end open.
// We test the real parser against real kernel socket buffers.
func socketPairForParse(t *testing.T, raw string) int {
	t.Helper()
	fds, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	if err != nil {
		t.Fatalf("Socketpair: %v", err)
	}
	readFD, writeFD := fds[0], fds[1]
	// Bound every read so a parser bug fails fast instead of hanging.
	tv := timeoutVal(5 * time.Second)
	_ = unix.SetsockoptTimeval(readFD, unix.SOL_SOCKET, unix.SO_RCVTIMEO, &tv)
	go func() {
		defer func() { _ = unix.Close(writeFD) }()
		_, _ = unix.Write(writeFD, []byte(raw))
	}()
	t.Cleanup(func() { _ = unix.Close(readFD) })
	return readFD
}

func TestParseSimpleGET(t *testing.T) {
	fd := socketPairForParse(t, "GET /hello?x=1&y=two+words HTTP/1.1\r\nHost: example\r\n\r\n")
	req, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("ParseRequest: %v", err)
	}
	if req.Method != "GET" || req.Path != "/hello" || req.Version != "HTTP/1.1" {
		t.Errorf("line = %q %q %q", req.Method, req.Path, req.Version)
	}
	if v, _ := req.QueryValue("x"); v != "1" {
		t.Errorf("query x = %q", v)
	}
	if v, _ := req.QueryValue("y"); v != "two words" {
		t.Errorf("query y (+ decode) = %q", v)
	}
	if h := req.Header("host"); h != "example" {
		t.Errorf("Host (case-insensitive) = %q", h)
	}
	if !req.KeepAlive {
		t.Errorf("HTTP/1.1 default keep-alive = false, want true")
	}
	if req.RawTarget != "/hello?x=1&y=two+words" {
		t.Errorf("RawTarget = %q", req.RawTarget)
	}
}

func TestParseURLDecode(t *testing.T) {
	fd := socketPairForParse(t, "GET /a%20b/%zz/%41+c HTTP/1.1\r\n\r\n")
	req, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("ParseRequest: %v", err)
	}
	// %20->space, %zz invalid copied literally, %41->A, +->space.
	if req.Path != "/a b/%zz/A c" {
		t.Errorf("decoded path = %q", req.Path)
	}
	if req.RawTarget != "/a%20b/%zz/%41+c" {
		t.Errorf("RawTarget = %q", req.RawTarget)
	}
}

func TestParseKeepAliveMatrix(t *testing.T) {
	cases := []struct {
		raw  string
		want bool
		name string
	}{
		{"GET / HTTP/1.1\r\n\r\n", true, "1.1 default"},
		{"GET / HTTP/1.1\r\nConnection: close\r\n\r\n", false, "1.1 close"},
		{"GET / HTTP/1.1\r\nConnection: CLOSE\r\n\r\n", false, "1.1 CLOSE case"},
		{"GET / HTTP/1.0\r\n\r\n", false, "1.0 default close"},
		{"GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n", true, "1.0 keep-alive"},
		{"GET / HTTP/1.0\r\nConnection: close\r\n\r\n", false, "1.0 close"},
	}
	for _, tc := range cases {
		fd := socketPairForParse(t, tc.raw)
		req, err := ParseRequest(fd)
		if err != nil {
			t.Fatalf("%s: %v", tc.name, err)
		}
		if req.KeepAlive != tc.want {
			t.Errorf("%s: KeepAlive = %v, want %v", tc.name, req.KeepAlive, tc.want)
		}
	}
}

func TestParseContentLengthBody(t *testing.T) {
	body := `{"title":"x"}`
	fd := socketPairForParse(t, "POST /api/todos HTTP/1.1\r\nContent-Length: "+itoa(len(body))+"\r\n\r\n"+body)
	req, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("ParseRequest: %v", err)
	}
	if string(req.Body) != body {
		t.Errorf("body = %q", req.Body)
	}
}

func TestParseChunkedExtensionsAndTrailers(t *testing.T) {
	raw := "POST /api/todos HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTrailer: X-Checksum\r\n\r\n" +
		"5;foo=bar;baz\r\nhello\r\n" +
		"6\r\n world\r\n" +
		"0\r\nX-Checksum: abc123\r\n\r\n"
	fd := socketPairForParse(t, raw)
	req, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("ParseRequest chunked: %v", err)
	}
	if string(req.Body) != "hello world" {
		t.Errorf("chunked body = %q, want %q", req.Body, "hello world")
	}
	// Chunked must win even when Content-Length is also present (C order).
	raw2 := "POST /x HTTP/1.1\r\nTransfer-Encoding: gzip, chunked\r\nContent-Length: 999\r\n\r\n" +
		"2\r\nok\r\n0\r\n\r\n"
	fd2 := socketPairForParse(t, raw2)
	req2, err := ParseRequest(fd2)
	if err != nil {
		t.Fatalf("ParseRequest chunked-wins: %v", err)
	}
	if string(req2.Body) != "ok" {
		t.Errorf("chunked-wins body = %q", req2.Body)
	}
}

func TestParseOversizedContentLength(t *testing.T) {
	fd := socketPairForParse(t, "POST / HTTP/1.1\r\nContent-Length: 4194305\r\n\r\n")
	_, err := ParseRequest(fd)
	if !errors.Is(err, ErrOversized) {
		t.Fatalf("err = %v, want ErrOversized", err)
	}
}

func TestParseOversizedChunked(t *testing.T) {
	big := strings.Repeat("a", MaxBodySize+16)
	raw := "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n" +
		itoa(len(big)) + "\r\n" + big + "\r\n0\r\n\r\n"
	// itoa is decimal; chunk size must be hex — rewrite properly:
	raw = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n" +
		hexStr(len(big)) + "\r\n" + big + "\r\n0\r\n\r\n"
	fd := socketPairForParse(t, raw)
	_, err := ParseRequest(fd)
	if !errors.Is(err, ErrOversized) {
		t.Fatalf("err = %v, want ErrOversized", err)
	}
}

func TestParseMalformed(t *testing.T) {
	for _, raw := range []string{
		"GARBAGE\r\n\r\n",
		"GET /only-two HTTP/1.1\r\n\r\n", // actually valid 3 tokens? method=/only-two? no: fields=[GET,/only-two,HTTP/1.1] valid — skip
		"",
		"GET\r\n\r\n",
	} {
		_ = raw
	}
	// Truly malformed: fewer than 3 tokens.
	for _, raw := range []string{"GARBAGE\r\n\r\n", "GET\r\n\r\n", "GET /x\r\n\r\n"} {
		fd := socketPairForParse(t, raw)
		if _, err := ParseRequest(fd); !errors.Is(err, ErrParse) {
			t.Errorf("ParseRequest(%q) err = %v, want ErrParse", raw, err)
		}
	}
	// Empty EOF.
	fd := socketPairForParse(t, "")
	if _, err := ParseRequest(fd); !errors.Is(err, ErrParse) {
		t.Errorf("empty err = %v, want ErrParse", err)
	}
}

func TestParseHeaderCapsAndSkip(t *testing.T) {
	var b strings.Builder
	b.WriteString("GET / HTTP/1.1\r\n")
	for i := 0; i < MaxHeaders+10; i++ {
		b.WriteString("X-H: v\r\n")
	}
	b.WriteString("NoColonLine\r\n")
	b.WriteString("\r\n")
	fd := socketPairForParse(t, b.String())
	req, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("ParseRequest: %v", err)
	}
	if len(req.Headers) != MaxHeaders {
		t.Errorf("headers stored = %d, want cap %d", len(req.Headers), MaxHeaders)
	}
}

func TestParseQueryCapsAndNoEquals(t *testing.T) {
	var b strings.Builder
	b.WriteString("GET /?a=1&novalue&")
	for i := 0; i < MaxQueryParams+5; i++ {
		b.WriteString("k=v&")
	}
	b.WriteString(" HTTP/1.1\r\n\r\n")
	// NB: space before HTTP would break tokenization of target; build correctly:
	raw := "GET /?a=1&novalue&" + strings.Repeat("k=v&", MaxQueryParams+5) + " HTTP/1.1\r\n\r\n"
	_ = b
	fd := socketPairForParse(t, raw)
	req, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("ParseRequest: %v", err)
	}
	if len(req.Query) > MaxQueryParams {
		t.Errorf("query stored = %d, want <= %d", len(req.Query), MaxQueryParams)
	}
	if v, ok := req.QueryValue("novalue"); ok {
		t.Errorf("novalue (no '=') stored as %q, want skipped (C continues)", v)
	}
}

// hexStr formats n as lowercase hex (chunk-size helper for tests).
func hexStr(n int) string {
	if n == 0 {
		return "0"
	}
	const digits = "0123456789abcdef"
	var buf [16]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = digits[n%16]
		n /= 16
	}
	return string(buf[i:])
}

func TestParseDoesNotOverReadPipelined(t *testing.T) {
	// Two requests back-to-back on one socketpair: byte-wise ReadLine
	// must leave the second request untouched for the next parse.
	raw := "GET /one HTTP/1.1\r\nHost: x\r\n\r\n" +
		"POST /two HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc"
	fd := socketPairForParse(t, raw)
	r1, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("first parse: %v", err)
	}
	if r1.Path != "/one" {
		t.Errorf("first path = %q", r1.Path)
	}
	r2, err := ParseRequest(fd)
	if err != nil {
		t.Fatalf("second parse (pipelined): %v", err)
	}
	if r2.Path != "/two" || string(r2.Body) != "abc" {
		t.Errorf("second = %q body %q", r2.Path, r2.Body)
	}
}
