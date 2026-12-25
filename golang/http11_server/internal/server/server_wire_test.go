package server_test

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"

	"http11_server/internal/core"
	"http11_server/internal/server"
	"http11_server/internal/store"
	"http11_server/internal/todos"
)

// --- Raw-wire helpers (unix syscalls only; mirror core's wire client) ---

func dialAddr(t *testing.T, addr string) int {
	t.Helper()
	ip, port := splitHostPort(t, addr)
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
	t.Cleanup(func() { unix.Close(fd) })
	return fd
}

func splitHostPort(t *testing.T, addr string) ([4]byte, int) {
	t.Helper()
	i := strings.LastIndex(addr, ":")
	ip, ok := core.ParseIPv4(addr[:i])
	if !ok {
		t.Fatalf("bad ip in %q", addr)
	}
	var port int
	if _, err := fmt.Sscanf(addr[i+1:], "%d", &port); err != nil {
		t.Fatalf("bad port %q", addr)
	}
	return ip, port
}

func writeAll(t *testing.T, fd int, s string) {
	t.Helper()
	b := []byte(s)
	for len(b) > 0 {
		n, err := unix.Write(fd, b)
		if err != nil {
			t.Fatalf("write: %v", err)
		}
		b = b[n:]
	}
}

// readResp reads one response: headers + (CL body | chunked body).
// Returns status, headers text, body text.
func readResp(t *testing.T, fd int) (int, string, string) {
	t.Helper()
	hdr := readLineCRLF(t, fd)
	// status line: HTTP/1.1 <code> <text>
	var code int
	if _, err := fmt.Sscanf(hdr, "HTTP/1.1 %d", &code); err != nil {
		t.Fatalf("status line %q: %v", hdr, err)
	}
	var all strings.Builder
	all.WriteString(hdr)
	cl, chunked := -1, false
	for {
		line := readLineCRLF(t, fd)
		all.WriteString(line)
		lower := strings.ToLower(line)
		if strings.HasPrefix(lower, "content-length:") {
			_, _ = fmt.Sscanf(strings.TrimSpace(line[len("Content-Length:"):]), "%d", &cl)
		}
		if strings.HasPrefix(lower, "transfer-encoding:") && strings.Contains(lower, "chunked") {
			chunked = true
		}
		if line == "\r\n" {
			break
		}
	}
	if chunked {
		return code, all.String(), readChunked(t, fd)
	}
	if cl < 0 {
		return code, all.String(), ""
	}
	buf := make([]byte, cl)
	got := 0
	for got < cl {
		n, err := unix.Read(fd, buf[got:])
		if err != nil {
			t.Fatalf("read body: %v", err)
		}
		if n == 0 {
			break
		}
		got += n
	}
	return code, all.String(), string(buf[:got])
}

func readLineCRLF(t *testing.T, fd int) string {
	t.Helper()
	var sb strings.Builder
	buf := make([]byte, 1)
	for {
		n, err := unix.Read(fd, buf)
		if err != nil {
			t.Fatalf("readLine: %v (partial %q)", err, sb.String())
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

func readChunked(t *testing.T, fd int) string {
	t.Helper()
	var sb strings.Builder
	for {
		line := readLineCRLF(t, fd)
		var size int
		if _, err := fmt.Sscanf(strings.TrimSpace(line), "%x", &size); err != nil {
			t.Fatalf("chunk size %q: %v", line, err)
		}
		if size == 0 {
			_ = readLineCRLF(t, fd)
			break
		}
		buf := make([]byte, size)
		got := 0
		for got < size {
			n, err := unix.Read(fd, buf[got:])
			if err != nil {
				t.Fatalf("chunk body: %v", err)
			}
			got += n
		}
		sb.Write(buf)
		_ = readLineCRLF(t, fd)
	}
	return sb.String()
}

// readAll reads to EOF (Connection: close exchanges).
func readAll(t *testing.T, fd int) string {
	t.Helper()
	var sb strings.Builder
	buf := make([]byte, 4096)
	for {
		n, err := unix.Read(fd, buf)
		if n > 0 {
			sb.Write(buf[:n])
		}
		if err != nil || n == 0 {
			break
		}
	}
	return sb.String()
}

// exchange sends one Connection: close request, reads raw to EOF.
// Best-effort write: oversized-body tests deliberately trigger a
// server-side close mid-upload (parser rejects before draining the
// body), so a broken pipe while writing the tail is expected and the
// already-sent prefix still yields the 400 response.
func exchange(t *testing.T, addr, req string) string {
	t.Helper()
	fd := dialAddr(t, addr)
	writeAllBestEffort(fd, req)
	return readAll(t, fd)
}

// writeAllBestEffort writes as much as the peer accepts, ignoring
// errors (see exchange).
func writeAllBestEffort(fd int, s string) {
	b := []byte(s)
	for len(b) > 0 {
		n, err := unix.Write(fd, b)
		if err != nil || n == 0 {
			return
		}
		b = b[n:]
	}
}

// doReq performs one request on a fresh connection (Connection: close)
// and parses the response. Body is sent with Content-Length framing
// unless empty.
func doReq(t *testing.T, addr, method, path, accept, body string) (int, string, string) {
	t.Helper()
	return doReqHdrs(t, addr, method, path, accept, body, nil)
}

// doReqHdrs is doReq with extra raw headers ("Name: value" lines).
func doReqHdrs(t *testing.T, addr, method, path, accept, body string, extra []string) (int, string, string) {
	t.Helper()
	var b strings.Builder
	fmt.Fprintf(&b, "%s %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n", method, path)
	if accept != "" {
		fmt.Fprintf(&b, "Accept: %s\r\n", accept)
	}
	for _, h := range extra {
		b.WriteString(h + "\r\n")
	}
	if body != "" {
		fmt.Fprintf(&b, "Content-Type: application/json\r\nContent-Length: %d\r\n", len(body))
	}
	b.WriteString("\r\n")
	b.WriteString(body)
	fd := dialAddr(t, addr)
	writeAll(t, fd, b.String())
	return readResp(t, fd)
}

// hdrValue extracts the first header value (case-insensitive) from a
// raw response-headers block, "" when absent (test helper).
func hdrValue(hdr, name string) string {
	for _, line := range strings.Split(hdr, "\r\n") {
		i := strings.Index(line, ":")
		if i < 0 {
			continue
		}
		if strings.EqualFold(strings.TrimSpace(line[:i]), name) {
			return strings.TrimSpace(line[i+1:])
		}
	}
	return ""
}

// hasHeader reports whether hdr carries name (case-insensitive).
func hasHeader(hdr, name string) bool { return hdrValue(hdr, name) != "" }

// newCacheTestFixture builds a CacheInterceptor bound to st with its
// SWR pool enabled (mirrors main.go's best-effort pool start; the
// cleanup destroys it after the app stops, in shutdown_app order).
func newCacheTestFixture(t *testing.T, st *store.Store) *server.CacheInterceptor {
	t.Helper()
	ci := server.NewCacheInterceptor(core.NewCache(core.DefaultCacheCapacity), st)
	if !ci.EnablePool() {
		t.Fatal("EnablePool failed")
	}
	t.Cleanup(ci.Destroy)
	return ci
}

// registerFullChain wires the C-order chain into app: logger -> cache
// -> content-negotiation -> common-headers. The cache link carries
// the LRU/store state; cache may be nil (stateless-links-only apps).
func registerFullChain(app *core.App, cache *server.CacheInterceptor) {
	app.AddInterceptor(core.Interceptor{Name: "request-logger",
		Before: server.LogBefore, After: server.LogAfter})
	if cache != nil {
		app.AddInterceptor(cache.CacheLink())
	}
	app.AddInterceptor(core.Interceptor{Name: "content-negotiation",
		Before: server.ContentNegotiationBefore, After: server.ContentNegotiationAfter})
	app.AddInterceptor(core.Interceptor{Name: "common-headers",
		Before: server.HeadersBefore})
}

// newTestApp builds the full wired App on an ephemeral port,
// registering interceptors and routes explicitly here — the same
// block cmd/server/main.go runs (tests can't call main): cache link
// included, per-route caps included, 32-thread global cap included.
func newTestApp(t *testing.T) (*core.App, string) {
	t.Helper()
	st, err := store.Open(filepath.Join(t.TempDir(), "todos.db"))
	if err != nil {
		t.Fatalf("store.Open: %v", err)
	}
	t.Cleanup(func() { st.Close() })
	pub := filepath.Join(t.TempDir(), "public")
	if err := os.MkdirAll(pub, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(pub, "index.html"), []byte("<html>TODO Manager</html>"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(pub, "styles.css"), []byte("body{}"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(pub, "app.js"), []byte("console.log(1)"), 0o644); err != nil {
		t.Fatal(err)
	}
	app, err := core.NewApp(0)
	if err != nil {
		t.Fatalf("core.NewApp: %v", err)
	}
	cache := newCacheTestFixture(t, st)
	registerFullChain(app, cache)
	app.SetMaxThreads(32)
	h := &todos.Handler{Store: st}
	app.AddRouteWithLimit("GET", "/api/todos", h.List, 16)
	app.AddRouteWithLimit("PUT", "/api/todos/reorder", h.Reorder, 8)
	app.AddRouteWithLimit("GET", "/api/todos/:id", h.Get, 32)
	app.AddRouteWithPolicy("POST", "/api/todos", h.Create, 8, 250)
	app.AddRouteWithLimit("PUT", "/api/todos/:id", h.Update, 8)
	app.AddRouteWithLimit("DELETE", "/api/todos/:id", h.Delete, 8)
	app.SetStaticDir(pub)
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
	return app, app.ListenAddr()
}

func TestCRUDLifecycleWire(t *testing.T) {
	_, addr := newTestApp(t)

	code, hdr, b := doReq(t, addr, "POST", "/api/todos", "",
		`{"title":"ship it","description":"demo","priority":3}`)
	if code != 201 {
		t.Fatalf("POST = %d %s hdr=%s", code, b, hdr)
	}
	if !strings.Contains(hdr, "X-Framework: FromScratchC-REST/1.0") {
		t.Errorf("X-Framework missing:\n%s", hdr)
	}
	if !strings.Contains(hdr, "Content-Type: application/json") {
		t.Errorf("Content-Type = %s", hdr)
	}
	var todo store.Todo
	if err := json.Unmarshal([]byte(b), &todo); err != nil {
		t.Fatalf("decode created: %v (%s)", err, b)
	}
	if todo.ID <= 0 || todo.Title != "ship it" {
		t.Fatalf("created = %+v", todo)
	}

	code, _, b = doReq(t, addr, "GET", fmt.Sprintf("/api/todos/%d", todo.ID), "", "")
	if code != 200 || !strings.Contains(b, `"ship it"`) {
		t.Fatalf("GET one = %d %s", code, b)
	}

	// List envelope (chunked framing asserted via headers+dechunk).
	code, hdr, b = doReq(t, addr, "GET", "/api/todos", "", "")
	if code != 200 {
		t.Fatalf("GET list = %d %s", code, b)
	}
	if !strings.Contains(strings.ToLower(hdr), "transfer-encoding: chunked") {
		t.Errorf("list not chunked:\n%s", hdr)
	}
	var env struct {
		Items []store.Todo `json:"items"`
		Total int          `json:"total"`
	}
	if err := json.Unmarshal([]byte(b), &env); err != nil || env.Total != 1 || len(env.Items) != 1 {
		t.Fatalf("envelope = %s err=%v", b, err)
	}
	if !strings.Contains(hdr, "Vary: Accept") {
		t.Errorf("Vary missing:\n%s", hdr)
	}

	code, _, b = doReq(t, addr, "PUT", fmt.Sprintf("/api/todos/%d", todo.ID), "", `{"done":true}`)
	if code != 200 || !strings.Contains(b, `"done":true`) {
		t.Fatalf("PUT = %d %s", code, b)
	}
	code, _, b = doReq(t, addr, "DELETE", fmt.Sprintf("/api/todos/%d", todo.ID), "", "")
	if code != 200 || !strings.Contains(b, `"deleted":true`) {
		t.Fatalf("DELETE = %d %s", code, b)
	}
	code, _, b = doReq(t, addr, "GET", fmt.Sprintf("/api/todos/%d", todo.ID), "", "")
	if code != 404 || !strings.Contains(b, "TODO not found") {
		t.Fatalf("GET deleted = %d %s", code, b)
	}
}

func TestListPaginationSearchDoneWire(t *testing.T) {
	_, addr := newTestApp(t)
	for _, body := range []string{
		`{"title":"alpha milk","description":"oat"}`,
		`{"title":"beta","done":true}`,
		`{"title":"gamma MILK","description":"x"}`,
	} {
		code, _, b := doReq(t, addr, "POST", "/api/todos", "", body)
		if code != 201 {
			t.Fatalf("seed POST = %d %s", code, b)
		}
	}
	var env struct {
		Items []store.Todo `json:"items"`
		Total int          `json:"total"`
	}
	_, _, b := doReq(t, addr, "GET", "/api/todos?search=milk", "", "")
	_ = json.Unmarshal([]byte(b), &env)
	if env.Total != 2 {
		t.Errorf("search milk total = %d, want 2 (body %s)", env.Total, b)
	}
	_, _, b = doReq(t, addr, "GET", "/api/todos?done=true", "", "")
	_ = json.Unmarshal([]byte(b), &env)
	if env.Total != 1 {
		t.Errorf("done=true total = %d, want 1", env.Total)
	}
	_, _, b = doReq(t, addr, "GET", "/api/todos?page=2&per_page=2", "", "")
	var pg struct {
		Total      int `json:"total"`
		Page       int `json:"page"`
		PerPage    int `json:"per_page"`
		TotalPages int `json:"total_pages"`
	}
	_ = json.Unmarshal([]byte(b), &pg)
	if pg.Total != 3 || pg.Page != 2 || pg.PerPage != 2 || pg.TotalPages != 2 {
		t.Errorf("page meta = %+v (body %s)", pg, b)
	}
}

func TestReorderPersistenceWire(t *testing.T) {
	_, addr := newTestApp(t)
	ids := map[string]int64{}
	for _, title := range []string{"a", "b", "c"} {
		_, _, b := doReq(t, addr, "POST", "/api/todos", "", fmt.Sprintf(`{"title":%q}`, title))
		var todo store.Todo
		_ = json.Unmarshal([]byte(b), &todo)
		ids[title] = todo.ID
	}
	body := fmt.Sprintf(`{"done":true,"ids":[%d,%d]}`, ids["c"], ids["a"])
	code, _, b := doReq(t, addr, "PUT", "/api/todos/reorder", "", body)
	if code != 200 || !strings.Contains(b, `"reordered":true`) {
		t.Fatalf("reorder = %d %s", code, b)
	}
	_, _, b = doReq(t, addr, "GET", "/api/todos", "", "")
	var env struct {
		Items []store.Todo `json:"items"`
	}
	_ = json.Unmarshal([]byte(b), &env)
	if len(env.Items) != 3 || env.Items[0].ID != ids["c"] || env.Items[1].ID != ids["a"] {
		t.Fatalf("order after reorder = %v (body %s)", env.Items, b)
	}
	if !env.Items[0].Done || !env.Items[1].Done || env.Items[2].Done {
		t.Errorf("done flags after cross-section reorder: %+v", env.Items)
	}
	code, _, _ = doReq(t, addr, "PUT", "/api/todos/reorder", "",
		fmt.Sprintf(`{"done":false,"ids":[%d]}`, ids["c"]))
	if code != 200 {
		t.Fatalf("reopen reorder = %d", code)
	}
	_, _, b = doReq(t, addr, "GET", fmt.Sprintf("/api/todos/%d", ids["c"]), "", "")
	var cTodo store.Todo
	_ = json.Unmarshal([]byte(b), &cTodo)
	if cTodo.Done {
		t.Errorf("c still done after reopen: %+v", cTodo)
	}
	code, _, b = doReq(t, addr, "PUT", "/api/todos/reorder", "", `{"done":true}`)
	if code != 400 || !strings.Contains(b, "ids array is required") {
		t.Errorf("reorder no ids = %d %s", code, b)
	}
}

func TestErrorsWire(t *testing.T) {
	_, addr := newTestApp(t)
	cases := []struct {
		method, path, body string
		wantCode           int
		wantSub            string
	}{
		{"POST", "/api/todos", `{not json`, 400, "Invalid JSON body"},
		{"POST", "/api/todos", `{}`, 400, "title is required"},
		{"GET", "/api/todos/9999", "", 404, "TODO not found"},
		{"GET", "/api/todos/abc", "", 404, "TODO not found"},
		{"PUT", "/api/todos/9999", `{"done":true}`, 404, "TODO not found"},
		{"DELETE", "/api/todos/9999", "", 404, "TODO not found"},
		{"GET", "/api/nope", "", 404, "Not Found"},
		{"PATCH", "/api/todos/1", "", 404, "Not Found"},
		// NOTE: GET /api/todos/ (trailing slash) matches GET /api/todos
		// under C strtok_r segment semantics — the old stdlib-mux port
		// returned 404 here; the faithful port returns the list. Not
		// asserted in this table (see core router docs).
	}
	for _, tc := range cases {
		code, _, b := doReq(t, addr, tc.method, tc.path, "", tc.body)
		if code != tc.wantCode || !strings.Contains(b, tc.wantSub) {
			t.Errorf("%s %s = %d %s, want %d containing %q", tc.method, tc.path, code, b, tc.wantCode, tc.wantSub)
		}
	}
}

func TestNegotiationWire(t *testing.T) {
	_, addr := newTestApp(t)
	_, _, b := doReq(t, addr, "POST", "/api/todos", "",
		`{"title":"nego","priority":3,"due_at":1893456000}`)
	var todo store.Todo
	_ = json.Unmarshal([]byte(b), &todo)

	code, hdr, b := doReq(t, addr, "GET", "/api/todos", "application/json", "")
	if code != 200 || !strings.Contains(b, `"nego"`) {
		t.Fatalf("JSON list = %d %s", code, b)
	}
	if !strings.Contains(hdr, "Vary: Accept") {
		t.Errorf("Vary = %s", hdr)
	}

	_, hdr, b = doReq(t, addr, "GET", "/api/todos", "application/json;q=0.4, text/plain;q=0.9", "")
	if !strings.Contains(b, "count: 1") || !strings.Contains(b, "- [#1] nego (done=false, priority=3)") {
		t.Fatalf("plain list = %q", b)
	}
	if !strings.Contains(hdr, "Content-Type: text/plain") {
		t.Errorf("plain list headers:\n%s", hdr)
	}
	if !strings.Contains(hdr, "Vary: Accept") {
		t.Errorf("plain Vary missing:\n%s", hdr)
	}

	_, _, b = doReq(t, addr, "GET", fmt.Sprintf("/api/todos/%d", todo.ID), "text/plain", "")
	if !strings.Contains(b, "title: nego\n") || !strings.Contains(b, "priority: 3\n") || !strings.Contains(b, "due_at: ") {
		t.Fatalf("plain entity = %q", b)
	}
	_, _, b = doReq(t, addr, "GET", "/api/todos/9999", "text/plain", "")
	if b != "error: TODO not found\n" {
		t.Fatalf("plain error = %q", b)
	}
	code, hdr, b = doReq(t, addr, "GET", "/api/todos", "application/xml", "")
	if code != 406 {
		t.Fatalf("406 code = %d", code)
	}
	if b != "406 Not Acceptable: supported types are application/json and text/plain\n" {
		t.Errorf("406 body = %q", b)
	}
	if !strings.Contains(hdr, "Content-Type: text/plain") {
		t.Errorf("406 headers:\n%s", hdr)
	}
	// 406 short-circuits POST too.
	code, _, _ = doReq(t, addr, "POST", "/api/todos", "application/xml", `{"title":"nope"}`)
	if code != 406 {
		t.Fatalf("POST 406 = %d", code)
	}
	_, _, b = doReq(t, addr, "GET", "/api/todos", "", "")
	if strings.Contains(b, "nope") {
		t.Errorf("406 POST created a todo: %s", b)
	}
	// Static unaffected by Accept.
	code, _, b = doReq(t, addr, "GET", "/", "application/xml", "")
	if code != 200 || !strings.Contains(b, "TODO Manager") {
		t.Fatalf("static with xml Accept = %d %s", code, b)
	}
	_, _, b = doReq(t, addr, "POST", "/api/todos", "", `{"title":"nodue"}`)
	var nd store.Todo
	_ = json.Unmarshal([]byte(b), &nd)
	_, _, b = doReq(t, addr, "GET", fmt.Sprintf("/api/todos/%d", nd.ID), "text/plain", "")
	if !strings.Contains(b, "due_at: N/A") {
		t.Errorf("nodue plain = %q", b)
	}
}

func TestStaticAndTraversalWire(t *testing.T) {
	_, addr := newTestApp(t)

	code, hdr, b := doReq(t, addr, "GET", "/", "", "")
	if code != 200 || !strings.Contains(b, "TODO Manager") {
		t.Fatalf("GET / = %d %s", code, b)
	}
	if !strings.Contains(hdr, "text/html") {
		t.Errorf("GET / headers:\n%s", hdr)
	}
	code, hdr, _ = doReq(t, addr, "GET", "/styles.css", "", "")
	if code != 200 || !strings.Contains(hdr, "text/css") {
		t.Errorf("styles.css = %d %s", code, hdr)
	}
	code, _, _ = doReq(t, addr, "GET", "/missing.txt", "", "")
	if code != 404 {
		t.Errorf("missing file = %d, want 404", code)
	}
	for _, p := range []string{"/../src/db.c", "/%2e%2e/src/db.c", "/..%2fsrc/db.c", "/a/../../etc/passwd"} {
		raw := exchange(t, addr, fmt.Sprintf("GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", p))
		if !strings.HasPrefix(raw, "HTTP/1.1 400") || !strings.Contains(raw, "Invalid path") {
			t.Errorf("GET %s = %.200q, want 400 Invalid path", p, raw)
		}
	}
	code, _, _ = doReq(t, addr, "POST", "/styles.css", "", `x`)
	if code != 404 {
		t.Errorf("POST static = %d, want 404", code)
	}
}

func TestChunkedWire(t *testing.T) {
	_, addr := newTestApp(t)
	body := `{"title":"chunked-in","priority":2}`
	half := len(body) / 2
	raw := "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n" +
		"Transfer-Encoding: chunked\r\nTrailer: X-Checksum\r\nConnection: close\r\n\r\n" +
		fmt.Sprintf("%x;foo=bar;baz\r\n%s\r\n", half, body[:half]) +
		fmt.Sprintf("%x\r\n%s\r\n", len(body)-half, body[half:]) +
		"0\r\nX-Checksum: abc123\r\n\r\n"
	resp := exchange(t, addr, raw)
	if !strings.HasPrefix(resp, "HTTP/1.1 201 Created") || !strings.Contains(resp, "chunked-in") {
		t.Fatalf("chunked POST (ext+trailer) = %.300q", resp)
	}
	// Oversized chunked -> 400 Payload too large (parser -2 path).
	// The server rejects as soon as the chunk-size line declares
	// >4MiB total, WITHOUT reading the payload; a following close()
	// with unread bytes may RST on some stacks (macOS) and truncate
	// the body tail. Assert the status line exactly, and the body
	// whenever it arrives (full on Linux, headers-only on macOS).
	big := strings.Repeat("a", 4*1024*1024+16)
	rawBig := "POST /api/todos HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n" +
		"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n" +
		fmt.Sprintf("%x\r\n%s\r\n0\r\n\r\n", len(big), big)
	resp = exchange(t, addr, rawBig)
	if !strings.HasPrefix(resp, "HTTP/1.1 400 Bad Request\r\n") {
		t.Fatalf("oversized chunked status = %.300q", resp)
	}
	if strings.Contains(resp, `{"error":`) && !strings.Contains(resp, "Payload too large") {
		t.Fatalf("oversized chunked body = %.300q", resp)
	}
}

func TestJSONToPlainShapes(t *testing.T) {
	cases := []struct{ in, want string }{
		{`{"error":"TODO not found"}`, "error: TODO not found\n"},
		{`{"items":[{"id":2,"done":true,"title":"b","priority":1}],"total":7,"page":1,"per_page":0,"total_pages":1}`,
			"count: 7\n- [#2] b (done=true, priority=1)\n"},
		{`[{"id":1,"done":false,"title":"a","priority":2}]`,
			"count: 1\n- [#1] a (done=false, priority=2)\n"},
		{`{"id":1,"done":false,"title":"t","description":"d","priority":2,"due_at":0,"last_modified_timestamp":99}`,
			"id: 1\ndone: false\ntitle: t\ndescription: d\ndue_at: N/A\npriority: 2\nlast_modified_timestamp: 99\n"},
		{`{"deleted":true}`, `{"deleted":true}`},
		{`not json`, `not json`},
	}
	// Fix the entity expectation to the exact C field order.
	cases[3].want = "id: 1\ndone: false\ntitle: t\ndescription: d\npriority: 2\ndue_at: N/A\nlast_modified_timestamp: 99\n"
	for _, tc := range cases {
		if got := server.JSONToPlain([]byte(tc.in)); got != tc.want {
			t.Errorf("JSONToPlain(%s) = %q, want %q", tc.in, got, tc.want)
		}
	}
}

func TestGracefulShutdownWire(t *testing.T) {
	_, addr := newTestApp(t)
	code, _, _ := doReq(t, addr, "GET", "/api/todos", "", "")
	if code != 200 {
		t.Fatalf("pre-shutdown status = %d", code)
	}
	// newTestApp's cleanup Stop proves Run returns; here just confirm
	// the listener still answered (stop timing covered in core tests).
	_ = addr
}
