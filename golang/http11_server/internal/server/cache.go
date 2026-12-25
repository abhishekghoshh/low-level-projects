package server

import (
	"context"
	"encoding/json"
	"fmt"
	"strconv"
	"strings"
	"time"

	"http11_server/internal/core"
	"http11_server/internal/store"
)

// This file is the cache interceptor (C src/business/interceptors.c
// cache_before/cache_after + todo_cache_refresh + the validators they
// share): weak FNV-1a ETags, If-None-Match / If-Modified-Since
// conditionals, route-aware Cache-Control policy, request-directive
// parsing, the LRU-backed only-if-cached short-circuit, mutation
// invalidation, and the SWR background-refresh callback that rebuilds
// byte-identical snapshots from SQLite on worker goroutines.
//
// Registration order (main.go, exactly as C main.c): logger -> cache
// -> content-negotiation -> common-headers. Afters run in reverse, so
// this interceptor's After runs AFTER negotiation has transcoded the
// body: the ETag always hashes the final negotiated representation
// (a JSON validator never validates a text/plain one).
//
// Per-request state lives in ctx.Attrs[1] (*cacheMeta), mirroring C's
// attrs[1] scratch slot: cache_before always installs one so
// cache_after tolerates a missing/short-circuited chain identically
// (C allocates unconditionally; Go's analogue is a plain pointer
// store — allocation failure is impossible, so the C NULL-meta path
// collapses to "meta present, zero-valued" — see cacheAfter's
// nil-tolerant handling for direct unit-test calls).

// cacheMeta is the per-request cache metadata (C cache_meta_t).
type cacheMeta struct {
	lastModified    int64 // collection max timestamp (list route snapshot)
	hasLastModified bool  // lastModified > 0
	swrSec          int   // RFC 5861 window for this route (30 list / 15 single; 0 elsewhere)
	servedFromLRU   bool  // only-if-cached HIT: cacheAfter preserves verbatim
	reqCC           reqCacheControl
}

// reqCacheControl is a parsed request Cache-Control header (C
// req_cache_control_t, RFC 9111 §5.2). The directives that gate 304
// suppression (no-cache / no-store flags, max-age — HasMaxAge
// distinguishes "absent" from max-age=0, which blocks), plus
// only-if-cached (§5.2.1.7, short-circuits to 504 in CacheBefore) and
// max-stale (parsed/tracked for completeness; inert at an origin).
// Unknown directives are ignored; malformed numeric values
// (negative, overflow, non-numeric) leave their Has* flag false.
type reqCacheControl struct {
	NoCache      bool
	NoStore      bool
	OnlyIfCached bool
	HasMaxAge    bool
	MaxAge       int64
	HasMaxStale  bool
	MaxStale     int64
}

// blocks304 reports whether the request directives forbid a 304
// answer (C req_blocks_304): no-cache / no-store demand a fresh
// origin response, and max-age=0 refuses any cached age — all three
// suppress conditional revalidation (full 200, validators still
// emitted). max-age=N (N > 0) does NOT block: conditional requests
// are governed by their validators (RFC 9110 §13 / RFC 9111 §5.2).
func (cc *reqCacheControl) blocks304() bool {
	if cc == nil {
		return false
	}
	if cc.NoCache || cc.NoStore {
		return true
	}
	if cc.HasMaxAge && cc.MaxAge == 0 {
		return true
	}
	return false
}

// trimCCToken trims surrounding SP/HTAB (C trim_cc_token).
func trimCCToken(s string) string {
	return strings.Trim(s, " \t")
}

// parseReqCacheControl parses a request Cache-Control header into
// directives (C parse_req_cache_control): comma-separated tokens
// (case-insensitive names), each optionally name=value with the value
// optionally a quoted-string. Recognized: no-cache / no-store /
// only-if-cached flags, plus max-age=<n> / max-stale[=<n>] (bare
// max-stale sets HasMaxStale with MaxStale 0 = "any staleness").
// Everything else is skipped; the result is always fully initialized.
func parseReqCacheControl(hdr string) reqCacheControl {
	var out reqCacheControl
	if strings.TrimSpace(hdr) == "" {
		return out
	}
	for _, tok := range strings.Split(hdr, ",") {
		t := trimCCToken(tok)
		if t == "" {
			continue
		}
		if eq := strings.Index(t, "="); eq >= 0 {
			name := trimCCToken(t[:eq])
			val := trimCCToken(t[eq+1:])
			if strings.HasPrefix(val, `"`) {
				val = val[1:]
				if strings.HasSuffix(val, `"`) {
					val = val[:len(val)-1]
				}
			}
			switch {
			case strings.EqualFold(name, "max-age") && val != "":
				if v, ok := parseNonnegDecimal(val); ok {
					out.HasMaxAge = true
					out.MaxAge = v
				}
			case strings.EqualFold(name, "max-stale"):
				out.HasMaxStale = true
				if val != "" {
					if v, ok := parseNonnegDecimal(val); ok {
						out.MaxStale = v
					}
				}
			}
		} else {
			switch {
			case strings.EqualFold(t, "no-cache"):
				out.NoCache = true
			case strings.EqualFold(t, "no-store"):
				out.NoStore = true
			case strings.EqualFold(t, "only-if-cached"):
				out.OnlyIfCached = true
			case strings.EqualFold(t, "max-stale"):
				out.HasMaxStale = true
			}
		}
	}
	return out
}

// parseNonnegDecimal mirrors C's errno-checked strtol acceptance:
// the value must be a non-empty run parseable as a non-negative
// long; C accepts a numeric PREFIX (strtol stops at the first junk
// byte, end != val) — e.g. "60x" parses as 60. Go keeps the prefix
// rule: strip an optional leading sign/space the way strtol does,
// then take the longest digit prefix; a leading '-' making the
// value negative rejects (C checks v >= 0). Overflow rejects
// (errno=ERANGE in C; ParseInt range error here).
func parseNonnegDecimal(val string) (int64, bool) {
	s := strings.TrimLeft(val, " \t")
	if s == "" {
		return 0, false
	}
	neg := false
	if s[0] == '+' || s[0] == '-' {
		neg = s[0] == '-'
		s = s[1:]
	}
	i := 0
	for i < len(s) && s[i] >= '0' && s[i] <= '9' {
		i++
	}
	if i == 0 {
		return 0, false
	}
	v, err := strconv.ParseInt(s[:i], 10, 64)
	if err != nil {
		return 0, false // overflow -> C errno != 0 -> ignored
	}
	if neg && v != 0 {
		return 0, false
	}
	// C: v >= 0 required — "-0" parses to 0 and passes.
	return v, true
}

// --- Weak ETag (C fnv1a_64 + normalize_etag_token +
// --- if_none_match_matches) ---

const (
	fnvOffsetBasis64 = 14695981039346656037
	fnvPrime64       = 1099511628211
)

// fnv1a64 continues an FNV-1a 64-bit hash over data (C fnv1a_64):
// xor-then-multiply per byte, dependency-free and deterministic —
// all a weak validator needs. seed == 0 starts from the FNV offset
// basis; chaining a previous result extends the hash without
// concatenating buffers (here: body -> Content-Type -> Vary ->
// Last-Modified).
func fnv1a64(data []byte, seed uint64) uint64 {
	h := seed
	if h == 0 {
		h = fnvOffsetBasis64
	}
	for _, b := range data {
		h ^= uint64(b)
		h *= fnvPrime64
	}
	return h
}

// fnv1a64Str is fnv1a64 over a string's bytes.
func fnv1a64Str(s string, seed uint64) uint64 {
	return fnv1a64([]byte(s), seed)
}

// computeETag builds the weak validator for a response (C cache_after
// + todo_cache_refresh share this exact chain): seeded FNV-1a 64
// over body -> Content-Type -> Vary -> Last-Modified, skipping
// absent fields, rendered `W/"<16 lowercase hex>"`.
func computeETag(body []byte, contentType, vary, lastModified string) string {
	h := fnv1a64(body, 0)
	if contentType != "" {
		h = fnv1a64Str(contentType, h)
	}
	if vary != "" {
		h = fnv1a64Str(vary, h)
	}
	if lastModified != "" {
		h = fnv1a64Str(lastModified, h)
	}
	return fmt.Sprintf(`W/"%016x"`, h)
}

// normalizeETagToken normalizes one entity-tag token for weak
// comparison (C normalize_etag_token): trims surrounding SP/HTAB,
// drops a leading `W/` weak indicator and the surrounding double
// quotes, so `W/"abc"`, `"abc"`, `W/ abc`, and `abc` all compare
// equal — RFC 9110 weak comparison. (C truncated at 127 bytes; Go
// keeps the full token — validators here are 16 hex digits, so the
// difference is unobservable except for foreign over-long tokens,
// where C's truncation could false-match a prefix. Documented in §9.)
func normalizeETagToken(tok string) string {
	tok = strings.TrimLeft(tok, " \t")
	if strings.HasPrefix(tok, "W/") {
		tok = tok[2:]
	}
	tok = strings.TrimLeft(tok, " \t")
	tok = strings.TrimRight(tok, " \t")
	if len(tok) >= 2 && tok[0] == '"' && tok[len(tok)-1] == '"' {
		tok = tok[1 : len(tok)-1]
	}
	return tok
}

// ifNoneMatchMatches tests an If-None-Match header against the
// current validator (C if_none_match_matches): splits the header
// into a comma-separated entity-tag list (commas inside double
// quotes do not split), normalizes each token, and matches on the
// `*` wildcard or weak equality with currentETag. For GET/HEAD a
// match means "not modified since" (304); C note: `*` is safe here
// because cache_after only calls this for GET/HEAD.
func ifNoneMatchMatches(header, currentETag string) bool {
	if header == "" {
		return false
	}
	currentNorm := normalizeETagToken(currentETag)
	p := header
	for p != "" {
		p = strings.TrimLeft(p, " \t,")
		if p == "" {
			break
		}
		start := p
		inQuotes := false
		var prev byte
		atStart := true
		for p != "" {
			c := p[0]
			// C: quote toggles when at token start or not backslash-escaped.
			if c == '"' && (atStart || prev != '\\') {
				inQuotes = !inQuotes
			}
			if c == ',' && !inQuotes {
				break
			}
			prev = c
			atStart = false
			p = p[1:]
		}
		norm := normalizeETagToken(start[:len(start)-len(p)])
		if norm == "*" || norm == currentNorm {
			return true
		}
	}
	return false
}

// --- IMF-fixdate (C format_http_date / parse_http_date /
// --- portable_timegm / month_from_abbr / is_leap_year) ---

// httpDateWeekdays are the strftime %a abbreviations, Sunday-first
// (Go time.Weekday numbering).
var httpDateWeekdays = [7]string{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"}

// httpDateMonths are the strftime %b abbreviations (C month_from_abbr
// table, case-sensitive).
var httpDateMonths = [12]string{
	"Jan", "Feb", "Mar", "Apr", "May", "Jun",
	"Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
}

// formatHTTPDate formats unix seconds as an IMF-fixdate (RFC 7231
// §7.1.1.1), e.g. `Wed, 21 Oct 2015 07:28:00 GMT` — the only
// HTTP-date format senders MUST generate (C format_http_date via
// gmtime_r + strftime). Non-positive timestamps clamp to the epoch.
func formatHTTPDate(ts int64) string {
	if ts < 0 {
		ts = 0
	}
	t := time.Unix(ts, 0).UTC()
	return fmt.Sprintf("%s, %02d %s %04d %02d:%02d:%02d GMT",
		httpDateWeekdays[int(t.Weekday())],
		t.Day(), httpDateMonths[int(t.Month())-1], t.Year(),
		t.Hour(), t.Minute(), t.Second())
}

// monthFromAbbr returns the 0-11 month index for a 3-letter
// abbreviation, or -1 (C month_from_abbr, case-sensitive).
func monthFromAbbr(s string) int {
	for i, m := range httpDateMonths {
		if s == m {
			return i
		}
	}
	return -1
}

// isLeapYear is the Gregorian leap-year test (C is_leap_year).
func isLeapYear(year int) bool {
	return (year%4 == 0 && year%100 != 0) || year%400 == 0
}

// mdaysNonLeap mirrors C portable_timegm's month-length table.
var mdaysNonLeap = [12]int64{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31}

// portableTimegm converts a broken-down UTC time to unix seconds
// (C portable_timegm): manual epoch arithmetic (days since
// 1970-01-01 + time-of-day) avoids timegm() (absent from strict
// ISO C and a TZ-mutation hazard) — Go's time.Date(...).Unix()
// would be equivalent, but the manual form mirrors the reference
// exactly, including the sec==60 leap-second fold into the next
// minute. Returns -1 for pre-1970/invalid input.
func portableTimegm(year, mon, day, hour, min, sec int) int64 {
	if year < 1970 || mon < 0 || mon > 11 {
		return -1
	}
	var days int64
	for y := 1970; y < year; y++ {
		if isLeapYear(y) {
			days += 366
		} else {
			days += 365
		}
	}
	for m := 0; m < mon; m++ {
		days += mdaysNonLeap[m]
		if m == 1 && isLeapYear(year) {
			days++
		}
	}
	days += int64(day - 1)
	return days*86400 +
		int64(hour)*3600 +
		int64(min)*60 +
		int64(sec)
}

// parseHTTPDate parses an IMF-fixdate into unix seconds (C
// parse_http_date): accepts exactly the sender format this server
// emits and that RFC 9110 requires recipients to parse —
// `Sun, 06 Nov 1994 08:49:37 GMT` (weekday ignored, trailing `UTC`
// also accepted). Obsolete RFC 850 / asctime forms are rejected — a
// malformed If-Modified-Since is ignored (caller proceeds with 200),
// never an error. %d fields accept single-digit values and skip
// spaces, so `6 Nov` parses; field ranges are validated (day 1-31,
// hour 0-23, min 0-59, sec 0-60) exactly as C's sscanf+checks do.
// The second result is false on any malformation.
func parseHTTPDate(hdr string) (int64, bool) {
	s := strings.TrimLeft(hdr, " \t")
	if s == "" {
		return 0, false
	}
	// %7[^,], — weekday up to the first comma (ignored).
	comma := strings.Index(s, ",")
	if comma < 0 || comma > 7 {
		return 0, false
	}
	rest := s[comma+1:]
	// %d %7s %d %d:%d:%d %7s — scanf %d skips whitespace; the
	// literal spaces in the C format consume arbitrary whitespace
	// runs. strings.Fields collapses equivalently for this grammar:
	// [day, mon, year, hh:mm:ss, tz] — 5 fields.
	fields := strings.Fields(rest)
	if len(fields) != 5 {
		return 0, false
	}
	day, okDay := parseScanInt(fields[0])
	monStr := fields[1]
	year, okYear := parseScanInt(fields[2])
	tz := fields[4]
	if !okDay || !okYear {
		return 0, false
	}
	if tz != "GMT" && tz != "UTC" {
		return 0, false
	}
	mon := monthFromAbbr(monStr)
	if mon < 0 {
		return 0, false
	}
	parts := strings.Split(fields[3], ":")
	if len(parts) != 3 {
		return 0, false
	}
	hour, okH := parseScanInt(parts[0])
	minute, okM := parseScanInt(parts[1])
	sec, okS := parseScanInt(parts[2])
	if !okH || !okM || !okS {
		return 0, false
	}
	if day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || sec < 0 || sec > 60 {
		return 0, false
	}
	ts := portableTimegm(year, mon, day, hour, minute, sec)
	if ts < 0 {
		return 0, false
	}
	return ts, true
}

// parseScanInt mirrors scanf %d on a whitespace-free token: an
// optional sign then a digit prefix (trailing junk ignored, as
// scanf leaves it unread — C's subsequent literal matches would
// then fail; for the final %d:%d:%d fields the token boundary makes
// this observable-equivalent). ok=false when there are no digits.
func parseScanInt(s string) (int, bool) {
	if s == "" {
		return 0, false
	}
	i := 0
	neg := false
	if s[0] == '+' || s[0] == '-' {
		neg = s[0] == '-'
		i = 1
	}
	start := i
	v := 0
	for i < len(s) && s[i] >= '0' && s[i] <= '9' {
		v = v*10 + int(s[i]-'0')
		i++
		if v > 1<<30 {
			break
		}
	}
	if i == start {
		return 0, false
	}
	if neg {
		v = -v
	}
	return v, true
}

// --- Path predicates (C is_single_todo_get_path / is_mutation_method) ---

// isSingleTodoPath reports whether path is `/api/todos/<one segment>`
// (the :id route) — C is_single_todo_get_path: false for the list,
// reorder-as-path is an id (callers only use this for GET/HEAD
// policy), and nested paths.
func isSingleTodoPath(path string) bool {
	if !strings.HasPrefix(path, "/api/todos/") {
		return false
	}
	idPart := path[len("/api/todos/"):]
	return idPart != "" && !strings.Contains(idPart, "/")
}

// isMutationMethod reports whether m is state-changing
// (C is_mutation_method): POST/PUT/PATCH/DELETE.
func isMutationMethod(m string) bool {
	switch m {
	case "POST", "PUT", "PATCH", "DELETE":
		return true
	}
	return false
}

// isSafeReadMethod reports whether m is GET or HEAD (C is_safe_read
// in cache_before/cache_after).
func isSafeReadMethod(m string) bool {
	return m == "GET" || m == "HEAD"
}

// isTodoCacheablePath reports whether path's 200s go into the LRU
// (C cache_after's store condition): the list or a single todo.
func isTodoCacheablePath(path string) bool {
	return path == "/api/todos" || isSingleTodoPath(path)
}

// applyNotModified converts a response in place to 304 Not Modified
// (C apply_not_modified): clears the body and chunked framing so the
// sender emits Content-Length: 0; ETag, Last-Modified,
// Cache-Control, and Vary already on res are preserved.
func applyNotModified(res *core.Response) {
	res.SetStatus(304, "Not Modified")
	res.Body = nil
	res.Chunked = false
}

// buildCacheKey builds the LRU key `METHOD:path:media` (C
// build_cache_key): HEAD normalizes to GET, media is the negotiated
// representation. Always negotiates from the raw Accept header (not
// ctx.AcceptMedia): in CacheBefore negotiation hasn't run yet, in
// CacheAfter it has — both calls must agree, and NegotiateAccept is
// pure/deterministic. Media renders as its integer (C %d).
func buildCacheKey(ctx *core.Context) string {
	method := ctx.Request.Method
	if method == "HEAD" {
		method = "GET"
	}
	media := core.NegotiateAccept(ctx.Request.Header("Accept"))
	return fmt.Sprintf("%s:%s:%d", method, ctx.Request.Path, int(media))
}

// --- Cache interceptor type + process-wide instance (C cache_lru*) ---

// CacheInterceptor holds the process-wide LRU cache and the todo
// store the SWR refresh callback rebuilds snapshots from (C's
// file-static g_lru + db.c globals). Construct with NewCacheInterceptor;
// Interceptors() carries the canonical instance for main.go wiring,
// and tests build their own with isolated stores/caches.
type CacheInterceptor struct {
	Cache *core.Cache
	Store *store.Store
}

// NewCacheInterceptor creates the cache link over cache (cap 256 in
// production) and st. Passing a nil cache constructs the default
// 256-entry one (C cache_lru_lazy-init safety net).
func NewCacheInterceptor(cache *core.Cache, st *store.Store) *CacheInterceptor {
	if cache == nil {
		cache = core.NewCache(core.DefaultCacheCapacity)
	}
	return &CacheInterceptor{Cache: cache, Store: st}
}

// EnablePool starts the SWR refresh pool on the cache (4 workers /
// 64-deep ring — C cache_lru_enable_pool). Best-effort in main:
// without it, only-if-cached still serves HIT/MISS; it just cannot
// revalidate stale entries. Returns false when the pool can't start
// (no store bound, already enabled/destroyed).
func (ci *CacheInterceptor) EnablePool() bool {
	if ci.Store == nil {
		return false
	}
	return ci.Cache.EnableRefreshPool(4, 64, ci.TodoCacheRefresh)
}

// Destroy tears the cache down: drains queued SWR jobs and joins
// workers, then frees nodes (C cache_lru_destroy). Quiescent only —
// call after the server drain+join (shutdown_app order).
func (ci *CacheInterceptor) Destroy() {
	ci.Cache.Destroy()
}

// TodoCacheRefresh is the SWR refresh callback (C todo_cache_refresh):
// parses `METHOD:path:media`, rebuilds the exact origin snapshot
// (list envelope via store.ListPage + envelope format, single via
// the todo JSON, transcoded for text/plain), recomputes the FNV-1a
// ETag over the same inputs as CacheAfter, and returns the snapshot.
// False on any failure (stale entry stays served). Runs on worker
// goroutines concurrently with request threads — the store's single
// connection serializes access.
func (ci *CacheInterceptor) TodoCacheRefresh(key string) (core.Snapshot, bool) {
	method, path, media, ok := parseCacheKey(key)
	if !ok {
		return core.Snapshot{}, false
	}
	if method != "GET" && method != "HEAD" {
		return core.Snapshot{}, false
	}
	if media != core.MediaJSON && media != core.MediaTextPlain {
		return core.Snapshot{}, false
	}

	var (
		jsonBody    []byte
		lm          int64
		maxAge, swr int
		cc          string
	)
	ctx := context.Background()
	if path == "/api/todos" {
		// Envelope-faithful: same unfiltered page + envelope format
		// as the list handler (a bare array would never match).
		pg, err := ci.Store.ListPage(ctx, store.Filter{
			DoneFilter: -1, Page: 1, PerPage: 0,
		})
		if err != nil {
			return core.Snapshot{}, false
		}
		env := fmt.Sprintf(`{"items":%s,"total":%d,"page":%d,"per_page":%d,"total_pages":%d}`,
			itemsJSON(pg.Items), pg.Total, pg.Page, pg.PerPage, pg.TotalPages)
		jsonBody = []byte(env)
		lm = ci.Store.MaxTimestamp(ctx)
		maxAge, swr = 0, 30
		cc = "public, max-age=0, must-revalidate, stale-while-revalidate=30"
	} else if isSingleTodoPath(path) {
		id, err := strconv.ParseInt(path[len("/api/todos/"):], 10, 64)
		if err != nil {
			// C strtoll: non-numeric tail parses as 0 -> not found.
			id = 0
		}
		t, err := ci.Store.Get(ctx, id)
		if err != nil {
			return core.Snapshot{}, false
		}
		b, err := json.Marshal(t)
		if err != nil {
			return core.Snapshot{}, false
		}
		jsonBody = b
		lm = t.LastModifiedTimestamp
		maxAge, swr = 5, 15
		cc = "private, max-age=5, must-revalidate, stale-while-revalidate=15"
	} else {
		return core.Snapshot{}, false
	}

	// Transcode like negotiation (same shapes via JSONToPlain; C
	// caps the plain buffer at 8 KiB — JSONToPlain is unbounded but
	// the inputs here are the same handler shapes, and truncation
	// would break byte-identical rebuilds, so no cap is applied).
	finalBody := jsonBody
	if media == core.MediaTextPlain {
		finalBody = []byte(JSONToPlain(jsonBody))
	}

	var lmHdr string
	if lm > 0 {
		lmHdr = formatHTTPDate(lm)
	}
	ct := media.MIME()
	vary := "Accept"
	etag := computeETag(finalBody, ct, vary, lmHdr)

	body := make([]byte, len(finalBody))
	copy(body, finalBody)
	return core.Snapshot{
		ContentType:  ct,
		CacheControl: cc,
		ETag:         etag,
		LastModified: lmHdr,
		Vary:         vary,
		Body:         body,
		StoredAt:     time.Now().Unix(),
		MaxAgeSec:    maxAge,
		SwrSec:       swr,
	}, true
}

// parseCacheKey splits a `METHOD:path:media` key (C todo_cache_refresh
// parsing: first ':' after method, LAST ':' before media — paths
// contain no ':' themselves).
func parseCacheKey(key string) (method, path string, media core.MediaType, ok bool) {
	c1 := strings.Index(key, ":")
	if c1 < 0 {
		return "", "", 0, false
	}
	c2 := strings.LastIndex(key, ":")
	if c2 <= c1 {
		return "", "", 0, false
	}
	n, err := strconv.Atoi(key[c2+1:])
	if err != nil {
		return "", "", 0, false
	}
	return key[:c1], key[c1+1 : c2], core.MediaType(n), true
}

// itemsJSON renders the page items array exactly as the handler's
// envelope does (encoding/json over []store.Todo, "[]" when empty so
// the envelope matches C's `pg.json ? pg.json : "[]"`).
func itemsJSON(items []store.Todo) string {
	if len(items) == 0 {
		return "[]"
	}
	b, err := json.Marshal(items)
	if err != nil {
		return "[]"
	}
	return string(b)
}

// listEnvelopeJSON builds `{items,total,page,per_page,total_pages}`
// from a page — the single source both the refresh callback and
// (transitively, via identical formatting) cache validators rely on.
func listEnvelopeJSON(pg store.Page) string {
	return fmt.Sprintf(`{"items":%s,"total":%d,"page":%d,"per_page":%d,"total_pages":%d}`,
		itemsJSON(pg.Items), pg.Total, pg.Page, pg.PerPage, pg.TotalPages)
}

// CacheBefore is the cache before-hook (C cache_before): parses the
// request Cache-Control, invalidates todo LRU prefixes for /api/
// mutations (before dispatch), answers only-if-cached from the LRU
// (HIT: stored 200 + Age + X-Cache; stale-in-window also enqueues an
// SWR refresh and tags STALE-REVALIDATING; MISS: 504 + no-store +
// X-Cache: MISS — handler never runs), and snapshots the list
// Last-Modified + SWR window into ctx.Attrs[1]. Always continues
// except for the only-if-cached short-circuit. Dispatch still runs
// executed after-hooks (CacheAfter preserves both outcomes verbatim).
func (ci *CacheInterceptor) CacheBefore(ctx *core.Context, res *core.Response) bool {
	meta := &cacheMeta{}
	meta.reqCC = parseReqCacheControl(ctx.Request.Header("Cache-Control"))
	ctx.Attrs[1] = meta

	isAPI := strings.HasPrefix(ctx.Request.Path, "/api/")
	safeRead := isSafeReadMethod(ctx.Request.Method)

	if isAPI && isMutationMethod(ctx.Request.Method) {
		ci.Cache.InvalidatePrefix("GET:/api/todos")
		ci.Cache.InvalidatePrefix("HEAD:/api/todos")
	}

	if isAPI && meta.reqCC.OnlyIfCached {
		key := buildCacheKey(ctx)
		if snap, hit := ci.Cache.Get(key); hit {
			now := time.Now().Unix()
			age := int64(0)
			if now > snap.StoredAt {
				age = now - snap.StoredAt
			}
			res.SetStatus(200, "OK")
			if snap.ContentType != "" {
				res.SetHeader("Content-Type", snap.ContentType)
			}
			if snap.CacheControl != "" {
				res.SetHeader("Cache-Control", snap.CacheControl)
			}
			if snap.ETag != "" {
				res.SetHeader("ETag", snap.ETag)
			}
			if snap.LastModified != "" {
				res.SetHeader("Last-Modified", snap.LastModified)
			}
			if snap.Vary != "" {
				res.SetHeader("Vary", snap.Vary)
			}
			res.SetHeader("Age", strconv.FormatInt(age, 10))
			// SWR (RFC 5861): serve the stale copy now, refresh in
			// the background — only strictly inside
			// (max_age, max_age+swr]; age <= max_age stays a plain
			// HIT, and dedup/full-queue make schedule a safe no-op
			// (the tag stays HIT when nothing was queued, as in C).
			xCache := "HIT"
			if age > int64(snap.MaxAgeSec) && age <= int64(snap.MaxAgeSec)+int64(snap.SwrSec) {
				if ci.Cache.ScheduleRefresh(key) {
					xCache = "STALE-REVALIDATING"
				}
			}
			res.SetHeader("X-Cache", xCache)
			body := snap.Body
			ct := snap.ContentType
			res.SetBody(ct, body)
			meta.servedFromLRU = true
			return false
		}

		res.SetHeader("Cache-Control", "no-store")
		res.SetHeader("X-Cache", "MISS")
		res.SetJSON(504, `{"error":"Gateway Timeout: only-if-cached miss"}`)
		res.SetStatus(504, "Gateway Timeout")
		return false
	}

	if safeRead && ctx.Request.Path == "/api/todos" && ci.Store != nil {
		meta.lastModified = ci.Store.MaxTimestamp(context.Background())
		meta.hasLastModified = meta.lastModified > 0
		meta.swrSec = 30
	} else if safeRead && isSingleTodoPath(ctx.Request.Path) {
		meta.swrSec = 15
	}
	return true
}

// CacheAfter is the cache after-hook (C cache_after): applies the
// route-aware Cache-Control policy, Last-Modified, and the weak
// FNV-1a ETag to GET/HEAD 200s, stores cacheable todo 200s in the
// LRU (tagged X-Cache: MISS), and converts matching conditionals to
// 304. Request no-cache/no-store/max-age=0 suppress 304 entirely
// (validators still emitted); a present If-None-Match decides alone
// (weak comparison, `*`, comma lists — even empty/non-matching);
// absent it, If-Modified-Since (IMF-fixdate, lm <= ims) decides;
// malformed IMS is ignored. 304s are empty and non-chunked and
// preserve ETag/Last-Modified/Cache-Control/Vary. C frees the meta
// on every path; Go's per-request context is garbage-collected, so
// the equivalent is simply not retaining it past dispatch.
func (ci *CacheInterceptor) CacheAfter(ctx *core.Context, res *core.Response) {
	meta, _ := ctx.Attrs[1].(*cacheMeta)

	// only-if-cached HIT: CacheBefore already built the full 200
	// from the snapshot (Age/X-Cache included). Preserve verbatim:
	// re-tagging would clobber Cache-Control, and re-storing would
	// reset StoredAt (Age would never advance).
	if meta != nil && meta.servedFromLRU {
		return
	}

	safeRead := isSafeReadMethod(ctx.Request.Method)
	isAPI := strings.HasPrefix(ctx.Request.Path, "/api/")

	if !isAPI {
		if safeRead && res.StatusCode == 200 && !res.Sent {
			// C sets this on the response object for static 200s;
			// direct static sends bypass res (already written), so
			// in practice it lands on the dispatcher's later 404
			// fallthrough (status 404 != 200 — never). Go mirrors
			// the object write; the wire observation is identical:
			// static sends carry no Cache-Control (see §9).
			res.SetHeader("Cache-Control", "public, max-age=3600")
		}
		return
	}

	if !safeRead {
		res.SetHeader("Cache-Control", "no-store")
		return
	}

	if res.StatusCode != 200 {
		if res.StatusCode >= 400 {
			res.SetHeader("Cache-Control", "no-store")
		}
		return
	}

	// 504 from the only-if-cached short-circuit already returned
	// above (status != 200); this guard keeps that contract explicit
	// if a 504 ever reaches the 200 path (C has the identical guard).
	if res.StatusCode == 504 {
		return
	}

	path := ctx.Request.Path
	switch {
	case path == "/api/todos":
		swr := 30
		if meta != nil {
			swr = meta.swrSec
		}
		res.SetHeader("Cache-Control",
			fmt.Sprintf("public, max-age=0, must-revalidate, stale-while-revalidate=%d", swr))
	case isSingleTodoPath(path):
		swr := 15
		if meta != nil {
			swr = meta.swrSec
		}
		res.SetHeader("Cache-Control",
			fmt.Sprintf("private, max-age=5, must-revalidate, stale-while-revalidate=%d", swr))
	default:
		res.SetHeader("Cache-Control", "no-cache")
	}

	// Last-Modified: list from the collection snapshot; single from
	// the entity body (JSON numeric field — text/plain bodies don't
	// JSON-parse, so no header there, exactly as in C).
	var lm int64
	if meta != nil && meta.hasLastModified {
		lm = meta.lastModified
	} else if isSingleTodoPath(path) && len(res.Body) > 0 {
		lm = todoLastModifiedFromBody(res.Body)
	}
	if lm > 0 {
		res.SetHeader("Last-Modified", formatHTTPDate(lm))
	}

	ct := res.Header("Content-Type")
	vary := res.Header("Vary")
	lastMod := res.Header("Last-Modified")
	etag := computeETag(res.Body, ct, vary, lastMod)
	res.SetHeader("ETag", etag)

	var reqCC *reqCacheControl
	if meta != nil {
		reqCC = &meta.reqCC
	}

	// Store cacheable todo 200s (final negotiated body — Put
	// deep-copies). Skipped for request no-store and served-from-LRU
	// (handled above). Stored BEFORE any 304 conversion so the
	// snapshot holds the full 200 body/validators; X-Cache: MISS
	// marks origin-served.
	if (meta == nil || !meta.servedFromLRU) &&
		(reqCC == nil || !reqCC.NoStore) &&
		isTodoCacheablePath(path) {
		maxAge := 5
		if path == "/api/todos" {
			maxAge = 0
		}
		swr := 30
		if meta != nil {
			swr = meta.swrSec
		}
		ci.Cache.Put(buildCacheKey(ctx), core.Snapshot{
			ContentType:  ct,
			CacheControl: res.Header("Cache-Control"),
			ETag:         etag,
			LastModified: lastMod,
			Vary:         vary,
			Body:         res.Body,
			StoredAt:     time.Now().Unix(),
			MaxAgeSec:    maxAge,
			SwrSec:       swr,
		})
		res.SetHeader("X-Cache", "MISS")
	}

	is304 := false
	if !reqCC.blocks304() {
		if inm, present := ctx.Request.HeaderValue("If-None-Match"); present {
			// If-None-Match present (even empty/non-matching):
			// If-Modified-Since is ignored entirely (RFC 9110 §13).
			is304 = ifNoneMatchMatches(inm, etag)
		} else if lm > 0 {
			if imsHdr, ok := ctx.Request.HeaderValue("If-Modified-Since"); ok {
				if imsTs, parsed := parseHTTPDate(imsHdr); parsed && lm <= imsTs {
					is304 = true
				}
			}
		}
	}

	if is304 {
		applyNotModified(res)
	}
}

// todoLastModifiedFromBody extracts last_modified_timestamp from a
// JSON entity body (C cache_after's single-todo branch: json_parse,
// object check, numeric field). Unparseable bodies (incl. transcoded
// text/plain) yield 0 — no Last-Modified header.
func todoLastModifiedFromBody(body []byte) int64 {
	var obj struct {
		LastModifiedTimestamp *int64 `json:"last_modified_timestamp"`
	}
	if err := json.Unmarshal(body, &obj); err != nil || obj.LastModifiedTimestamp == nil {
		return 0
	}
	return *obj.LastModifiedTimestamp
}
