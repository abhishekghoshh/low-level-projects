package server

import (
	"strings"
	"testing"

	"http11_server/internal/core"
)

// Unit tests for the cache interceptor internals (C test_integration.c
// cache sections): FNV-1a known-answer vectors, ETag chain, weak
// comparison, IMF-fixdate parse/format round-trips, request
// Cache-Control parsing + 304 suppression, and the CacheAfter policy
// table driven through core context/response (no sockets).

func TestFNV1a64KnownAnswers(t *testing.T) {
	// Machine-verified vectors (FNV-1a 64 reference values):
	// "" -> offset basis cbf29ce484222325; "a" -> af63dc4c8601ec8c.
	if got := fnv1a64(nil, 0); got != 0xcbf29ce484222325 {
		t.Errorf("fnv(empty) = %016x want cbf29ce484222325", got)
	}
	if got := fnv1a64Str("a", 0); got != 0xaf63dc4c8601ec8c {
		t.Errorf("fnv(a) = %016x want af63dc4c8601ec8c", got)
	}
	// Chaining equals hashing the concatenation (the seed mechanism).
	whole := fnv1a64Str("bodyCT", 0)
	chained := fnv1a64Str("CT", fnv1a64Str("body", 0))
	if whole != chained {
		t.Errorf("seed chain mismatch: %016x vs %016x", whole, chained)
	}
	// A 0 seed mid-chain restarts at the basis (C semantics).
	if got := fnv1a64Str("a", 0); got != fnv1a64Str("a", 0xcbf29ce484222325) {
		t.Errorf("seed 0 must equal basis seeding")
	}
}

func TestComputeETagChain(t *testing.T) {
	// Empty everything: hash of empty body only... wait — C chains
	// body (possibly empty) then SKIPS absent CT/Vary/LM. Empty body
	// -> basis. ETag of an all-empty response is W/"cbf29ce484222325".
	if got := computeETag(nil, "", "", ""); got != `W/"cbf29ce484222325"` {
		t.Errorf("empty etag = %s", got)
	}
	a := computeETag([]byte("x"), "application/json; charset=utf-8", "Accept", "")
	b := computeETag([]byte("x"), "text/plain; charset=utf-8", "Accept", "")
	if a == b {
		t.Error("Content-Type must fold into the validator (variant isolation)")
	}
	c := computeETag([]byte("x"), "application/json; charset=utf-8", "Accept", "Wed, 21 Oct 2015 07:28:00 GMT")
	if a == c {
		t.Error("Last-Modified must fold into the validator")
	}
	if !strings.HasPrefix(a, `W/"`) || !strings.HasSuffix(a, `"`) || len(a) != 3+16+1 {
		t.Errorf("etag shape = %q want W/\"<16 hex>\"", a)
	}
}

func TestNormalizeETagToken(t *testing.T) {
	cases := map[string]string{
		`W/"abc"`:   "abc",
		`"abc"`:     "abc",
		"W/ abc":    "abc",
		"abc":       "abc",
		"  abc  ":   "abc",
		"\tabc\t":   "abc",
		`W/"a,b"`:   "a,b",
		"*":         "*",
		`""`:        "",
		`"unclosed`: `"unclosed`,
		`W/"x"`:     "x",
	}
	for in, want := range cases {
		if got := normalizeETagToken(in); got != want {
			t.Errorf("normalize(%q) = %q want %q", in, got, want)
		}
	}
}

func TestIfNoneMatchWeakComparison(t *testing.T) {
	cur := `W/"0123456789abcdef"`
	cases := []struct {
		hdr  string
		want bool
	}{
		{`W/"0123456789abcdef"`, true},
		{`"0123456789abcdef"`, true}, // strong form weak-compares equal
		{`0123456789abcdef`, true},
		{`*`, true},
		{`"deadbeef", W/"0123456789abcdef"`, true},
		{`"deadbeef","beefdead"`, false},
		{`"0123456789ABCDEF"`, false}, // case-sensitive opaque tag
		{``, false},
		{`W/"0123456789abcde"`, false},        // one char short
		{`"a,b", W/"0123456789abcdef"`, true}, // comma inside quotes doesn't split
		{" , , ", false},
		{`W/"0123456789abcdef" , "other"`, true},
	}
	for _, tc := range cases {
		if got := ifNoneMatchMatches(tc.hdr, cur); got != tc.want {
			t.Errorf("INM(%q) vs %s = %v want %v", tc.hdr, cur, got, tc.want)
		}
	}
}

func TestHTTPDateFormatParseRoundTrip(t *testing.T) {
	cases := []struct {
		ts  int64
		str string
	}{
		{1445412480, "Wed, 21 Oct 2015 07:28:00 GMT"},
		{784111777, "Sun, 06 Nov 1994 08:49:37 GMT"},
		{1456704000, "Mon, 29 Feb 2016 00:00:00 GMT"}, // leap day
		{0, "Thu, 01 Jan 1970 00:00:00 GMT"},
	}
	for _, tc := range cases {
		if got := formatHTTPDate(tc.ts); got != tc.str {
			t.Errorf("format(%d) = %q want %q", tc.ts, got, tc.str)
		}
		ts, ok := parseHTTPDate(tc.str)
		if !ok || ts != tc.ts {
			t.Errorf("parse(%q) = %d ok=%v want %d", tc.str, ts, ok, tc.ts)
		}
	}
	// Negative clamps to epoch (C).
	if got := formatHTTPDate(-5); got != "Thu, 01 Jan 1970 00:00:00 GMT" {
		t.Errorf("negative clamp = %q", got)
	}
}

func TestParseHTTPDateMalformedIgnored(t *testing.T) {
	bad := []string{
		"",
		"not-a-date",
		"Wed, 21 Oct 2015 07:28:00",         // no TZ
		"Wed, 21 Oct 2015 07:28:00 PST",     // wrong TZ
		"Wed, 32 Oct 2015 07:28:00 GMT",     // day > 31
		"Wed, 00 Oct 2015 07:28:00 GMT",     // day 0
		"Wed, 21 Foo 2015 07:28:00 GMT",     // bad month
		"Wed, 21 Oct 2015 24:00:00 GMT",     // hour > 23
		"Wed, 21 Oct 2015 07:60:00 GMT",     // minute > 59
		"Wed, 21 Oct 2015 07:28:61 GMT",     // second > 60
		"21 Oct 2015 07:28:00 GMT",          // no weekday/comma
		"Wednesday, 21-Oct-15 07:28:00 GMT", // RFC 850 rejected
		"Wed Oct 21 07:28:00 2015",          // asctime rejected
		"Wed, 21 Oct 1969 07:28:00 GMT",     // pre-epoch
	}
	for _, s := range bad {
		if ts, ok := parseHTTPDate(s); ok {
			t.Errorf("parse(%q) accepted as %d, want reject", s, ts)
		}
	}
	// Accepted variants (C sscanf leniency).
	good := map[string]int64{
		"Sun, 06 Nov 1994 08:49:37 GMT": 784111777,
		"Sun, 6 Nov 1994 08:49:37 GMT":  784111777,      // single-digit day
		"Sun, 06 Nov 1994 08:49:37 UTC": 784111777,      // UTC accepted
		"Xyz, 06 Nov 1994 08:49:37 GMT": 784111777,      // weekday ignored
		"Sun, 06 Nov 1994 08:49:60 GMT": 784111777 + 23, // leap second folds +23s
	}
	for s, want := range good {
		ts, ok := parseHTTPDate(s)
		if !ok || ts != want {
			t.Errorf("parse(%q) = %d ok=%v want %d", s, ts, ok, want)
		}
	}
}

func TestParseReqCacheControl(t *testing.T) {
	cc := parseReqCacheControl("")
	if cc.NoCache || cc.NoStore || cc.HasMaxAge || cc.HasMaxStale || cc.OnlyIfCached {
		t.Fatalf("empty header must zero: %+v", cc)
	}
	cc = parseReqCacheControl("no-cache, no-store, only-if-cached")
	if !cc.NoCache || !cc.NoStore || !cc.OnlyIfCached {
		t.Errorf("flags = %+v", cc)
	}
	cc = parseReqCacheControl(`MAX-AGE="60"`)
	if !cc.HasMaxAge || cc.MaxAge != 60 {
		t.Errorf("quoted/case max-age = %+v", cc)
	}
	cc = parseReqCacheControl("max-age = 0")
	if !cc.HasMaxAge || cc.MaxAge != 0 || !cc.blocks304() {
		t.Errorf("spaced max-age=0 = %+v blocks=%v", cc, cc.blocks304())
	}
	cc = parseReqCacheControl("max-age=60")
	if cc.blocks304() {
		t.Errorf("max-age>0 must NOT block 304: %+v", cc)
	}
	cc = parseReqCacheControl("max-age=-1, max-age=abc, max-age=99999999999999999999")
	if cc.HasMaxAge {
		t.Errorf("negative/non-numeric/overflow must be ignored: %+v", cc)
	}
	cc = parseReqCacheControl("max-age=60x") // C strtol prefix rule
	if !cc.HasMaxAge || cc.MaxAge != 60 {
		t.Errorf("strtol prefix = %+v", cc)
	}
	cc = parseReqCacheControl("max-stale")
	if !cc.HasMaxStale || cc.MaxStale != 0 {
		t.Errorf("bare max-stale = %+v", cc)
	}
	cc = parseReqCacheControl("max-stale=120, private, must-revalidate, foo=bar")
	if !cc.HasMaxStale || cc.MaxStale != 120 {
		t.Errorf("max-stale=120 = %+v", cc)
	}
	if cc.blocks304() {
		t.Error("max-stale alone must not block 304 (inert at origin)")
	}
	cc = parseReqCacheControl("No-Cache")
	if !cc.NoCache || !cc.blocks304() {
		t.Errorf("case-insensitive no-cache = %+v", cc)
	}
}

func TestBlocks304(t *testing.T) {
	cases := []struct {
		cc   *reqCacheControl
		want bool
	}{
		{nil, false},
		{&reqCacheControl{}, false},
		{&reqCacheControl{NoCache: true}, true},
		{&reqCacheControl{NoStore: true}, true},
		{&reqCacheControl{HasMaxAge: true, MaxAge: 0}, true},
		{&reqCacheControl{HasMaxAge: true, MaxAge: 5}, false},
		{&reqCacheControl{HasMaxStale: true, MaxStale: 10}, false},
		{&reqCacheControl{OnlyIfCached: true}, false},
	}
	for _, tc := range cases {
		if got := tc.cc.blocks304(); got != tc.want {
			t.Errorf("blocks304(%+v) = %v want %v", tc.cc, got, tc.want)
		}
	}
}

func TestSingleTodoPathPredicates(t *testing.T) {
	cases := map[string]bool{
		"/api/todos/1":       true,
		"/api/todos/abc":     true,
		"/api/todos/reorder": true, // path-shape only (C route order decides)
		"/api/todos":         false,
		"/api/todos/":        false,
		"/api/todos/1/extra": false,
		"/api/todosx/1":      false,
		"/api/other":         false,
	}
	for p, want := range cases {
		if got := isSingleTodoPath(p); got != want {
			t.Errorf("isSingleTodoPath(%q) = %v want %v", p, got, want)
		}
	}
}

// cacheDriver runs CacheAfter against a prepared ctx/res (no sockets,
// no store — ci has a nil store so the list LM snapshot is skipped;
// callers set meta directly when needed).
func cacheDriver(t *testing.T, method, path string, reqHdrs [][2]string, status int, body string, meta *cacheMeta) (*core.Response, *CacheInterceptor) {
	t.Helper()
	req := core.NewRequest()
	req.Method, req.Path = method, path
	for _, kv := range reqHdrs {
		req.Headers = append(req.Headers, core.KV{Key: kv[0], Value: kv[1]})
	}
	ctx := &core.Context{Request: req, AcceptMedia: core.MediaJSON}
	if meta != nil {
		ctx.Attrs[1] = meta
	}
	res := core.NewResponse()
	res.SetJSON(status, body)
	res.SetHeader("Vary", "Accept") // as negotiation would
	ci := NewCacheInterceptor(core.NewCache(8), nil)
	ci.CacheAfter(ctx, res)
	return res, ci
}

func TestCacheAfterPolicyTable(t *testing.T) {
	// List 200: public,max-age=0,SWR=30 + LM from meta + ETag + X-Cache MISS + stored.
	meta := &cacheMeta{lastModified: 1445412480, hasLastModified: true, swrSec: 30}
	res, ci := cacheDriver(t, "GET", "/api/todos", nil, 200, `{"items":[]}`, meta)
	if cc := res.Header("Cache-Control"); cc != "public, max-age=0, must-revalidate, stale-while-revalidate=30" {
		t.Errorf("list CC = %q", cc)
	}
	if lm := res.Header("Last-Modified"); lm != "Wed, 21 Oct 2015 07:28:00 GMT" {
		t.Errorf("list LM = %q", lm)
	}
	if !strings.HasPrefix(res.Header("ETag"), `W/"`) {
		t.Errorf("list ETag = %q", res.Header("ETag"))
	}
	if res.Header("X-Cache") != "MISS" {
		t.Errorf("list X-Cache = %q want MISS (origin)", res.Header("X-Cache"))
	}
	if snap, ok := ci.Cache.Get(buildCacheKeyFor("GET", "/api/todos", "")); !ok || string(snap.Body) != `{"items":[]}` {
		t.Errorf("list 200 not stored: ok=%v snap=%+v", ok, snap)
	}

	// Single 200: private,max-age=5,SWR=15 + LM from body + stored.
	res, ci = cacheDriver(t, "GET", "/api/todos/7", nil, 200,
		`{"id":7,"done":false,"title":"t","description":"","priority":2,"due_at":0,"sort_order":-1,"last_modified_timestamp":1445412480}`,
		&cacheMeta{swrSec: 15})
	if cc := res.Header("Cache-Control"); cc != "private, max-age=5, must-revalidate, stale-while-revalidate=15" {
		t.Errorf("single CC = %q", cc)
	}
	if lm := res.Header("Last-Modified"); lm != "Wed, 21 Oct 2015 07:28:00 GMT" {
		t.Errorf("single LM = %q", lm)
	}
	if _, ok := ci.Cache.Get(buildCacheKeyFor("GET", "/api/todos/7", "")); !ok {
		t.Error("single 200 not stored")
	}

	// Other /api/ GET 200: no-cache, ETag still emitted, NOT stored.
	res, ci = cacheDriver(t, "GET", "/api/other", nil, 200, `{}`, &cacheMeta{})
	if cc := res.Header("Cache-Control"); cc != "no-cache" {
		t.Errorf("other CC = %q want no-cache", cc)
	}
	if !strings.HasPrefix(res.Header("ETag"), `W/"`) {
		t.Errorf("other ETag = %q", res.Header("ETag"))
	}
	if ci.Cache.Size() != 0 {
		t.Errorf("other /api/ 200 must not be stored (size=%d)", ci.Cache.Size())
	}
	if res.Header("X-Cache") != "" {
		t.Errorf("other X-Cache = %q want empty", res.Header("X-Cache"))
	}

	// Mutation: no-store, no ETag.
	res, _ = cacheDriver(t, "POST", "/api/todos", nil, 201, `{"id":1}`, &cacheMeta{})
	if cc := res.Header("Cache-Control"); cc != "no-store" {
		t.Errorf("mutation CC = %q", cc)
	}
	if res.Header("ETag") != "" {
		t.Errorf("mutation ETag = %q want none", res.Header("ETag"))
	}

	// >=400 safe-read error: no-store.
	res, _ = cacheDriver(t, "GET", "/api/todos/9999", nil, 404, `{"error":"TODO not found"}`, &cacheMeta{swrSec: 15})
	if cc := res.Header("Cache-Control"); cc != "no-store" {
		t.Errorf("404 CC = %q want no-store", cc)
	}
	if res.Header("ETag") != "" {
		t.Errorf("404 ETag = %q want none", res.Header("ETag"))
	}

	// HEAD list 200: same policy, stored under GET key (C HEAD->GET).
	res, ci = cacheDriver(t, "HEAD", "/api/todos", nil, 200, `{"items":[]}`, &cacheMeta{swrSec: 30})
	if res.Header("X-Cache") != "MISS" {
		t.Errorf("HEAD X-Cache = %q", res.Header("X-Cache"))
	}
	if _, ok := ci.Cache.Get("GET:/api/todos:0"); !ok {
		t.Error("HEAD 200 must store under GET key")
	}
}

func TestCacheAfter304Conversions(t *testing.T) {
	body := `{"items":[]}`

	// Matching INM -> 304 empty non-chunked, validators preserved.
	probe, _ := cacheDriver(t, "GET", "/api/todos", nil, 200, body,
		&cacheMeta{lastModified: 1445412480, hasLastModified: true, swrSec: 30})
	etag := probe.Header("ETag")
	res, _ := cacheDriver(t, "GET", "/api/todos",
		[][2]string{{"If-None-Match", etag}}, 200, body,
		&cacheMeta{lastModified: 1445412480, hasLastModified: true, swrSec: 30})
	if res.StatusCode != 304 || len(res.Body) != 0 || res.Chunked {
		t.Fatalf("INM match: status=%d body=%q chunked=%v", res.StatusCode, res.Body, res.Chunked)
	}
	if res.Header("ETag") != etag || res.Header("Last-Modified") != "Wed, 21 Oct 2015 07:28:00 GMT" ||
		res.Header("Cache-Control") != "public, max-age=0, must-revalidate, stale-while-revalidate=30" ||
		res.Header("Vary") != "Accept" {
		t.Errorf("304 preservation failed: %+v", res.Headers)
	}

	// Wildcard + list + strong forms.
	for _, inm := range []string{"*", `"stale", ` + etag, strings.TrimPrefix(strings.TrimSuffix(strings.TrimPrefix(etag, "W/"), `"`), `"`)} {
		r, _ := cacheDriver(t, "GET", "/api/todos",
			[][2]string{{"If-None-Match", inm}}, 200, body,
			&cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30})
		if r.StatusCode != 304 {
			t.Errorf("INM %q -> %d want 304", inm, r.StatusCode)
		}
	}

	// Stale INM -> 200 even with a satisfied IMS (INM precedence).
	res, _ = cacheDriver(t, "GET", "/api/todos",
		[][2]string{{"If-None-Match", `"stale"`}, {"If-Modified-Since", "Wed, 31 Dec 2099 23:59:59 GMT"}},
		200, body, &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30})
	if res.StatusCode != 200 {
		t.Errorf("stale INM + future IMS = %d want 200 (INM wins)", res.StatusCode)
	}

	// IMS fallback: lm <= ims -> 304; lm > ims -> 200; malformed -> 200.
	res, _ = cacheDriver(t, "GET", "/api/todos",
		[][2]string{{"If-Modified-Since", "Wed, 21 Oct 2015 07:28:00 GMT"}},
		200, body, &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30})
	if res.StatusCode != 304 {
		t.Errorf("IMS == LM = %d want 304", res.StatusCode)
	}
	res, _ = cacheDriver(t, "GET", "/api/todos",
		[][2]string{{"If-Modified-Since", "Wed, 21 Oct 2015 07:27:59 GMT"}},
		200, body, &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30})
	if res.StatusCode != 200 {
		t.Errorf("IMS < LM = %d want 200", res.StatusCode)
	}
	res, _ = cacheDriver(t, "GET", "/api/todos",
		[][2]string{{"If-Modified-Since", "garbage"}},
		200, body, &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30})
	if res.StatusCode != 200 {
		t.Errorf("malformed IMS = %d want 200 (ignored)", res.StatusCode)
	}

	// Request-CC suppression: no-cache / no-store / max-age=0 -> 200
	// with validators; max-age>0 and max-stale do not block.
	for _, ccHdr := range []string{"no-cache", "no-store", "max-age=0", `max-age="0"`} {
		meta := &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30}
		meta.reqCC = parseReqCacheControl(ccHdr)
		res, _ := cacheDriver(t, "GET", "/api/todos",
			[][2]string{{"If-None-Match", etag}}, 200, body, meta)
		if res.StatusCode != 200 {
			t.Errorf("CC %q suppressed? status=%d want 200", ccHdr, res.StatusCode)
		}
		if res.Header("ETag") == "" {
			t.Errorf("CC %q: validators must still be emitted", ccHdr)
		}
	}
	for _, ccHdr := range []string{"max-age=60", "max-stale=60", "private"} {
		meta := &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30}
		meta.reqCC = parseReqCacheControl(ccHdr)
		res, _ := cacheDriver(t, "GET", "/api/todos",
			[][2]string{{"If-None-Match", etag}}, 200, body, meta)
		if res.StatusCode != 304 {
			t.Errorf("CC %q must not block: status=%d want 304", ccHdr, res.StatusCode)
		}
	}

	// Request no-store also skips the LRU store (but still tags? C:
	// store skipped AND X-Cache only set inside the store block —
	// so no X-Cache either. Verify both.)
	meta := &cacheMeta{hasLastModified: true, lastModified: 1445412480, swrSec: 30}
	meta.reqCC = parseReqCacheControl("no-store")
	res, ci := cacheDriver(t, "GET", "/api/todos", nil, 200, body, meta)
	if ci.Cache.Size() != 0 {
		t.Errorf("request no-store must skip store (size=%d)", ci.Cache.Size())
	}
	if res.Header("X-Cache") != "" {
		t.Errorf("request no-store X-Cache = %q want empty (C parity)", res.Header("X-Cache"))
	}
}

// buildCacheKeyFor mirrors buildCacheKey for a bare method/path/accept.
func buildCacheKeyFor(method, path, accept string) string {
	req := core.NewRequest()
	req.Method, req.Path = method, path
	if accept != "" {
		req.Headers = append(req.Headers, core.KV{Key: "Accept", Value: accept})
	}
	return buildCacheKey(&core.Context{Request: req})
}

func TestBuildCacheKey(t *testing.T) {
	if got := buildCacheKeyFor("GET", "/api/todos", ""); got != "GET:/api/todos:0" {
		t.Errorf("GET key = %q", got)
	}
	if got := buildCacheKeyFor("HEAD", "/api/todos", "text/plain"); got != "GET:/api/todos:1" {
		t.Errorf("HEAD->GET plain key = %q", got)
	}
	if got := buildCacheKeyFor("GET", "/api/todos/3", "application/xml"); got != "GET:/api/todos/3:2" {
		t.Errorf("unsupported media key = %q (int 2)", got)
	}
}
