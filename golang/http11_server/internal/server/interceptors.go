// Package server provides the interceptor chain (logger, cache,
// content-negotiation, common-headers) and the JSON→plain transcoder
// it needs.
//
// It is the Go equivalent of the C business segment's interceptors.c
// rewritten onto core types: interceptors are core.Interceptor links
// (Before/After pairs). Registration of interceptors and routes
// happens in cmd/server/main.go, exactly as C src/main.c registers
// them — this package only supplies the links. No stdlib HTTP types
// appear here — the "middleware" works on *core.Context/*core.Response
// exactly like C's rest_context_t/http_response_t.
//
// The cache link (cache.go) is stateful — it owns the process-wide
// LRU + SWR pool and needs the store for Last-Modified snapshots and
// refresh rebuilds — so it is a *CacheInterceptor value rather than
// free functions. Interceptors() is kept for the stateless links;
// main.go registers the cache link explicitly between logger and
// negotiation, exactly as C main.c does.
package server

import (
	"bytes"
	"encoding/json"
	"fmt"
	"log"
	"strings"
	"time"

	"http11_server/internal/core"
	"http11_server/internal/store"
)

// --- Request logger (C log_before/log_after) ---

// LogBefore stamps the request start time into ctx.Attrs[0] (C
// log_before stored a timeval* in attrs[0]). Always continues.
func LogBefore(ctx *core.Context, res *core.Response) bool {
	ctx.Attrs[0] = time.Now()
	return true
}

// LogAfter logs "[ip] METHOD path -> status (µs)" (C log_after,
// identical format). Runs last (registered first), so it observes the
// final status — including 406 short-circuits. For statically-served
// responses the C logger printed status 0 (its status_code==0 sentinel
// leaked into the log); here res.Sent responses keep StatusCode 200
// from NewResponse, so the log prints 200 — a documented cosmetic
// deviation from C (wire behavior unaffected).
func LogAfter(ctx *core.Context, res *core.Response) {
	var elapsedUs int64
	if start, ok := ctx.Attrs[0].(time.Time); ok {
		elapsedUs = time.Since(start).Microseconds()
	}
	log.Printf("[%s] %s %s -> %d (%d us)",
		ctx.Request.ClientIP, ctx.Request.Method, ctx.Request.Path,
		res.StatusCode, elapsedUs)
}

// --- Content negotiation (C content_negotiation_before/after) ---

// ContentNegotiationBefore negotiates Accept for /api/ routes only
// (C content_negotiation_before): unsupported types short-circuit with
// 406 (returns false — handler never runs, logger still logs);
// otherwise sets Vary: Accept and records ctx.AcceptMedia. Non-/api/
// requests default to JSON and always proceed.
func ContentNegotiationBefore(ctx *core.Context, res *core.Response) bool {
	if !strings.HasPrefix(ctx.Request.Path, "/api/") {
		ctx.AcceptMedia = core.MediaJSON
		return true
	}
	media := core.NegotiateAccept(ctx.Request.Header("Accept"))
	ctx.AcceptMedia = media
	if media == core.MediaUnsupported {
		res.SetStatus(406, "Not Acceptable")
		res.SetBodyString("text/plain; charset=utf-8",
			"406 Not Acceptable: supported types are application/json and text/plain\n")
		return false
	}
	res.SetHeader("Vary", "Accept")
	return true
}

// ContentNegotiationAfter transcodes JSON to plain text when
// text/plain was negotiated for an /api/ request (C
// content_negotiation_after). Statically-sent responses (res.Sent)
// and JSON-negotiated responses are untouched; note the C check
// `status_code == 0` maps to res.Sent here.
func ContentNegotiationAfter(ctx *core.Context, res *core.Response) {
	if !strings.HasPrefix(ctx.Request.Path, "/api/") {
		return
	}
	if res.Sent || ctx.AcceptMedia != core.MediaTextPlain {
		return
	}
	body := string(res.Body)
	if body == "" {
		body = "{}"
	}
	res.SetBody(core.MediaTextPlain.MIME(), []byte(JSONToPlain([]byte(body))))
}

// --- Common headers (C headers_before) ---

// HeadersBefore sets X-Framework: FromScratchC-REST/1.0 (C
// headers_before, byte-identical value). Always continues.
func HeadersBefore(ctx *core.Context, res *core.Response) bool {
	res.SetHeader("X-Framework", "FromScratchC-REST/1.0")
	return true
}

// Interceptors returns the stateless links in C registration order
// (logger -> cache -> negotiation -> headers, with the cache link
// — supplied separately because it carries the LRU/store state —
// omitted; see CacheLink). main.go registers the full chain in C
// order; tests that don't exercise caching may use this as before.
func Interceptors() []core.Interceptor {
	return []core.Interceptor{
		{Name: "request-logger", Before: LogBefore, After: LogAfter},
		{Name: "content-negotiation", Before: ContentNegotiationBefore, After: ContentNegotiationAfter},
		{Name: "common-headers", Before: HeadersBefore},
	}
}

// CacheLink returns ci's interceptor link ("cache", C's registration
// name) for wiring between the logger and content-negotiation
// links — the position whose reverse-order After runs after
// negotiation transcoding (so ETag/LRU always see the final body).
func (ci *CacheInterceptor) CacheLink() core.Interceptor {
	return core.Interceptor{Name: "cache", Before: ci.CacheBefore, After: ci.CacheAfter}
}

// DefaultCacheInterceptor is the process-wide cache instance (C's
// file-static g_lru + cache_lru() lazy-init safety net). main.go
// rebinds it to the production store via BindStore before serving;
// tests construct their own instances. The default has a nil store
// (Last-Modified snapshots and SWR refresh are then inert — the
// interceptor still serves policy/validators from responses).
var DefaultCacheInterceptor = NewCacheInterceptor(nil, nil)

// BindStore attaches st (the production SQLite store) to the
// process-wide cache instance so list Last-Modified snapshots and
// SWR rebuilds read it (C's db.c globals made the store ambient).
func (ci *CacheInterceptor) BindStore(st *store.Store) { ci.Store = st }

// --- Plain-text transcoding (C json_to_plain_text) ---

type plainError struct {
	Error string `json:"error"`
}

type plainTodoLight struct {
	ID       int64  `json:"id"`
	Done     bool   `json:"done"`
	Title    string `json:"title"`
	Priority int    `json:"priority"`
}

type plainEnvelope struct {
	Items []plainTodoLight `json:"items"`
	Total *int             `json:"total"`
}

type plainTodoFull struct {
	ID                    int64  `json:"id"`
	Done                  bool   `json:"done"`
	Title                 string `json:"title"`
	Description           string `json:"description"`
	Priority              int    `json:"priority"`
	DueAt                 int64  `json:"due_at"`
	LastModifiedTimestamp int64  `json:"last_modified_timestamp"`
}

// jsonUnmarshal is a lenient encoding/json.Unmarshal: empty input
// errors (so JSONToPlain falls through to verbatim), matching the old
// middleware helper this code replaces.
func jsonUnmarshal(b []byte, v any) error {
	if len(bytes.TrimSpace(b)) == 0 {
		return fmt.Errorf("empty")
	}
	return json.Unmarshal(b, v)
}

// JSONToPlain transcodes a JSON response body to plain text following
// the C interceptor's formats byte-for-byte (error objects, list
// envelopes, bare arrays, entities; anything else verbatim).
func JSONToPlain(jsonBody []byte) string {
	var e plainError
	if err := jsonUnmarshal(jsonBody, &e); err == nil && e.Error != "" {
		return fmt.Sprintf("error: %s\n", e.Error)
	}
	var env plainEnvelope
	if err := jsonUnmarshal(jsonBody, &env); err == nil && env.Items != nil {
		total := len(env.Items)
		if env.Total != nil {
			total = *env.Total
		}
		var b strings.Builder
		fmt.Fprintf(&b, "count: %d\n", total)
		for _, it := range env.Items {
			fmt.Fprintf(&b, "- [#%d] %s (done=%s, priority=%d)\n",
				it.ID, it.Title, boolWord(it.Done), it.Priority)
		}
		return b.String()
	}
	var arr []plainTodoLight
	if err := jsonUnmarshal(jsonBody, &arr); err == nil && arr != nil {
		var b strings.Builder
		fmt.Fprintf(&b, "count: %d\n", len(arr))
		for _, it := range arr {
			fmt.Fprintf(&b, "- [#%d] %s (done=%s, priority=%d)\n",
				it.ID, it.Title, boolWord(it.Done), it.Priority)
		}
		return b.String()
	}
	var t plainTodoFull
	if err := jsonUnmarshal(jsonBody, &t); err == nil && t.Title != "" {
		due := "N/A"
		if t.DueAt > 0 {
			due = time.Unix(t.DueAt, 0).Format("2006-01-02 15:04")
		}
		return fmt.Sprintf("id: %d\ndone: %s\ntitle: %s\ndescription: %s\npriority: %d\ndue_at: %s\nlast_modified_timestamp: %d\n",
			t.ID, boolWord(t.Done), t.Title, t.Description, t.Priority, due, t.LastModifiedTimestamp)
	}
	return string(jsonBody)
}

// boolWord renders a bool as C's "true"/"false".
func boolWord(b bool) string {
	if b {
		return "true"
	}
	return "false"
}
