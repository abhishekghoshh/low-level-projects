package core

import (
	"os"
	"strings"
)

// This file is static file serving: the Go translation of C
// http_serve_static_file (src/core/http.c).

// Static result codes, mirroring C's int returns.
const (
	// StaticSent: response (file or 400) already written (C 0).
	StaticSent = 0
	// StaticNotFound: missing path or directory — dispatcher falls
	// through to 404 JSON (C 1).
	StaticNotFound = 1
	// StaticError: I/O error reading the file (C -1).
	StaticError = -1
)

// ServeStaticFile serves a file from root for urlPath (C
// http_serve_static_file).
//
//   - "/" maps to "/index.html".
//   - Any ".." substring in the mapped path -> 400
//     {"error":"Invalid path"} sent with Connection: close, and
//     StaticSent returned (C sends the 400 itself and returns the
//     send result 0). This is the ONLY traversal guard; it runs on the
//     already-URL-decoded path, so %-escaped forms (%2e%2e) are caught
//     after decoding, exactly as in C. The Go router adds no second
//     guard — behavior stays byte-identical to C by design.
//   - Missing file or directory -> StaticNotFound (nothing sent).
//   - Otherwise the file is read fully, Content-Type guessed from its
//     extension, and sent with the caller's keepAlive (C semantics:
//     req.keep_alive at dispatch time).
func ServeStaticFile(fd int, root, urlPath string, keepAlive bool) int {
	rel := urlPath
	if rel == "/" {
		rel = "/index.html"
	}
	if strings.Contains(rel, "..") {
		res := NewResponse()
		res.SetJSON(400, `{"error":"Invalid path"}`)
		if err := SendResponse(fd, res, false); err != nil {
			return StaticError
		}
		return StaticSent
	}

	// C builds full_path = root + rel into a fixed buffer; Go joins
	// with a single '/'. rel starts with '/' (request paths do), so
	// root+"/..." concatenation matches C's snprintf exactly when
	// root has no trailing slash (our roots never do; a trailing
	// slash would just double it, harmlessly).
	full := root + rel

	info, err := os.Stat(full)
	if err != nil || info.IsDir() {
		return StaticNotFound
	}
	data, err := os.ReadFile(full)
	if err != nil {
		return StaticError
	}

	res := NewResponse()
	res.SetBody(GuessMimeType(full), data)
	if err := SendResponse(fd, res, keepAlive); err != nil {
		return StaticError
	}
	return StaticSent
}
