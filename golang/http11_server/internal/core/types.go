// Package core is the from-scratch HTTP/1.1 wire+routing framework.
//
// It is the Go equivalent of the C server's src/core/ (http.c + rest.c):
// raw POSIX sockets via golang.org/x/sys/unix syscalls, a hand-written
// request parser, response framing (Content-Length and chunked), static
// file serving, a poll-based accept loop with graceful drain, and a
// small REST router with a Chain-of-Responsibility interceptor chain.
// No standard-library HTTP or TCP helpers are used anywhere: the point
// of this project is seeing exactly which syscalls a server is made of.
//
// File map (mirrors the C modules):
//
//	types.go    — shared types + limits (C include/http.h, include/rest.h)
//	socket.go   — raw fd helpers (the socket calls inside C http.c)
//	parse.go    — request parsing (C http_parse_request)
//	response.go — response building/framing (C http_response_*, http_send_*)
//	static.go   — static files (C http_serve_static_file)
//	server.go   — listener/accept loop/graceful stop (C http_server_*)
//	router.go   — routes + interceptors + Accept negotiation (C rest.c)
package core

import "strings"

// Protocol limits, identical to the C constants in include/http.h:
//
//	HTTP_MAX_HEADERS     64
//	HTTP_MAX_QUERY_PARAMS 32
//	HTTP_MAX_METHOD_LEN  16
//	HTTP_MAX_PATH_LEN    1024
//	HTTP_MAX_BODY_SIZE   (4 * 1024 * 1024)
//	HTTP_SHUTDOWN_DRAIN_SECONDS 5 (server.go)
const (
	// MaxHeaders caps stored request/response headers (C HTTP_MAX_HEADERS).
	MaxHeaders = 64
	// MaxQueryParams caps stored query-string pairs (C HTTP_MAX_QUERY_PARAMS).
	MaxQueryParams = 32
	// MaxMethodLen is the method buffer size incl. NUL in C; Go strings
	// keep at most MaxMethodLen-1 bytes of method (C snprintf truncation).
	MaxMethodLen = 16
	// MaxPathLen is the path/target buffer size incl. NUL in C; Go keeps
	// at most MaxPathLen-1 bytes (C snprintf truncation).
	MaxPathLen = 1024
	// MaxBodySize caps request bodies (C HTTP_MAX_BODY_SIZE); larger
	// Content-Length/chunked bodies are rejected as oversized (-2 in C).
	MaxBodySize = 4 * 1024 * 1024
)

// KV is one owned key/value pair (C http_kv_t): a header or a query pair.
type KV struct {
	Key   string
	Value string
}

// Request is a fully parsed HTTP request (C http_request_t).
//
// RawTarget keeps the undecoded target exactly as sent; Path is the
// URL-decoded, query-stripped path used for routing. Headers/Query are
// capped at MaxHeaders/MaxQueryParams entries (extra lines are consumed
// but dropped, exactly as C caps storage while still reading the line).
type Request struct {
	Method    string // e.g. "GET", "POST" (truncated to 15 bytes, as C)
	RawTarget string // request target exactly as sent (truncated to 1023)
	Path      string // decoded path, no query string (truncated to 1023)
	Version   string // e.g. "HTTP/1.1" (truncated to 15 bytes, as C)

	Headers     []KV // parsed headers, at most MaxHeaders
	Query       []KV // parsed query pairs, at most MaxQueryParams
	Body        []byte
	KeepAlive   bool   // connection reusable after this request
	ClientIP    string // peer IPv4 string ("127.0.0.1"), "" if unknown
	HasBodyRead bool   // internal: Body was materialized by the parser
}

// NewRequest returns a zero request with keep-alive defaulting to true
// (C http_request_init: HTTP/1.1 semantics until proven HTTP/1.0).
func NewRequest() *Request {
	return &Request{KeepAlive: true}
}

// HeaderValue looks up a header by name (case-insensitive, first match
// wins — C http_request_header). Second result is false when absent.
func (r *Request) HeaderValue(name string) (string, bool) {
	for _, h := range r.Headers {
		if strings.EqualFold(h.Key, name) {
			return h.Value, true
		}
	}
	return "", false
}

// Header returns the first header value for name, or "" when absent
// (convenience over HeaderValue for the common "value or empty" case;
// an explicitly empty header value is indistinguishable, as in C
// callers that only check for NULL vs a specific string).
func (r *Request) Header(name string) string {
	v, _ := r.HeaderValue(name)
	return v
}

// QueryValue looks up a query parameter by name (case-sensitive —
// C http_request_query). Second result is false when absent.
func (r *Request) QueryValue(key string) (string, bool) {
	for _, q := range r.Query {
		if q.Key == key {
			return q.Value, true
		}
	}
	return "", false
}

// QueryParam returns the first query value for key, or "" when absent
// (convenience over QueryValue). Named distinctly from the Query
// field — Go forbids a field and method sharing a name.
func (r *Request) QueryParam(key string) string {
	v, _ := r.QueryValue(key)
	return v
}

// Response is an HTTP response under construction (C http_response_t).
//
// Chunked switches SendResponse from Content-Length framing to chunked
// framing. Sent is the Go equivalent of the C dispatcher's
// status_code==0 sentinel: static serving sends the response itself
// during dispatch, so the server loop must not send a second time.
type Response struct {
	StatusCode int
	StatusText string
	Headers    []KV
	Body       []byte
	Chunked    bool // Transfer-Encoding: chunked instead of Content-Length
	Sent       bool // already written to the socket (static-file path)
}

// HeaderValue looks up a response header by name (case-insensitive,
// first match wins — headers are stored replaced-on-set, so at most one
// entry matches in practice).
func (r *Response) HeaderValue(name string) (string, bool) {
	for _, h := range r.Headers {
		if strings.EqualFold(h.Key, name) {
			return h.Value, true
		}
	}
	return "", false
}

// Header returns the first response header value for name, or "".
func (r *Response) Header(name string) string {
	v, _ := r.HeaderValue(name)
	return v
}
