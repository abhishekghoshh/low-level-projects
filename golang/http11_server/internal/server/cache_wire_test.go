package server_test

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"http11_server/internal/core"
	"http11_server/internal/server"
	"http11_server/internal/store"
	"http11_server/internal/todos"
)

// Raw-wire integration tests for the cache stack (C test_integration.c
// cache sections + the shell suite's Test 5): route-aware
// Cache-Control/Last-Modified/ETag emission, 304 preservation and
// variant isolation, request-CC suppression, only-if-cached HIT/MISS
// + mutation invalidation, SWR STALE-REVALIDATING -> refreshed HIT,
// and the TodoCacheRefresh byte-identical rebuild. Raw unix sockets
// only (no stdlib HTTP helpers).

func seedViaWire(t *testing.T, addr, title string) store.Todo {
	t.Helper()
	code, _, b := doReq(t, addr, "POST", "/api/todos", "", fmt.Sprintf(`{"title":%q,"priority":2}`, title))
	if code != 201 {
		t.Fatalf("seed POST = %d %s", code, b)
	}
	var todo store.Todo
	if err := json.Unmarshal([]byte(b), &todo); err != nil {
		t.Fatalf("seed decode: %v (%s)", err, b)
	}
	return todo
}

func TestWireCacheHeadersAndValidators(t *testing.T) {
	_, addr := newTestApp(t)
	todo := seedViaWire(t, addr, "cache-check")

	// List: CC + LM + weak ETag + X-Cache MISS.
	code, hdr, _ := doReq(t, addr, "GET", "/api/todos", "", "")
	if code != 200 {
		t.Fatalf("list = %d", code)
	}
	if cc := hdrValue(hdr, "Cache-Control"); cc != "public, max-age=0, must-revalidate, stale-while-revalidate=30" {
		t.Errorf("list CC = %q", cc)
	}
	lm := hdrValue(hdr, "Last-Modified")
	if !strings.HasSuffix(lm, " GMT") {
		t.Errorf("list LM = %q want IMF-fixdate", lm)
	}
	etag := hdrValue(hdr, "ETag")
	if !strings.HasPrefix(etag, `W/"`) || len(etag) != 20 {
		t.Errorf("list ETag = %q want W/\"<16 hex>\"", etag)
	}
	if hdrValue(hdr, "X-Cache") != "MISS" {
		t.Errorf("origin list X-Cache = %q want MISS", hdrValue(hdr, "X-Cache"))
	}

	// Single: private,max-age=5 + body LM.
	_, hdr, _ = doReq(t, addr, "GET", fmt.Sprintf("/api/todos/%d", todo.ID), "", "")
	if cc := hdrValue(hdr, "Cache-Control"); cc != "private, max-age=5, must-revalidate, stale-while-revalidate=15" {
		t.Errorf("single CC = %q", cc)
	}
	if lm1 := hdrValue(hdr, "Last-Modified"); !strings.HasSuffix(lm1, " GMT") {
		t.Errorf("single LM = %q", lm1)
	} else if lm1 != lm {
		// Same-second writes share the timestamp (C parity).
		t.Logf("single LM %q != list LM %q (different seconds, fine)", lm1, lm)
	}
	if !strings.HasPrefix(hdrValue(hdr, "ETag"), `W/"`) {
		t.Errorf("single ETag = %q", hdrValue(hdr, "ETag"))
	}

	// Mutation: no-store, no ETag.
	_, hdr, _ = doReq(t, addr, "POST", "/api/todos", "", `{"title":"mut","done":true}`)
	if cc := hdrValue(hdr, "Cache-Control"); cc != "no-store" {
		t.Errorf("mutation CC = %q want no-store", cc)
	}
	if hdrValue(hdr, "ETag") != "" {
		t.Errorf("mutation ETag = %q want none", hdrValue(hdr, "ETag"))
	}

	// >=400 safe read: no-store.
	code, hdr, _ = doReq(t, addr, "GET", "/api/todos/9999", "", "")
	if code != 404 {
		t.Fatalf("missing = %d", code)
	}
	if cc := hdrValue(hdr, "Cache-Control"); cc != "no-store" {
		t.Errorf("404 CC = %q want no-store", cc)
	}

	// Non-/api/ 404 fallthrough carries no cache headers (C).
	// (Static hits bypass the after-hook entirely — see §9.)
	code, hdr, _ = doReq(t, addr, "GET", "/nope-not-a-file.txt", "", "")
	if code != 404 {
		t.Fatalf("static miss = %d", code)
	}
	if hasHeader(hdr, "Cache-Control") {
		t.Errorf("static-miss 404 CC leaked: %q", hdrValue(hdr, "Cache-Control"))
	}
	if !strings.Contains(hdr, "X-Framework") {
		t.Errorf("static-miss X-Framework missing (before ran):\n%s", hdr)
	}
}

func TestWireConditionalRequests(t *testing.T) {
	_, addr := newTestApp(t)
	seedViaWire(t, addr, "cond")

	_, hdr, _ := doReq(t, addr, "GET", "/api/todos", "", "")
	etag, lm := hdrValue(hdr, "ETag"), hdrValue(hdr, "Last-Modified")
	if etag == "" || lm == "" {
		t.Fatalf("need etag+lm: %q %q", etag, lm)
	}

	// INM match -> 304, empty body, preserved validators.
	code, hdr304, body := doReqHdrs(t, addr, "GET", "/api/todos", "", "",
		[]string{"If-None-Match: " + etag})
	if code != 304 || body != "" {
		t.Fatalf("INM match = %d body=%q want 304 empty", code, body)
	}
	if hdrValue(hdr304, "ETag") != etag {
		t.Errorf("304 lost ETag: %q", hdrValue(hdr304, "ETag"))
	}
	if hdrValue(hdr304, "Last-Modified") != lm {
		t.Errorf("304 lost LM: %q", hdrValue(hdr304, "Last-Modified"))
	}
	if cc := hdrValue(hdr304, "Cache-Control"); cc != "public, max-age=0, must-revalidate, stale-while-revalidate=30" {
		t.Errorf("304 CC = %q", cc)
	}
	if hdrValue(hdr304, "Vary") != "Accept" {
		t.Errorf("304 Vary = %q", hdrValue(hdr304, "Vary"))
	}
	if strings.Contains(strings.ToLower(hdr304), "transfer-encoding: chunked") {
		t.Error("304 must be non-chunked (C apply_not_modified clears chunked)")
	}
	if cl := hdrValue(hdr304, "Content-Length"); cl != "0" {
		t.Errorf("304 CL = %q want 0", cl)
	}

	// Strong / wildcard / list forms.
	for _, inm := range []string{
		strings.TrimPrefix(etag, "W/"),
		"*",
		`"stale-tag", ` + etag,
	} {
		code, _, _ = doReqHdrs(t, addr, "GET", "/api/todos", "", "",
			[]string{"If-None-Match: " + inm})
		if code != 304 {
			t.Errorf("INM %q = %d want 304", inm, code)
		}
	}

	// Stale INM -> 200.
	code, _, _ = doReqHdrs(t, addr, "GET", "/api/todos", "", "",
		[]string{`If-None-Match: W/"0000000000000000"`})
	if code != 200 {
		t.Errorf("stale INM = %d want 200", code)
	}

	// INM precedence over a satisfied IMS.
	code, _, _ = doReqHdrs(t, addr, "GET", "/api/todos", "", "",
		[]string{`If-None-Match: "stale"`, "If-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT"})
	if code != 200 {
		t.Errorf("stale INM + future IMS = %d want 200 (INM wins)", code)
	}

	// IMS fallback: == LM -> 304; future -> 304; epoch -> 200; malformed -> 200.
	for _, tc := range []struct {
		ims  string
		want int
	}{
		{lm, 304},
		{"Wed, 31 Dec 2099 23:59:59 GMT", 304},
		{"Thu, 01 Jan 1970 00:00:00 GMT", 200},
		{"not-a-date", 200},
	} {
		code, _, b := doReqHdrs(t, addr, "GET", "/api/todos", "", "",
			[]string{"If-Modified-Since: " + tc.ims})
		if code != tc.want {
			t.Errorf("IMS %q = %d want %d (body %q)", tc.ims, code, tc.want, b)
		}
	}

	// Variant isolation: JSON tag must not validate text/plain.
	code, _, _ = doReqHdrs(t, addr, "GET", "/api/todos", "text/plain", "",
		[]string{"If-None-Match: " + etag})
	if code != 200 {
		t.Errorf("cross-variant INM = %d want 200", code)
	}
	_, hdrPlain, _ := doReq(t, addr, "GET", "/api/todos", "text/plain", "")
	petag := hdrValue(hdrPlain, "ETag")
	if petag == "" || petag == etag {
		t.Fatalf("plain ETag = %q (json %q)", petag, etag)
	}
	code, _, _ = doReqHdrs(t, addr, "GET", "/api/todos", "text/plain", "",
		[]string{"If-None-Match: " + petag})
	if code != 304 {
		t.Errorf("plain INM = %d want 304", code)
	}
}

func TestWireRequestCCSuppression(t *testing.T) {
	_, addr := newTestApp(t)
	seedViaWire(t, addr, "suppress")

	_, hdr, _ := doReq(t, addr, "GET", "/api/todos", "", "")
	etag := hdrValue(hdr, "ETag")

	for _, tc := range []struct {
		cc   string
		want int
	}{
		{"no-cache", 200},
		{"no-store", 200},
		{"max-age=0", 200},
		{`max-age="0"`, 200},
		{"MAX-AGE = 0", 200},
		{"max-age=60", 304},   // non-blocking
		{"max-stale=60", 304}, // inert at origin
		{"max-stale", 304},    // bare, inert
		{"private", 304},      // unknown directives ignored
		{"no-cache, max-age=60", 200},
	} {
		code, hdr2, _ := doReqHdrs(t, addr, "GET", "/api/todos", "", "",
			[]string{"If-None-Match: " + etag, "Cache-Control: " + tc.cc})
		if code != tc.want {
			t.Errorf("CC %q + INM = %d want %d", tc.cc, code, tc.want)
		}
		if tc.want == 200 && hdrValue(hdr2, "ETag") == "" {
			t.Errorf("CC %q: 200 must still carry ETag", tc.cc)
		}
	}
}

func TestWireOnlyIfCachedHitMissAndInvalidation(t *testing.T) {
	_, addr := newTestApp(t)
	seedViaWire(t, addr, "oic")

	oic := []string{"Cache-Control: only-if-cached"}

	// Cold MISS first (nothing stored yet on this app instance path:
	// the seed POST invalidated, and no list GET has run).
	code, hdr, _ := doReqHdrs(t, addr, "GET", "/api/todos", "", "", oic)
	if code != 504 {
		t.Fatalf("cold only-if-cached = %d want 504 MISS", code)
	}
	if hdrValue(hdr, "X-Cache") != "MISS" {
		t.Errorf("cold X-Cache = %q want MISS", hdrValue(hdr, "X-Cache"))
	}
	if cc := hdrValue(hdr, "Cache-Control"); cc != "no-store" {
		t.Errorf("504 CC = %q want no-store", cc)
	}
	if hdrValue(hdr, "ETag") != "" {
		t.Errorf("504 must not carry ETag: %q", hdrValue(hdr, "ETag"))
	}

	// Populate via a normal GET (origin MISS stores + tags).
	_, hdr, _ = doReq(t, addr, "GET", "/api/todos", "", "")
	if hdrValue(hdr, "X-Cache") != "MISS" {
		t.Fatalf("origin X-Cache = %q want MISS", hdrValue(hdr, "X-Cache"))
	}
	storedETag := hdrValue(hdr, "ETag")

	// HIT: stored 200 + Age + X-Cache: HIT + stored validators.
	code, hdr, body := doReqHdrs(t, addr, "GET", "/api/todos", "", "", oic)
	if code != 200 {
		t.Fatalf("populated only-if-cached = %d want 200 HIT", code)
	}
	if hdrValue(hdr, "X-Cache") != "HIT" {
		t.Errorf("X-Cache = %q want HIT (list max-age=0, age 0 -> plain HIT)", hdrValue(hdr, "X-Cache"))
	}
	if _, err := parseAge(hdrValue(hdr, "Age")); err != nil {
		t.Errorf("Age header bad: %q (%v)", hdrValue(hdr, "Age"), err)
	}
	if hdrValue(hdr, "ETag") != storedETag {
		t.Errorf("HIT ETag = %q want stored %q", hdrValue(hdr, "ETag"), storedETag)
	}
	if !strings.Contains(body, `"oic"`) {
		t.Errorf("HIT body = %q", body)
	}

	// Mutation invalidates -> MISS 504 (handler never runs).
	tmp := seedViaWire(t, addr, "lru-invalidate")
	code, hdr, _ = doReqHdrs(t, addr, "GET", "/api/todos", "", "", oic)
	if code != 504 || hdrValue(hdr, "X-Cache") != "MISS" {
		t.Fatalf("after POST only-if-cached = %d X-Cache=%q want 504 MISS",
			code, hdrValue(hdr, "X-Cache"))
	}
	// Repopulate, then a PUT also invalidates.
	doReq(t, addr, "GET", "/api/todos", "", "")
	doReq(t, addr, "PUT", fmt.Sprintf("/api/todos/%d", tmp.ID), "", `{"done":true}`)
	code, _, _ = doReqHdrs(t, addr, "GET", "/api/todos", "", "", oic)
	if code != 504 {
		t.Errorf("after PUT only-if-cached = %d want 504", code)
	}
	// HEAD resolves via the GET entry (C HEAD normalization).
	doReq(t, addr, "GET", "/api/todos", "", "")
	code, hdr, _ = doReqHdrs(t, addr, "HEAD", "/api/todos", "", "", oic)
	// HEAD has no route handler; only-if-cached short-circuits in
	// cache_before via the GET key, so this is the stored 200.
	if code != 200 || hdrValue(hdr, "X-Cache") != "HIT" {
		t.Errorf("HEAD only-if-cached = %d X-Cache=%q want 200 HIT", code, hdrValue(hdr, "X-Cache"))
	}

	// Request no-store: origin 200 carries NO X-Cache and stores nothing.
	code, hdr, _ = doReqHdrs(t, addr, "GET", "/api/todos", "", "",
		[]string{"Cache-Control: no-store"})
	if code != 200 {
		t.Fatalf("no-store GET = %d", code)
	}
	if hdrValue(hdr, "X-Cache") != "" {
		t.Errorf("no-store origin X-Cache = %q want empty (C: store block skipped)", hdrValue(hdr, "X-Cache"))
	}
}

// parseAge parses the Age header value (test helper).
func parseAge(s string) (int, error) {
	var n int
	_, err := fmt.Sscanf(s, "%d", &n)
	if s == "" {
		return 0, fmt.Errorf("empty Age")
	}
	return n, err
}

func TestWireSingleSWRStaleRevalidating(t *testing.T) {
	// Single-todo SWR: max-age=5, swr=15. Populate, wait >5s so the
	// next only-if-cached lands in (5, 20], expect
	// STALE-REVALIDATING + stale body served, then poll until the
	// worker's refreshed entry serves a plain HIT with small Age.
	_, addr := newTestApp(t)
	todo := seedViaWire(t, addr, "swr-single")
	path := fmt.Sprintf("/api/todos/%d", todo.ID)

	_, hdr, _ := doReq(t, addr, "GET", path, "", "")
	if hdrValue(hdr, "X-Cache") != "MISS" {
		t.Fatalf("origin single X-Cache = %q want MISS", hdrValue(hdr, "X-Cache"))
	}
	origETag := hdrValue(hdr, "ETag")

	// Fresh HIT (age 0 <= max-age 5): plain HIT, no refresh queued.
	code, hdr, _ := doReqHdrs(t, addr, "GET", path, "", "",
		[]string{"Cache-Control: only-if-cached"})
	if code != 200 || hdrValue(hdr, "X-Cache") != "HIT" {
		t.Fatalf("fresh HIT = %d X-Cache=%q", code, hdrValue(hdr, "X-Cache"))
	}

	time.Sleep(6 * time.Second) // age now in (5, 20]

	code, hdr, body := doReqHdrs(t, addr, "GET", path, "", "",
		[]string{"Cache-Control: only-if-cached"})
	if code != 200 {
		t.Fatalf("stale-window = %d want 200", code)
	}
	if hdrValue(hdr, "X-Cache") != "STALE-REVALIDATING" {
		t.Fatalf("X-Cache = %q want STALE-REVALIDATING (age>5 in window)", hdrValue(hdr, "X-Cache"))
	}
	if !strings.Contains(body, `"swr-single"`) {
		t.Errorf("stale body served = %q", body)
	}
	ageAtStale, err := parseAge(hdrValue(hdr, "Age"))
	if err != nil || ageAtStale <= 5 {
		t.Errorf("stale Age = %q (%v), want >5", hdrValue(hdr, "Age"), err)
	}

	// Poll for the background refresh: a subsequent HIT with small
	// Age (entry rebuilt by the worker; ETag identical — same body).
	deadline := time.Now().Add(10 * time.Second)
	refreshed := false
	for time.Now().Before(deadline) {
		code, hdr, _ = doReqHdrs(t, addr, "GET", path, "", "",
			[]string{"Cache-Control: only-if-cached"})
		if code == 200 && hdrValue(hdr, "X-Cache") == "HIT" {
			age, _ := parseAge(hdrValue(hdr, "Age"))
			if age <= int(ageAtStale) && age <= 5 {
				refreshed = true
				if hdrValue(hdr, "ETag") != origETag {
					t.Errorf("refreshed ETag = %q want identical %q", hdrValue(hdr, "ETag"), origETag)
				}
				break
			}
		}
		time.Sleep(100 * time.Millisecond)
	}
	if !refreshed {
		t.Fatal("SWR worker did not refresh the single entry (no small-Age HIT)")
	}
}

func TestTodoCacheRefreshByteIdentical(t *testing.T) {
	// The refresh callback must rebuild byte-identical snapshots to
	// the origin path (list envelope + single, JSON + plain).
	st, err := store.Open(filepath.Join(t.TempDir(), "todos.db"))
	if err != nil {
		t.Fatalf("store.Open: %v", err)
	}
	t.Cleanup(func() { st.Close() })
	ctx := context.Background()
	created, err := st.Create(ctx, store.Todo{Title: "refresh-me", Description: "d", Priority: 3})
	if err != nil {
		t.Fatalf("create: %v", err)
	}

	ci := server.NewCacheInterceptor(core.NewCache(8), st)

	// List JSON: refresh body must equal handler-style envelope.
	snap, ok := ci.TodoCacheRefresh("GET:/api/todos:0")
	if !ok {
		t.Fatal("list refresh failed")
	}
	pg, _ := st.ListPage(ctx, store.Filter{DoneFilter: -1, Page: 1, PerPage: 0})
	wantEnv := fmt.Sprintf(`{"items":%s,"total":%d,"page":%d,"per_page":%d,"total_pages":%d}`,
		mustJSON(pg.Items), pg.Total, pg.Page, pg.PerPage, pg.TotalPages)
	// Note: handler marshals the Page struct (encoding/json field
	// order items,total,page,per_page,total_pages — identical).
	if string(snap.Body) != wantEnv {
		t.Errorf("list refresh body:\n got %s\nwant %s", snap.Body, wantEnv)
	}
	if snap.CacheControl != "public, max-age=0, must-revalidate, stale-while-revalidate=30" ||
		snap.MaxAgeSec != 0 || snap.SwrSec != 30 || snap.Vary != "Accept" {
		t.Errorf("list snap meta = %+v", snap)
	}
	if snap.LastModified == "" {
		t.Error("list snap LastModified empty (one row exists)")
	}

	// Single JSON.
	snap, ok = ci.TodoCacheRefresh(fmt.Sprintf("GET:/api/todos/%d:0", created.ID))
	if !ok {
		t.Fatal("single refresh failed")
	}
	if string(snap.Body) != mustJSON(created) {
		t.Errorf("single refresh body = %s want %s", snap.Body, mustJSON(created))
	}
	if snap.CacheControl != "private, max-age=5, must-revalidate, stale-while-revalidate=15" ||
		snap.MaxAgeSec != 5 || snap.SwrSec != 15 {
		t.Errorf("single snap meta = %+v", snap)
	}

	// Single text/plain: transcoded entity; LM omitted (C refresh
	// sets LM from the entity regardless of media — check parity:
	// C todo_cache_refresh formats lm_hdr unconditionally and folds
	// it into the ETag, and stores it. Origin CacheAfter for plain
	// single gets NO LM (body doesn't parse). Refresh therefore
	// differs from origin for plain singles in C too — pin C's
	// refresh behavior here and document in §9.)
	snapPlain, ok := ci.TodoCacheRefresh(fmt.Sprintf("GET:/api/todos/%d:1", created.ID))
	if !ok {
		t.Fatal("plain refresh failed")
	}
	if !strings.HasPrefix(string(snapPlain.Body), "id: ") {
		t.Errorf("plain refresh body = %q", snapPlain.Body)
	}
	if snapPlain.ContentType != "text/plain; charset=utf-8" {
		t.Errorf("plain CT = %q", snapPlain.ContentType)
	}
	if snapPlain.ETag == snap.ETag {
		t.Error("plain and JSON ETags must differ (CT folds in)")
	}

	// Failures: unknown path, bad media, missing entity, bad key.
	for _, key := range []string{
		"GET:/other:0", "GET:/api/todos/9999:0", "POST:/api/todos:0",
		"GET:/api/todos:2", "garbage", "GET:/api/todos:x",
	} {
		if _, ok := ci.TodoCacheRefresh(key); ok {
			t.Errorf("refresh(%q) unexpectedly ok", key)
		}
	}
}

func mustJSON(v any) string {
	b, err := json.Marshal(v)
	if err != nil {
		panic(err)
	}
	return string(b)
}

// Ensure the test binary links the todos handlers (compile anchor for
// the fixture used above via newTestApp in the same package).
var _ = todos.Handler{}
var _ = os.Getenv
