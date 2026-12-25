package core

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// --- Negotiation table (C rest_negotiate_accept; ported from the old
// internal/negotiate tests, now testing core.NegotiateAccept) ---

func TestNegotiateAccept(t *testing.T) {
	cases := []struct {
		accept string
		want   MediaType
	}{
		{"", MediaJSON},
		{"   ", MediaJSON},
		{"garbage", MediaJSON},
		{"not-a-media-range", MediaJSON},
		{",,,", MediaJSON},
		{";", MediaJSON},
		{"application/json", MediaJSON},
		{"text/plain", MediaTextPlain},
		{"application/xml", MediaUnsupported},
		{"image/png", MediaUnsupported},
		{"application/json; charset=utf-8", MediaJSON},
		{"*/*", MediaJSON},
		{"application/*", MediaJSON},
		{"text/*", MediaTextPlain},
		{"*/*;q=0.5", MediaJSON},
		{"text/*;q=0.9, application/json;q=0.1", MediaTextPlain},
		{"application/json;q=0.4, text/plain;q=0.9", MediaTextPlain},
		{"application/json;q=0.9, text/plain;q=0.4", MediaJSON},
		{"text/plain;q=0.4, application/json;q=0.9", MediaJSON},
		{"application/json;q=0", MediaUnsupported},
		{"text/plain;q=0", MediaUnsupported},
		{"application/json;q=0, text/plain;q=0.5", MediaTextPlain},
		{"application/json;q=-1, text/plain;q=0.5", MediaTextPlain},
		{"application/json;q=0, text/plain;q=0", MediaUnsupported},
		{"*/*, text/plain", MediaTextPlain},
		{"text/plain, */*", MediaTextPlain},
		{"application/*, text/plain", MediaTextPlain},
		{"text/*, application/json", MediaJSON},
		{"*/*, application/*", MediaJSON},
		{"text/plain, application/json", MediaTextPlain},
		{"application/json, text/plain", MediaJSON},
		{"text/*, application/*", MediaTextPlain},
		{"application/*, text/*", MediaJSON},
		{"application/xml;q=0.9, application/json;q=0.4", MediaUnsupported},
		{"application/xml;q=0.4, application/json;q=0.9", MediaJSON},
		{"TEXT/PLAIN", MediaTextPlain},
		{"Text/Plain;Q=0.8, Application/JSON;q=0.2", MediaTextPlain},
		{"  text/plain  ;  q=0.9  ,  application/json;q=0.1 ", MediaTextPlain},
		{"text/plain; foo=bar; q=0.9, application/json;q=0.1", MediaTextPlain},
		{"text/plain;level=1", MediaTextPlain},
		{"text/plain;q=abc, application/json;q=0.5", MediaTextPlain},
		{"text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8", MediaUnsupported},
	}
	for _, tc := range cases {
		if got := NegotiateAccept(tc.accept); got != tc.want {
			t.Errorf("NegotiateAccept(%q) = %v, want %v", tc.accept, got, tc.want)
		}
	}
}

func TestMediaMIME(t *testing.T) {
	if got := MediaJSON.MIME(); got != "application/json; charset=utf-8" {
		t.Errorf("JSON.MIME() = %q", got)
	}
	if got := MediaTextPlain.MIME(); got != "text/plain; charset=utf-8" {
		t.Errorf("TextPlain.MIME() = %q", got)
	}
	if got := MediaUnsupported.MIME(); got != "application/json; charset=utf-8" {
		t.Errorf("Unsupported.MIME() = %q (want JSON default, as in C)", got)
	}
	if got := MediaType(99).MIME(); got != "application/json; charset=utf-8" {
		t.Errorf("MediaType(99).MIME() = %q (want JSON default)", got)
	}
}

// --- Routing / matching ---

func TestMatchRoute(t *testing.T) {
	if _, ok := matchRoute("/api/todos", "/api/todos"); !ok {
		t.Error("exact match failed")
	}
	if _, ok := matchRoute("/api/todos/:id", "/api/todos"); ok {
		t.Error("segment-count mismatch must not match")
	}
	params, ok := matchRoute("/api/todos/:id", "/api/todos/42")
	if !ok || len(params) != 1 || params[0].Name != "id" || params[0].Value != "42" {
		t.Errorf("param capture = %v ok=%v", params, ok)
	}
	if _, ok := matchRoute("/api/todos", "/api/users"); ok {
		t.Error("literal mismatch must not match")
	}
	// strtok_r semantics: trailing slash collapses (faithful to C).
	if _, ok := matchRoute("/api/todos", "/api/todos/"); !ok {
		t.Error("trailing-slash form should match (strtok_r parity)")
	}
	// :param bound: >16 captures keep only the first 16 (C cap).
	var pat, path strings.Builder
	for i := 0; i < 20; i++ {
		pat.WriteString("/:p")
		path.WriteString("/seg")
	}
	params, ok = matchRoute(pat.String(), path.String())
	if !ok || len(params) != MaxPathParams {
		t.Errorf("param cap: ok=%v n=%d want %d", ok, len(params), MaxPathParams)
	}
}

func TestRouterRegistrationOrderAndParams(t *testing.T) {
	app, err := NewApp(0)
	if err != nil {
		t.Fatal(err)
	}
	defer app.Stop()
	var hit string
	app.AddRoute("PUT", "/api/todos/reorder", func(ctx *Context, res *Response) {
		hit = "reorder"
		res.SetJSON(200, `{"reordered":true}`)
	})
	app.AddRoute("PUT", "/api/todos/:id", func(ctx *Context, res *Response) {
		id, _ := ctx.PathParam("id")
		hit = "id:" + id
		res.SetJSON(200, `{}`)
	})
	app.AddRoute("GET", "/api/todos/:id", func(ctx *Context, res *Response) {
		id, _ := ctx.PathParam("id")
		hit = "get:" + id
	})

	req := NewRequest()
	req.Method, req.Path = "PUT", "/api/todos/reorder"
	res := NewResponse()
	app.Dispatch(req, res)
	if hit != "reorder" {
		t.Errorf("reorder hit = %q, want registration-order win", hit)
	}
	req2 := NewRequest()
	req2.Method, req2.Path = "PUT", "/api/todos/7"
	app.Dispatch(req2, NewResponse())
	if hit != "id:7" {
		t.Errorf("id hit = %q", hit)
	}
	// Unmatched -> 404 JSON.
	req3 := NewRequest()
	req3.Method, req3.Path = "GET", "/nope"
	res3 := NewResponse()
	app.Dispatch(req3, res3)
	if res3.StatusCode != 404 || string(res3.Body) != `{"error":"Not Found"}` {
		t.Errorf("404 = %d %s", res3.StatusCode, res3.Body)
	}
}

func TestInterceptorOrderAndShortCircuit(t *testing.T) {
	app, err := NewApp(0)
	if err != nil {
		t.Fatal(err)
	}
	defer app.Stop()
	var order []string
	mk := func(name string, veto bool) Interceptor {
		return Interceptor{
			Name: name,
			Before: func(ctx *Context, res *Response) bool {
				order = append(order, "before-"+name)
				return !veto
			},
			After: func(ctx *Context, res *Response) {
				order = append(order, "after-"+name)
			},
		}
	}
	app.AddInterceptor(mk("a", false))
	app.AddInterceptor(mk("b", false))
	app.AddInterceptor(mk("c", false))
	handled := false
	app.AddRoute("GET", "/x", func(ctx *Context, res *Response) { handled = true })
	req := NewRequest()
	req.Method, req.Path = "GET", "/x"
	app.Dispatch(req, NewResponse())
	want := "before-a,before-b,before-c,after-c,after-b,after-a"
	if strings.Join(order, ",") != want || !handled {
		t.Errorf("order = %v handled=%v want %s", order, handled, want)
	}

	// Short-circuit: b vetoes -> handler skipped, afters of executed
	// links (a,b) still run in reverse; c never runs.
	order = nil
	handled = false
	app2, err := NewApp(0)
	if err != nil {
		t.Fatal(err)
	}
	defer app2.Stop()
	app2.AddInterceptor(mk("a", false))
	app2.AddInterceptor(mk("b", true))
	app2.AddInterceptor(mk("c", false))
	app2.AddRoute("GET", "/x", func(ctx *Context, res *Response) { handled = true })
	app2.Dispatch(req, NewResponse())
	want = "before-a,before-b,after-b,after-a"
	if strings.Join(order, ",") != want || handled {
		t.Errorf("veto order = %v handled=%v want %s", order, handled, want)
	}
}

// --- Response framing (socketpair) ---

func TestSendResponseFraming(t *testing.T) {
	// Content-Length path.
	fd := socketPairForParse(t, "") // read end; write via separate fd below
	_ = fd
	fds := pair(t)
	defer closeFD(t, fds[0])
	writeFD := fds[1]
	res := NewResponse()
	res.SetJSON(201, `{"ok":true}`)
	res.SetHeader("X-Test", "yes")
	res.SetHeader("Content-Length", "999") // must be skipped by SendHeaders
	if err := SendResponse(writeFD, res, true); err != nil {
		t.Fatal(err)
	}
	got := readAvailable(t, fds[0])
	if !strings.HasPrefix(got, "HTTP/1.1 201 Created\r\n") {
		t.Errorf("status line = %q", got)
	}
	if !strings.Contains(got, "Content-Length: 11\r\n") {
		t.Errorf("CL header wrong (user CL must be skipped):\n%s", got)
	}
	if strings.Contains(got, "Content-Length: 999") {
		t.Errorf("user Content-Length leaked:\n%s", got)
	}
	if !strings.Contains(got, "Connection: keep-alive\r\n") || !strings.Contains(got, "X-Test: yes\r\n") {
		t.Errorf("headers missing:\n%s", got)
	}
	if !strings.HasSuffix(got, "\r\n\r\n{\"ok\":true}") {
		t.Errorf("body framing = %q", got)
	}
	if res.Header("content-length") != "999" {
		// HeaderValue is case-insensitive first-match; the stored user
		// header still exists in the table (skipped only at send time).
		t.Errorf("stored header lookup = %q", res.Header("content-length"))
	}
}

func TestSendResponseChunked1024Frames(t *testing.T) {
	fds := pair(t)
	defer closeFD(t, fds[0])
	res := NewResponse()
	res.Chunked = true
	big := strings.Repeat("x", 2500)
	res.SetJSON(200, big) // body = big (SetJSON copies verbatim)
	// NOTE: SetJSON(200) text is OK; body length 2500 -> frames 1024+1024+452.
	if err := SendResponse(fds[1], res, false); err != nil {
		t.Fatal(err)
	}
	got := readAvailable(t, fds[0])
	if !strings.Contains(got, "Transfer-Encoding: chunked\r\n") {
		t.Errorf("missing TE chunked:\n%.200s", got)
	}
	if strings.Contains(got, "Content-Length:") {
		t.Errorf("chunked must not carry Content-Length:\n%.200s", got)
	}
	for _, frame := range []string{"400\r\n", "1c4\r\n", "0\r\n\r\n"} { // 1024=0x400, 452=0x1c4
		if !strings.Contains(got, frame) {
			t.Errorf("missing frame %q in chunked output", frame)
		}
	}
}

// TestStaticServe covers ServeStaticFile directly (socketpair output).
func TestServeStaticFile(t *testing.T) {
	root := t.TempDir()
	if err := os.WriteFile(filepath.Join(root, "index.html"), []byte("<h1>hi</h1>"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "style.css"), []byte("x{}"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(root, "subdir"), 0o755); err != nil {
		t.Fatal(err)
	}

	// "/" -> index.html
	fds := pair(t)
	if rc := ServeStaticFile(fds[1], root, "/", true); rc != StaticSent {
		t.Errorf("root rc = %d", rc)
	}
	got := readAvailable(t, fds[0])
	if !strings.Contains(got, "text/html") || !strings.Contains(got, "<h1>hi</h1>") {
		t.Errorf("/ response = %.300s", got)
	}
	closeFD(t, fds[0])
	closeFD(t, fds[1])

	// Missing + directory -> NotFound sentinel (nothing written).
	fds2 := pair(t)
	if rc := ServeStaticFile(fds2[1], root, "/missing.txt", true); rc != StaticNotFound {
		t.Errorf("missing rc = %d, want sentinel", rc)
	}
	if rc := ServeStaticFile(fds2[1], root, "/subdir", true); rc != StaticNotFound {
		t.Errorf("dir rc = %d, want sentinel", rc)
	}
	closeFD(t, fds2[0])
	closeFD(t, fds2[1])

	// ".." -> 400 Invalid path, Connection: close.
	fds3 := pair(t)
	if rc := ServeStaticFile(fds3[1], root, "/../secret", true); rc != StaticSent {
		t.Errorf("traversal rc = %d", rc)
	}
	got = readAvailable(t, fds3[0])
	if !strings.Contains(got, "400 Bad Request") || !strings.Contains(got, `{"error":"Invalid path"}`) {
		t.Errorf("traversal response = %.300s", got)
	}
	if !strings.Contains(got, "Connection: close") {
		t.Errorf("traversal must close: %.200s", got)
	}
	closeFD(t, fds3[0])
	closeFD(t, fds3[1])
}

func TestGuessMimeType(t *testing.T) {
	cases := map[string]string{
		"/a.html": "text/html; charset=utf-8",
		"/a.HTML": "text/html; charset=utf-8",
		"/a.css":  "text/css; charset=utf-8",
		"/a.js":   "application/javascript; charset=utf-8",
		"/a.json": "application/json; charset=utf-8",
		"/a.png":  "image/png",
		"/a.jpg":  "image/jpeg",
		"/a.jpeg": "image/jpeg",
		"/a.gif":  "image/gif",
		"/a.svg":  "image/svg+xml",
		"/a.ico":  "image/x-icon",
		"/a.bin":  "application/octet-stream",
		"/noext":  "application/octet-stream",
	}
	for in, want := range cases {
		if got := GuessMimeType(in); got != want {
			t.Errorf("GuessMimeType(%q) = %q want %q", in, got, want)
		}
	}
}

func TestSetJSONStatusTextMap(t *testing.T) {
	cases := []struct {
		code int
		text string
	}{
		{200, "OK"}, {201, "Created"}, {204, "No Content"},
		{400, "Bad Request"}, {404, "Not Found"}, {500, "Internal Server Error"},
		{418, "OK"}, // unknown -> OK (C)
		{406, "OK"},
	}
	for _, tc := range cases {
		res := NewResponse()
		res.SetJSON(tc.code, "")
		if res.StatusText != tc.text {
			t.Errorf("SetJSON(%d) text = %q want %q", tc.code, res.StatusText, tc.text)
		}
		if string(res.Body) != "{}" {
			t.Errorf("empty JSON body = %q want {}", res.Body)
		}
		if ct := res.Header("Content-Type"); ct != "application/json; charset=utf-8" {
			t.Errorf("CT = %q", ct)
		}
	}
}
