//! Interceptors (Chain of Responsibility) — port of
//! `src/business/interceptors.{c,h}`.
//!
//! Registered by `main.rs` in C order:
//! 1. `request-logger` — before: stamp start time (attrs[0]);
//!    after: print `[ip] METHOD path -> status (N us)`.
//! 2. `cache` — before: parse request `Cache-Control`, snapshot
//!    the list max timestamp + SWR window, mutation-invalidate the
//!    LRU, short-circuit `only-if-cached` (HIT/504). After:
//!    route-aware `Cache-Control`/`Last-Modified`, weak FNV-1a
//!    ETag, `If-None-Match`/`If-Modified-Since` → 304, LRU store.
//! 3. `content-negotiation` — before: negotiate `Accept` into
//!    `ctx.accept_media` for `/api/` paths; unsupported → 406
//!    short-circuit; supported → `Vary: Accept`. After: transcode
//!    the JSON body to plain text when plain was negotiated.
//! 4. `common-headers` — before: `X-Framework: FromScratchC-REST/1.0`.
//!
//! Afters run in reverse, so `cache`'s after sees the FINAL
//! transcoded body (C parity: cache is registered BEFORE
//! negotiation precisely so its validator/store describe the
//! negotiated representation).
//!
//! Because dispatch already wrote static-file responses to the
//! socket (`res.sent`), every after-hook first checks `res.sent`
//! and no-ops — except the logger, which still logs the line C
//! logged (with the served status instead of C's `0` sentinel; see
//! docs/09). The logger's start stamp is stored in `ctx.attrs[0]`
//! as a `Box<Instant>` leaked pointer, mirroring C's
//! `malloc`'d `timeval*` in `attrs[0]` (freed in the after-hook;
//! here reclaimed with `Box::from_raw` — the one documented
//! `unsafe` pointer-word pattern in the crate, C-shaped).
//!
//! The process-wide LRU (`g_lru` in C) is an `Arc<LruCache>`
//! installed by `main.rs` through the typed [`AppState`] bundle
//! downcast from `Context::state`; tests that never install it
//! lazily fall back to a per-process static (C's lazy-init safety
//! net, `cache_lru()`).

use std::sync::Arc;
use std::time::Instant;

use serde_json::Value;

use crate::core::http::Response;
use crate::core::lru_cache::{EntrySnapshot, LruCache, now_unix_seconds};
use crate::core::plain::{civil_from_days, json_to_plain_text};
use crate::core::rest::{CacheMeta, Context, MediaType, ReqCacheControl, negotiate_accept};

use super::db::{TodoFilter, TodoStore};
use super::todo_handlers::envelope;

/// Exact 406 body from C `content_negotiation_before`.
pub const NOT_ACCEPTABLE_BODY: &str =
    "406 Not Acceptable: supported types are application/json and text/plain\n";

/// `X-Framework` value from C `headers_before`.
pub const FRAMEWORK_HEADER_VALUE: &str = "FromScratchC-REST/1.0";

/// Route-aware Cache-Control strings (C `cache_after`).
pub const LIST_CACHE_CONTROL: &str =
    "public, max-age=0, must-revalidate, stale-while-revalidate=30";
/// Single-todo Cache-Control (C `cache_after`).
pub const SINGLE_CACHE_CONTROL: &str =
    "private, max-age=5, must-revalidate, stale-while-revalidate=15";
/// Static-branch Cache-Control (set on the response object; direct
/// static sends bypass it — C wire behaviour, see docs/09).
pub const STATIC_CACHE_CONTROL: &str = "public, max-age=3600";

/// Shared app bundle handed to hooks via `Context::state` (the
/// Rust analogue of C's per-link `user_data` + the process-wide
/// `g_lru`): the todo store plus the LRU response cache. Installed
/// by `main.rs` (`App::set_state`); the refresh callback closes
/// over the store clone exactly like C's `todo_cache_refresh`
/// reading the global handle.
pub struct AppState {
    pub store: Arc<TodoStore>,
    pub cache: Arc<LruCache>,
}

impl AppState {
    /// Build the bundle and start the SWR refresh pool (4
    /// workers / 64-deep ring, C `cache_lru_enable_pool`).
    /// Pool failure is non-fatal (only-if-cached still serves
    /// HIT/MISS without refresh) — the caller warns, C-style.
    pub fn new(store: Arc<TodoStore>) -> AppState {
        let cache = Arc::new(LruCache::new(256));
        let state = AppState { store, cache };
        state.enable_pool();
        state
    }

    /// Start the SWR pool on this state's cache; returns false if
    /// it could not start (no workers/double-enable).
    pub fn enable_pool(&self) -> bool {
        let store = Arc::clone(&self.store);
        self.cache.enable_refresh_pool(
            4,
            64,
            Arc::new(move |key: &str| todo_cache_refresh(&store, key)),
        )
    }
}

/// Process-wide fallback cache for tests that never install
/// `AppState` (C `cache_lru()` lazy-init safety net). Main wiring
/// always installs a per-app cache via `AppState`.
static FALLBACK_CACHE: std::sync::OnceLock<Arc<LruCache>> = std::sync::OnceLock::new();

fn fallback_cache() -> Arc<LruCache> {
    FALLBACK_CACHE
        .get_or_init(|| Arc::new(LruCache::new(256)))
        .clone()
}

/// Resolve the per-request cache: the installed `AppState`'s, else
/// the process-wide fallback (C `cache_lru()`).
fn request_cache(ctx: &Context) -> Arc<LruCache> {
    ctx.state_as::<AppState>()
        .map(|s| Arc::clone(&s.cache))
        .unwrap_or_else(fallback_cache)
}

/// Resolve the per-request store (refresh/delegation only;
/// handlers resolve their own via `state_as::<TodoStore>` paths).
fn request_store(ctx: &Context) -> Option<Arc<TodoStore>> {
    if let Some(s) = ctx.state_as::<AppState>() {
        return Some(Arc::clone(&s.store));
    }
    ctx.state_as::<TodoStore>().map(|s| {
        // SAFETY-free: TodoStore is Clone (Arc inside). Wrapping a
        // clone in a fresh Arc keeps the same shared connection.
        Arc::new(s.clone())
    })
}

/// True iff the path is under `/api/` (C `strncmp(path, "/api/", 5)`).
pub fn is_api_path(path: &str) -> bool {
    path.starts_with("/api/")
}

/// Seeded FNV-1a 64 over `data` (C `fnv1a_64`): xor-then-multiply
/// per byte from the offset basis when `seed == 0`; chaining the
/// previous result as `seed` hashes more input without
/// concatenating buffers (here: body → Content-Type → Vary →
/// Last-Modified). A weak validator needs stability for one
/// representation, not security — dependency-free and fast.
pub fn fnv1a_64(data: &[u8], seed: u64) -> u64 {
    let mut h = if seed != 0 {
        seed
    } else {
        14695981039346656037
    };
    for &b in data {
        h ^= u64::from(b);
        h = h.wrapping_mul(1099511628211);
    }
    h
}

/// Chained weak ETag (C `cache_after`'s hash chain): body →
/// Content-Type → Vary → Last-Modified (each only when present),
/// formatted `W/"<16 hex>"`.
pub fn compute_etag(
    body: &[u8],
    content_type: Option<&str>,
    vary: Option<&str>,
    last_modified: Option<&str>,
) -> String {
    let mut h = fnv1a_64(body, 0);
    if let Some(ct) = content_type {
        h = fnv1a_64(ct.as_bytes(), h);
    }
    if let Some(v) = vary {
        h = fnv1a_64(v.as_bytes(), h);
    }
    if let Some(lm) = last_modified {
        h = fnv1a_64(lm.as_bytes(), h);
    }
    format!("W/\"{h:016x}\"")
}

/// Normalize one entity-tag token for weak comparison (C
/// `normalize_etag_token`): trim SP/HTAB, drop leading `W/` and
/// surrounding double quotes, so `W/"abc"`, `"abc"`, `W/ abc`,
/// and `abc` all compare equal (RFC 9110 weak comparison).
pub fn normalize_etag_token(tok: &str) -> String {
    let mut s = tok.trim_matches(|c| c == ' ' || c == '\t');
    if let Some(rest) = s.strip_prefix("W/") {
        s = rest;
    }
    s = s.trim_matches(|c| c == ' ' || c == '\t');
    if s.len() >= 2 && s.starts_with('"') && s.ends_with('"') {
        s = &s[1..s.len() - 1];
    }
    s.to_string()
}

/// Test an `If-None-Match` header against the current validator
/// (C `if_none_match_matches`): comma-separated entity-tag list
/// (commas inside double quotes do not split), weak comparison,
/// `*` wildcard matches. Safe here because the cache after-hook
/// only calls it for GET/HEAD.
pub fn if_none_match_matches(header: &str, current_etag: &str) -> bool {
    if header.is_empty() {
        return false;
    }
    let current = normalize_etag_token(current_etag);
    let mut in_quotes = false;
    let mut start = 0usize;
    let mut i = 0usize;
    // Manual scan mirroring C's byte walk (escape-aware quote fold).
    let bytes = header.as_bytes();
    let mut result = false;
    while i < bytes.len() {
        let b = bytes[i];
        if b == b'"' && (i == start || bytes[i - 1] != b'\\') {
            in_quotes = !in_quotes;
        }
        if b == b',' && !in_quotes {
            let tok = &header[start..i];
            let norm = normalize_etag_token(tok);
            if norm == "*" || norm == current {
                result = true;
                break;
            }
            start = i + 1;
        }
        i += 1;
    }
    if !result {
        // Final token (no trailing comma).
        let tok = &header[start..];
        let norm = normalize_etag_token(tok);
        if norm == "*" || norm == current {
            result = true;
        }
    }
    result
}

const WEEKDAYS: [&str; 7] = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"];
const MONTHS: [&str; 12] = [
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
];

/// Format unix seconds as an IMF-fixdate (C `format_http_date`):
/// `Wed, 21 Oct 2015 07:28:00 GMT`. Non-positive timestamps clamp
/// to the epoch. UTC conversion is arithmetic (`civil_from_days`,
/// same Hinnant math as the plain-text due formatter) — no TZ.
pub fn format_http_date(ts: i64) -> String {
    let t = if ts > 0 { ts } else { 0 };
    let days = t.div_euclid(86_400);
    let secs = t.rem_euclid(86_400);
    let (year, month, day) = civil_from_days(days);
    // 1970-01-01 was a Thursday (index 4 with Sun=0).
    let weekday = WEEKDAYS[((days + 4).rem_euclid(7)) as usize];
    format!(
        "{weekday}, {day:02} {} {year:04} {:02}:{:02}:{:02} GMT",
        MONTHS[(month - 1) as usize],
        secs / 3600,
        (secs % 3600) / 60,
        secs % 60
    )
}

/// Month index (0-11) for a 3-letter abbreviation, or -1
/// (C `month_from_abbr`, case-sensitive).
fn month_from_abbr(s: &str) -> i64 {
    MONTHS
        .iter()
        .position(|&m| m == s)
        .map(|i| i as i64)
        .unwrap_or(-1)
}

/// Gregorian leap-year test (C `is_leap_year`).
fn is_leap_year(year: i64) -> bool {
    (year % 4 == 0 && year % 100 != 0) || year % 400 == 0
}

/// Broken-down UTC → unix seconds by manual epoch arithmetic
/// (C `portable_timegm`): avoids `timegm()` (absent from strict
/// C23) and TZ mutation in a multithreaded server. Returns -1
/// for pre-1970/invalid input.
fn portable_timegm(year: i64, month: i64, day: i64, hour: i64, min: i64, sec: i64) -> i64 {
    const MDAYS: [i64; 12] = [31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
    if year < 1970 || !(0..=11).contains(&month) {
        return -1;
    }
    let mut days: i64 = 0;
    for y in 1970..year {
        days += if is_leap_year(y) { 366 } else { 365 };
    }
    for m in 0..month {
        days += MDAYS[m as usize];
        if m == 1 && is_leap_year(year) {
            days += 1;
        }
    }
    days += day - 1;
    days * 86_400 + hour * 3600 + min * 60 + sec
}

/// Parse an IMF-fixdate into unix seconds (C `parse_http_date`):
/// accepts exactly the sender format RFC 9110 requires recipients
/// to parse (`Sun, 06 Nov 1994 08:49:37 GMT`, trailing `UTC` also
/// accepted; obsolete RFC 850/asctime forms rejected). Malformed
/// dates return `None` — callers ignore them (200), never error.
/// Field ranges validated (`sec == 60` leap second folds over).
pub fn parse_http_date(hdr: Option<&str>) -> Option<i64> {
    let hdr = hdr?;
    let s = hdr.trim_matches(|c| c == ' ' || c == '\t');
    if s.is_empty() {
        return None;
    }
    // C sscanf("%7[^,], %d %7s %d %d:%d:%d %7s"): weekday up to the
    // comma, then day, month-abbr, year, hh:mm:ss, tz token.
    let comma = s.find(',')?;
    let wkday = &s[..comma];
    if wkday.is_empty() || wkday.len() > 7 {
        return None;
    }
    let rest = s[comma + 1..].trim_start_matches([' ', '\t']);
    let mut parts = rest.split_whitespace();
    let day: i64 = parts.next()?.parse().ok()?;
    let mon_str = parts.next()?;
    let year: i64 = parts.next()?.parse().ok()?;
    let hms = parts.next()?;
    let tz = parts.next()?;
    if tz != "GMT" && tz != "UTC" {
        return None;
    }
    let mon = month_from_abbr(mon_str);
    if mon < 0 {
        return None;
    }
    let mut hms_parts = hms.split(':');
    let hour: i64 = hms_parts.next()?.parse().ok()?;
    let min: i64 = hms_parts.next()?.parse().ok()?;
    let sec: i64 = hms_parts.next()?.parse().ok()?;
    if hms_parts.next().is_some() {
        return None;
    }
    if !(1..=31).contains(&day)
        || !(0..=23).contains(&hour)
        || !(0..=59).contains(&min)
        || !(0..=60).contains(&sec)
    {
        return None;
    }
    let ts = portable_timegm(year, mon, day, hour, min, sec);
    if ts < 0 { None } else { Some(ts) }
}

/// Trim SP/HTAB both ends (C `trim_cc_token`).
fn trim_cc_token(s: &str) -> &str {
    s.trim_matches(|c| c == ' ' || c == '\t')
}

/// Parse a request `Cache-Control` header into directives (C
/// `parse_req_cache_control`): comma tokens, case-insensitive
/// names, optional `=value` with optional quoted-string value.
/// Recognized: `no-cache`, `no-store`, `only-if-cached` flags;
/// `max-age=<n>` / `max-stale[=<n>]` (negative/overflow/
/// non-numeric ignored; bare `max-stale` = has with value 0).
/// Everything else ignored. Absent header → all-default.
pub fn parse_req_cache_control(hdr: Option<&str>) -> ReqCacheControl {
    let mut out = ReqCacheControl::default();
    let Some(hdr) = hdr else { return out };
    if hdr.is_empty() {
        return out;
    }
    for tok in hdr.split(',') {
        let t = trim_cc_token(tok);
        if t.is_empty() {
            continue;
        }
        if let Some(eq) = t.find('=') {
            let name = trim_cc_token(&t[..eq]);
            let mut val = trim_cc_token(&t[eq + 1..]);
            if val.starts_with('"') {
                val = &val[1..];
                if let Some(stripped) = val.strip_suffix('"') {
                    val = stripped;
                }
            }
            if name.eq_ignore_ascii_case("max-age") && !val.is_empty() {
                if let Ok(v) = val.parse::<i64>()
                    && v >= 0
                {
                    out.has_max_age = true;
                    out.max_age = v;
                }
            } else if name.eq_ignore_ascii_case("max-stale") {
                out.has_max_stale = true;
                if !val.is_empty()
                    && let Ok(v) = val.parse::<i64>()
                    && v >= 0
                {
                    out.max_stale = v;
                }
            }
        } else if t.eq_ignore_ascii_case("no-cache") {
            out.no_cache = true;
        } else if t.eq_ignore_ascii_case("no-store") {
            out.no_store = true;
        } else if t.eq_ignore_ascii_case("only-if-cached") {
            out.only_if_cached = true;
        } else if t.eq_ignore_ascii_case("max-stale") {
            out.has_max_stale = true;
        }
    }
    out
}

/// True iff `path` is `/api/todos/<one segment>` (C
/// `is_single_todo_get_path`).
pub fn is_single_todo_get_path(path: &str) -> bool {
    let Some(id_part) = path.strip_prefix("/api/todos/") else {
        return false;
    };
    !id_part.is_empty() && !id_part.contains('/')
}

/// True iff `m` is a state-changing method (C `is_mutation_method`).
fn is_mutation_method(m: &str) -> bool {
    matches!(m, "POST" | "PUT" | "PATCH" | "DELETE")
}

/// Build the LRU key `METHOD:path:media` for a request (C
/// `build_cache_key`): HEAD normalizes to GET; media is always
/// negotiated fresh from the raw `Accept` header so before/after
/// keys agree (before runs before negotiation; after runs after).
pub fn build_cache_key(ctx: &Context) -> String {
    let method = if ctx.request.method == "HEAD" {
        "GET"
    } else {
        ctx.request.method.as_str()
    };
    let media = negotiate_accept(ctx.request.header("Accept"));
    format!("{method}:{}:{}", ctx.request.path, media.code())
}

/// Convert a response in place to 304 Not Modified (C
/// `apply_not_modified`): empty non-chunked body so the sender
/// emits `Content-Length: 0`; ETag/Last-Modified/Cache-Control/
/// Vary already on `res` are preserved.
fn apply_not_modified(res: &mut Response) {
    res.set_status(304, "Not Modified");
    res.body.clear();
    res.chunked = false;
}

/// Request-logger before-hook: stamp the start time into attrs[0].
/// Returns true (never short-circuits). C: `log_before`.
pub fn log_before(ctx: &mut Context, _res: &mut Response) -> bool {
    // WHY unsafe is *not* needed here: we store the Instant by value
    // into a Box and keep its address as a usize word — the pointer
    // is valid until log_after reclaims it (same request scope).
    let boxed = Box::new(Instant::now());
    let word = Box::into_raw(boxed) as usize;
    if ctx.attrs.is_empty() {
        ctx.attrs.push(word);
    } else {
        ctx.attrs[0] = word;
    }
    true
}

/// Request-logger after-hook: print `[ip] METHOD path -> status (N us)`.
/// C: `log_after`. Runs even for static-served responses (res.sent),
/// logging the actual status (200 for files) instead of C's `0`.
pub fn log_after(ctx: &mut Context, res: &mut Response) {
    let mut elapsed_us: u128 = 0;
    if !ctx.attrs.is_empty() && ctx.attrs[0] != 0 {
        // SAFETY: attrs[0] was written by log_before in this same
        // dispatch as a Box<Instant> raw pointer; reclaiming it here
        // exactly once mirrors C's free(start). No other code holds
        // a aliasing reference at this point.
        let boxed = unsafe { Box::from_raw(ctx.attrs[0] as *mut Instant) };
        elapsed_us = boxed.elapsed().as_micros();
        ctx.attrs[0] = 0;
    }
    let status = if res.sent && res.status_code == 0 {
        200
    } else {
        res.status_code
    };
    println!(
        "[{}] {} {} -> {} ({} us)",
        ctx.request.client_ip, ctx.request.method, ctx.request.path, status, elapsed_us
    );
}

/// Content-negotiation before-hook (`/api/` routes only).
/// C: `content_negotiation_before`. Unsupported → 406 + false.
pub fn content_negotiation_before(ctx: &mut Context, res: &mut Response) -> bool {
    if !is_api_path(&ctx.request.path) {
        ctx.accept_media = MediaType::Json;
        return true;
    }
    let accept = ctx.request.header("Accept").map(str::to_string);
    let media = negotiate_accept(accept.as_deref());
    ctx.accept_media = media;
    if media == MediaType::Unsupported {
        res.set_status(406, "Not Acceptable");
        res.set_body(
            Some("text/plain; charset=utf-8"),
            NOT_ACCEPTABLE_BODY.as_bytes(),
        );
        // C sets Vary via the after-hook path too (406 responses
        // carry it — see test_http11_server.sh); set it here so the
        // short-circuited response keeps it.
        res.set_header("Vary", "Accept");
        return false;
    }
    res.set_header("Vary", "Accept");
    true
}

/// Content-negotiation after-hook: transcode JSON → plain text when
/// text/plain was negotiated for an `/api/` request. No-ops when the
/// response was already sent statically. C: `content_negotiation_after`.
pub fn content_negotiation_after(ctx: &mut Context, res: &mut Response) {
    if res.sent {
        return;
    }
    if !is_api_path(&ctx.request.path) {
        return;
    }
    if ctx.accept_media != MediaType::TextPlain {
        return;
    }
    let json = String::from_utf8_lossy(&res.body).into_owned();
    let plain = json_to_plain_text(&json);
    res.set_body(Some("text/plain; charset=utf-8"), plain.as_bytes());
}

/// Common-headers before-hook: set `X-Framework`. Always true.
/// C: `headers_before`.
pub fn headers_before(_ctx: &mut Context, res: &mut Response) -> bool {
    res.set_header("X-Framework", FRAMEWORK_HEADER_VALUE);
    true
}

/// Cache before-hook (C `cache_before`): parse request directives,
/// snapshot collection max timestamp + SWR window into
/// `ctx.cache_meta`, mutation-invalidate the LRU before dispatch,
/// and short-circuit `only-if-cached` against the LRU (HIT serves
/// the stored 200 + `Age` + `X-Cache`; MISS answers 504 +
/// `no-store` + `X-Cache: MISS`). Returned-false responses are
/// preserved verbatim by `cache_after` (executed afters).
pub fn cache_before(ctx: &mut Context, res: &mut Response) -> bool {
    let mut meta = CacheMeta {
        req_cc: parse_req_cache_control(ctx.request.header("Cache-Control")),
        ..Default::default()
    };

    let is_api = is_api_path(&ctx.request.path);
    let is_safe_read = matches!(ctx.request.method.as_str(), "GET" | "HEAD");
    let cache = request_cache(ctx);

    if is_api && is_mutation_method(&ctx.request.method) {
        cache.invalidate_prefix("GET:/api/todos");
        cache.invalidate_prefix("HEAD:/api/todos");
    }

    if is_api && meta.req_cc.only_if_cached {
        let key = build_cache_key(ctx);
        if let Some(snap) = cache.get(&key) {
            let now = now_unix_seconds();
            let age = if now > snap.stored_at {
                now - snap.stored_at
            } else {
                0
            };
            res.set_status(200, "OK");
            if let Some(ct) = &snap.content_type {
                res.set_header("Content-Type", ct);
            }
            if let Some(cc) = &snap.cache_control {
                res.set_header("Cache-Control", cc);
            }
            if let Some(etag) = &snap.etag {
                res.set_header("ETag", etag);
            }
            if let Some(lm) = &snap.last_modified {
                res.set_header("Last-Modified", lm);
            }
            if let Some(vary) = &snap.vary {
                res.set_header("Vary", vary);
            }
            res.set_header("Age", &age.to_string());
            // SWR (RFC 5861): serve the stale copy now, refresh in
            // the background — only strictly inside
            // (max_age, max_age+swr]; dedup/full-queue make
            // schedule a safe no-op (plain HIT then).
            let x_cache = if age > snap.max_age_sec
                && age <= snap.max_age_sec + snap.swr_sec
                && cache.schedule_refresh(&key)
            {
                "STALE-REVALIDATING"
            } else {
                "HIT"
            };
            res.set_header("X-Cache", x_cache);
            res.set_body(snap.content_type.as_deref(), &snap.body);
            meta.served_from_lru = true;
            ctx.cache_meta = Some(meta);
            return false;
        }
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Cache", "MISS");
        res.set_json(504, "{\"error\":\"Gateway Timeout: only-if-cached miss\"}");
        res.set_status(504, "Gateway Timeout");
        ctx.cache_meta = Some(meta);
        return false;
    }

    if is_safe_read && ctx.request.path == "/api/todos" {
        if let Some(store) = request_store(ctx) {
            meta.last_modified = store.max_timestamp();
        }
        meta.has_last_modified = meta.last_modified > 0;
        meta.swr_sec = 30;
    } else if is_safe_read && is_single_todo_get_path(&ctx.request.path) {
        meta.swr_sec = 15;
    }
    ctx.cache_meta = Some(meta);
    true
}

/// Cache after-hook (C `cache_after`): route-aware
/// Cache-Control + Last-Modified, weak ETag, conditional 304,
/// LRU store — all on the FINAL (post-negotiation) body, since
/// this link is registered before content-negotiation (afters run
/// in reverse). See the C doc comment for the precedence rules;
/// mirrored exactly here.
pub fn cache_after(ctx: &mut Context, res: &mut Response) {
    // NOTE consumed below via take() so the meta is always
    // released (C frees attrs[1] on every path).
    let meta = ctx.cache_meta.take();
    let meta = meta.unwrap_or_default();

    // only-if-cached HIT: cache_before already built the full 200
    // from the snapshot (Age/X-Cache included). Preserve verbatim:
    // re-tagging would clobber Cache-Control, and re-storing would
    // reset stored_at (Age would never advance).
    if meta.served_from_lru {
        return;
    }
    // Static fallback already sent the response directly (C's
    // status_code=0 sentinel): static sends bypass after-hooks on
    // the wire — the header set below lands only on the dispatcher's
    // later response object, never on the file bytes (documented
    // C behaviour, docs/09).
    if res.sent {
        return;
    }

    let is_safe_read = matches!(ctx.request.method.as_str(), "GET" | "HEAD");
    let is_api = is_api_path(&ctx.request.path);

    if !is_api {
        if is_safe_read && res.status_code == 200 {
            res.set_header("Cache-Control", STATIC_CACHE_CONTROL);
        }
        return;
    }
    if !is_safe_read {
        res.set_header("Cache-Control", "no-store");
        return;
    }
    if res.status_code != 200 {
        if res.status_code >= 400 {
            res.set_header("Cache-Control", "no-store");
        }
        return;
    }

    // Route policy (C cache_after strings verbatim).
    if ctx.request.path == "/api/todos" {
        let swr = if meta.swr_sec != 0 { meta.swr_sec } else { 30 };
        res.set_header(
            "Cache-Control",
            &format!("public, max-age=0, must-revalidate, stale-while-revalidate={swr}"),
        );
    } else if is_single_todo_get_path(&ctx.request.path) {
        let swr = if meta.swr_sec != 0 { meta.swr_sec } else { 15 };
        res.set_header(
            "Cache-Control",
            &format!("private, max-age=5, must-revalidate, stale-while-revalidate={swr}"),
        );
    } else {
        res.set_header("Cache-Control", "no-cache");
    }

    // Last-Modified: collection meta (list) or the body's
    // `last_modified_timestamp` (single JSON). The single body
    // here is post-negotiation: JSON still carries the numeric
    // field; text/plain carries it as a line serde rejects → none
    // (C parity).
    let mut lm: i64 = 0;
    if meta.has_last_modified {
        lm = meta.last_modified;
    } else if is_single_todo_get_path(&ctx.request.path)
        && !res.body.is_empty()
        && let Ok(root) = serde_json::from_slice::<Value>(&res.body)
        && root.is_object()
        && let Some(ts) = root.get("last_modified_timestamp").and_then(Value::as_i64)
    {
        lm = ts;
    }
    if lm > 0 {
        let date = format_http_date(lm);
        res.set_header("Last-Modified", &date);
    }

    let ct = res.header("Content-Type").map(str::to_string);
    let vary = res.header("Vary").map(str::to_string);
    let last_mod = res.header("Last-Modified").map(str::to_string);
    let etag = compute_etag(
        &res.body,
        ct.as_deref(),
        vary.as_deref(),
        last_mod.as_deref(),
    );
    res.set_header("ETag", &etag);

    // Store cacheable todo 200s (final negotiated body) BEFORE any
    // 304 conversion so the snapshot holds the full 200 body and
    // validators; skipped for request no-store / served-from-LRU.
    // Origin-served stores are tagged X-Cache: MISS.
    let is_todo_route =
        ctx.request.path == "/api/todos" || is_single_todo_get_path(&ctx.request.path);
    if is_todo_route && !meta.req_cc.no_store {
        let snap = EntrySnapshot {
            content_type: ct.clone(),
            cache_control: res.header("Cache-Control").map(str::to_string),
            etag: Some(etag.clone()),
            last_modified: last_mod.clone(),
            vary: vary.clone(),
            body: res.body.clone(),
            stored_at: now_unix_seconds(),
            max_age_sec: if ctx.request.path == "/api/todos" {
                0
            } else {
                5
            },
            swr_sec: meta.swr_sec,
        };
        let key = build_cache_key(ctx);
        request_cache(ctx).put(&key, &snap);
        res.set_header("X-Cache", "MISS");
    }

    // Conditional evaluation (RFC 9110 §13, gated by RFC 9111 §5.2
    // request directives): a present If-None-Match (even empty /
    // non-matching) decides alone; only its absence falls back to
    // If-Modified-Since. See C cache_after doc comment.
    let mut is_304 = false;
    if !meta.req_cc.blocks_304() {
        if let Some(inm) = ctx.request.header("If-None-Match") {
            let inm = inm.to_string();
            is_304 = if_none_match_matches(&inm, &etag);
        } else if lm > 0
            && let Some(ims_ts) = parse_http_date(ctx.request.header("If-Modified-Since"))
            && lm <= ims_ts
        {
            is_304 = true;
        }
    }
    if is_304 {
        apply_not_modified(res);
    }
}

/// SWR refresh callback (C `todo_cache_refresh`): rebuild a todo
/// snapshot from SQLite on a pool worker thread, byte-identical
/// to the origin: list envelope via `list_page` + the same
/// envelope format as the handler, single entity via the same
/// serde shape, text/plain transcoding, same ETag chain
/// (body → Content-Type → Vary → Last-Modified), same
/// Cache-Control/max-age/SWR per route.
pub fn todo_cache_refresh(store: &TodoStore, key: &str) -> Option<EntrySnapshot> {
    // Parse "METHOD:PATH:MEDIA" (path contains no ':' itself).
    let colon1 = key.find(':')?;
    let method = &key[..colon1];
    let right = &key[colon1 + 1..];
    let colon2 = right.rfind(':')?;
    let path = &right[..colon2];
    let media_code: i32 = right[colon2 + 1..].parse().ok()?;

    if method != "GET" && method != "HEAD" {
        return None;
    }
    let media = match media_code {
        0 => MediaType::Json,
        1 => MediaType::TextPlain,
        _ => return None,
    };

    let (json_body, lm, max_age, swr, cc): (String, i64, i64, i64, &str) = if path == "/api/todos" {
        // Envelope-faithful: same unfiltered page + envelope as
        // handle_list_todos (a bare array would never match).
        let filt = TodoFilter::default();
        let page = store.list_page(&filt).ok()?;
        let env = envelope(&page);
        let text = serde_json::to_string(&env).ok()?;
        (text, store.max_timestamp(), 0, 30, LIST_CACHE_CONTROL)
    } else if is_single_todo_get_path(path) {
        let id: i64 = path[11..].parse().ok()?;
        let todo = store.get(id).ok()?;
        let lm = todo.last_modified_timestamp;
        let text = serde_json::to_string(&todo).ok()?;
        (text, lm, 5, 15, SINGLE_CACHE_CONTROL)
    } else {
        return None;
    };

    // Transcode like negotiation (same shapes).
    let final_body: Vec<u8> = if media == MediaType::TextPlain {
        json_to_plain_text(&json_body).into_bytes()
    } else {
        json_body.into_bytes()
    };

    let lm_hdr = if lm > 0 {
        Some(format_http_date(lm))
    } else {
        None
    };
    let ct = media.mime();
    let vary = "Accept";
    let etag = compute_etag(&final_body, Some(ct), Some(vary), lm_hdr.as_deref());

    Some(EntrySnapshot {
        content_type: Some(ct.to_string()),
        cache_control: Some(cc.to_string()),
        etag: Some(etag),
        last_modified: lm_hdr,
        vary: Some(vary.to_string()),
        body: final_body,
        stored_at: now_unix_seconds(),
        max_age_sec: max_age,
        swr_sec: swr,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::core::http::Request;

    fn ctx_for(path: &str) -> Context {
        let mut r = Request::new();
        r.path = path.to_string();
        r.method = "GET".into();
        Context::new(r)
    }

    #[test]
    fn api_path_prefix_matches_c_strncmp() {
        assert!(is_api_path("/api/todos"));
        assert!(is_api_path("/api/todos/1"));
        assert!(!is_api_path("/api")); // C compares "/api/" prefix
        assert!(!is_api_path("/"));
        assert!(!is_api_path("/styles.css"));
        assert!(!is_api_path("/apis/todos"));
    }

    #[test]
    fn negotiation_before_406_and_vary() {
        // Unsupported -> false + 406 body.
        let mut c = ctx_for("/api/todos");
        c.request
            .headers
            .push(("Accept".into(), "application/xml".into()));
        let mut res = Response::new();
        assert!(!content_negotiation_before(&mut c, &mut res));
        assert_eq!(res.status_code, 406);
        assert_eq!(res.body, NOT_ACCEPTABLE_BODY.as_bytes());

        // Supported -> true + Vary.
        let mut c = ctx_for("/api/todos");
        c.request
            .headers
            .push(("Accept".into(), "text/plain".into()));
        let mut res = Response::new();
        assert!(content_negotiation_before(&mut c, &mut res));
        assert_eq!(c.accept_media, MediaType::TextPlain);
        assert_eq!(res.header("Vary"), Some("Accept"));

        // Non-API: untouched, media JSON.
        let mut c = ctx_for("/styles.css");
        let mut res = Response::new();
        assert!(content_negotiation_before(&mut c, &mut res));
        assert_eq!(c.accept_media, MediaType::Json);
    }

    #[test]
    fn negotiation_after_transcodes_only_when_plain() {
        let mut c = ctx_for("/api/todos");
        c.accept_media = MediaType::TextPlain;
        let mut res = Response::new();
        res.set_json(
            200,
            "{\"items\":[{\"id\":1,\"title\":\"a\",\"done\":false,\"priority\":1}],\"total\":1}",
        );
        content_negotiation_after(&mut c, &mut res);
        assert_eq!(
            String::from_utf8_lossy(&res.body),
            "count: 1\n- [#1] a (done=false, priority=1)\n"
        );
        assert_eq!(
            res.header("Content-Type"),
            Some("text/plain; charset=utf-8")
        );

        // JSON negotiated: body untouched.
        let mut c = ctx_for("/api/todos");
        let mut res = Response::new();
        res.set_json(200, "{\"items\":[],\"total\":0}");
        content_negotiation_after(&mut c, &mut res);
        assert!(String::from_utf8_lossy(&res.body).contains("\"items\""));
    }

    #[test]
    fn common_headers_sets_x_framework() {
        let mut c = ctx_for("/api/todos");
        let mut res = Response::new();
        assert!(headers_before(&mut c, &mut res));
        assert_eq!(res.header("x-framework"), Some(FRAMEWORK_HEADER_VALUE));
    }

    #[test]
    fn logger_stamp_round_trip_no_leak_panic() {
        let mut c = ctx_for("/api/todos");
        let mut res = Response::new();
        assert!(log_before(&mut c, &mut res));
        res.set_json(200, "{}");
        log_after(&mut c, &mut res); // must not panic; reclaims stamp
        assert_eq!(c.attrs[0], 0);
    }

    #[test]
    fn fnv1a_known_answer_vectors() {
        // FNV-1a 64 known-answer vectors (empty/a/foobar) — the
        // verifier (python3) agrees: "", a, foobar.
        assert_eq!(fnv1a_64(b"", 0), 0xcbf29ce484222325);
        assert_eq!(fnv1a_64(b"a", 0), 0xaf63dc4c8601ec8c);
        assert_eq!(fnv1a_64(b"foobar", 0), 0x85944171f73967e8);
        // Chaining == concatenation (seeded continuation).
        let h = fnv1a_64(b"hello", 0);
        assert_eq!(fnv1a_64(b"world", h), fnv1a_64(b"helloworld", 0));
        assert_eq!(fnv1a_64(b"world", h), 0x10d9315e924a5581);
        assert_eq!(
            compute_etag(b"hello", None, None, None),
            "W/\"a430d84680aabd0b\""
        );
        // Variant isolation: media type folds into the chain.
        let j = compute_etag(
            b"body",
            Some("application/json; charset=utf-8"),
            Some("Accept"),
            None,
        );
        let p = compute_etag(
            b"body",
            Some("text/plain; charset=utf-8"),
            Some("Accept"),
            None,
        );
        assert_ne!(j, p);
    }

    #[test]
    fn etag_token_normalization_and_lists() {
        assert_eq!(normalize_etag_token("W/\"abc\""), "abc");
        assert_eq!(normalize_etag_token("\"abc\""), "abc");
        assert_eq!(normalize_etag_token("  W/ abc\t"), "abc");
        assert_eq!(normalize_etag_token("abc"), "abc");
        assert_eq!(normalize_etag_token("*"), "*");
        let cur = "W/\"a430d84680aabd0b\"";
        assert!(if_none_match_matches(cur, cur));
        assert!(
            if_none_match_matches("\"a430d84680aabd0b\"", cur),
            "strong form matches weak"
        );
        assert!(if_none_match_matches("*", cur), "wildcard");
        assert!(
            if_none_match_matches("\"x\", W/\"a430d84680aabd0b\"", cur),
            "list member"
        );
        assert!(if_none_match_matches(
            "  \"x\" , \"a430d84680aabd0b\" ",
            cur
        ));
        assert!(!if_none_match_matches("\"stale\"", cur));
        assert!(!if_none_match_matches("", cur));
        // Comma inside quotes must not split the token.
        assert!(!if_none_match_matches("\"a,b\"", cur));
        assert!(if_none_match_matches("\"a,b\", \"a430d84680aabd0b\"", cur));
    }

    #[test]
    fn http_date_format_parse_round_trip_and_malformed() {
        // RFC example instant: Sun, 06 Nov 1994 08:49:37 GMT = 784111777.
        assert_eq!(
            format_http_date(784_111_777),
            "Sun, 06 Nov 1994 08:49:37 GMT"
        );
        assert_eq!(
            parse_http_date(Some("Sun, 06 Nov 1994 08:49:37 GMT")),
            Some(784_111_777)
        );
        assert_eq!(
            parse_http_date(Some("Sun, 06 Nov 1994 08:49:37 UTC")),
            Some(784_111_777)
        );
        // Single-digit day accepted (%d semantics), like C.
        assert_eq!(
            parse_http_date(Some("Sun, 6 Nov 1994 08:49:37 GMT")),
            Some(784_111_777)
        );
        // Epoch + clamp.
        assert_eq!(format_http_date(0), "Thu, 01 Jan 1970 00:00:00 GMT");
        assert_eq!(format_http_date(-9), "Thu, 01 Jan 1970 00:00:00 GMT");
        assert_eq!(
            parse_http_date(Some("Thu, 01 Jan 1970 00:00:00 GMT")),
            Some(0)
        );
        // Leap second 60 folds into the next minute (C parity).
        assert_eq!(
            parse_http_date(Some("Sun, 06 Nov 1994 08:49:60 GMT")),
            Some(784_111_777 + 23)
        );
        // Malformed -> None (ignored by callers, never an error).
        for bad in [
            "not-a-date",
            "",
            "Sun, 06 Foo 1994 08:49:37 GMT",
            "Sun, 32 Nov 1994 08:49:37 GMT",
            "Sun, 06 Nov 1994 24:49:37 GMT",
            "Sun, 06 Nov 1994 08:49:37 PST",
            "06 Nov 1994 08:49:37 GMT",       // no weekday comma
            "Sun, 06 Nov 1960 08:49:37 GMT",  // pre-1970
            "Sunday, 06-Nov-94 08:49:37 GMT", // RFC 850 rejected
        ] {
            assert_eq!(parse_http_date(Some(bad)), None, "must reject: {bad}");
        }
        assert_eq!(parse_http_date(None), None);
        // Round-trip a couple of modern instants.
        for ts in [1_000_000_000i64, 1_704_067_200, 1_767_225_600] {
            assert_eq!(parse_http_date(Some(&format_http_date(ts))), Some(ts));
        }
    }

    #[test]
    fn request_cache_control_parsing_matrix() {
        let cc = parse_req_cache_control(Some("no-cache, max-age=60"));
        assert!(cc.no_cache);
        assert!(cc.has_max_age && cc.max_age == 60);
        assert!(cc.blocks_304(), "no-cache suppresses 304");
        let cc = parse_req_cache_control(Some("MAX-AGE=0"));
        assert!(cc.has_max_age && cc.max_age == 0 && cc.blocks_304());
        let cc = parse_req_cache_control(Some("max-age = \"0\""));
        assert!(cc.has_max_age && cc.max_age == 0, "quoted + spaced: {cc:?}");
        let cc = parse_req_cache_control(Some("max-age=60"));
        assert!(!cc.blocks_304(), "max-age>0 never blocks");
        let cc = parse_req_cache_control(Some("no-store"));
        assert!(cc.no_store && cc.blocks_304());
        let cc = parse_req_cache_control(Some("only-if-cached, max-stale"));
        assert!(cc.only_if_cached && cc.has_max_stale && !cc.blocks_304());
        let cc = parse_req_cache_control(Some("max-stale=120"));
        assert!(cc.has_max_stale && cc.max_stale == 120 && !cc.blocks_304());
        // Malformed numbers ignored (flags stay false).
        let cc = parse_req_cache_control(Some("max-age=-5, max-age=abc, max-stale=xyz"));
        assert!(!cc.has_max_age, "negative/non-numeric max-age ignored");
        assert!(
            cc.has_max_stale && cc.max_stale == 0,
            "bare-ish max-stale tracked"
        );
        let cc = parse_req_cache_control(None);
        assert_eq!(cc, ReqCacheControl::default());
        let cc = parse_req_cache_control(Some("private, must-revalidate, garbage"));
        assert_eq!(cc, ReqCacheControl::default());
    }

    fn state_with_store() -> (AppState, TodoStore) {
        let store =
            TodoStore::from_connection(rusqlite::Connection::open_in_memory().unwrap()).unwrap();
        let state = AppState {
            store: Arc::new(store.clone()),
            cache: Arc::new(LruCache::new(256)),
        };
        (state, store)
    }

    fn install_ctx(c: &mut Context, state: &AppState) {
        c.state = Some(Arc::new(AppState {
            store: Arc::clone(&state.store),
            cache: Arc::clone(&state.cache),
        }) as Arc<dyn std::any::Any + Send + Sync>);
    }

    #[test]
    fn cache_policy_list_single_mutation_and_errors() {
        let (state, store) = state_with_store();
        let todo = store
            .create(&super::super::db::NewTodo {
                done: false,
                title: "pol".into(),
                description: String::new(),
                priority: 2,
                due_at: 0,
            })
            .unwrap();

        // List: public/max-age=0/SWR30 + LM from collection max + ETag + X-Cache MISS.
        let mut c = ctx_for("/api/todos");
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_json(200, "{\"items\":[],\"total\":0}");
        cache_after(&mut c, &mut res);
        assert_eq!(
            res.header("Cache-Control"),
            Some("public, max-age=0, must-revalidate, stale-while-revalidate=30")
        );
        assert!(res.header("Last-Modified").unwrap().ends_with("GMT"));
        assert!(res.header("ETag").unwrap().starts_with("W/\""));
        assert_eq!(res.header("X-Cache"), Some("MISS"));

        // Single: private/max-age=5/SWR15; LM from the body field.
        let body = serde_json::to_string(&todo).unwrap();
        let mut c = ctx_for(&format!("/api/todos/{}", todo.id));
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_body(Some("application/json; charset=utf-8"), body.as_bytes());
        res.chunked = false;
        cache_after(&mut c, &mut res);
        assert_eq!(
            res.header("Cache-Control"),
            Some("private, max-age=5, must-revalidate, stale-while-revalidate=15")
        );
        assert!(res.header("Last-Modified").is_some());

        // Mutation: no-store, no ETag.
        let mut c = ctx_for("/api/todos");
        c.request.method = "POST".into();
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_json(201, &body);
        cache_after(&mut c, &mut res);
        assert_eq!(res.header("Cache-Control"), Some("no-store"));
        assert!(res.header("ETag").is_none());

        // >=400 safe read: no-store.
        let mut c = ctx_for("/api/todos/99999");
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_json(404, "{\"error\":\"TODO not found\"}");
        cache_after(&mut c, &mut res);
        assert_eq!(res.header("Cache-Control"), Some("no-store"));

        // Static branch object tagging (res not sent in unit land):
        // public,max-age=3600 on the response object only.
        let mut c = ctx_for("/index.html");
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_body(Some("text/html; charset=utf-8"), b"<html>");
        cache_after(&mut c, &mut res);
        assert_eq!(res.header("Cache-Control"), Some(STATIC_CACHE_CONTROL));
    }

    #[test]
    fn conditional_304_precedence_and_request_directive_suppression() {
        let (state, _store) = state_with_store();
        // Seed a 200 to capture a real ETag + LM.
        let mut c = ctx_for("/api/todos");
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_json(200, "{\"items\":[],\"total\":0}");
        res.set_header("Vary", "Accept");
        cache_after(&mut c, &mut res);
        let etag = res.header("ETag").unwrap().to_string();
        let lm = res.header("Last-Modified").map(str::to_string);

        let run = |headers: &[(&str, &str)]| -> Response {
            let mut c = ctx_for("/api/todos");
            for (k, v) in headers {
                c.request.headers.push((k.to_string(), v.to_string()));
            }
            install_ctx(&mut c, &state);
            assert!(cache_before(&mut c, &mut Response::new()));
            let mut res = Response::new();
            res.set_json(200, "{\"items\":[],\"total\":0}");
            res.set_header("Vary", "Accept");
            res.chunked = true; // list shape: 304 must clear chunked
            cache_after(&mut c, &mut res);
            res
        };

        // Matching INM -> 304, empty non-chunked, validators preserved.
        let r = run(&[("If-None-Match", &etag)]);
        assert_eq!(r.status_code, 304);
        assert!(r.body.is_empty());
        assert!(!r.chunked);
        assert_eq!(r.header("ETag"), Some(etag.as_str()));
        assert_eq!(r.header("Cache-Control"), Some(LIST_CACHE_CONTROL));
        assert_eq!(r.header("Vary"), Some("Accept"));
        if let Some(lm) = &lm {
            assert_eq!(r.header("Last-Modified"), Some(lm.as_str()));
        }
        // Wildcard + list + strong forms.
        assert_eq!(run(&[("If-None-Match", "*")]).status_code, 304);
        assert_eq!(
            run(&[("If-None-Match", &format!("\"x\", {etag}"))]).status_code,
            304
        );
        // Non-matching INM -> 200 (even with a satisfied IMS: precedence).
        assert_eq!(run(&[("If-None-Match", "\"stale\"")]).status_code, 200);
        assert_eq!(
            run(&[
                ("If-None-Match", "\"stale\""),
                ("If-Modified-Since", "Wed, 31 Dec 2099 23:59:59 GMT"),
            ])
            .status_code,
            200
        );
        // IMS fallback (lm present? — empty store => no LM => no 304;
        // assert the mechanism with a future date only when LM set).
        if lm.is_some() {
            let lm_s = lm.clone().unwrap();
            assert_eq!(
                run(&[("If-Modified-Since", &lm_s)]).status_code,
                304,
                "IMS == LM -> 304"
            );
            assert_eq!(
                run(&[("If-Modified-Since", "Wed, 01 Jan 1970 00:00:00 GMT")]).status_code,
                200
            );
            assert_eq!(
                run(&[("If-Modified-Since", "not-a-date")]).status_code,
                200,
                "malformed IMS ignored"
            );
        }
        // Request-directive suppression: no-cache / max-age=0 / no-store
        // force 200 with validators still emitted; max-age=60 inert.
        assert_eq!(
            run(&[("If-None-Match", &etag), ("Cache-Control", "no-cache")]).status_code,
            200
        );
        assert_eq!(
            run(&[("If-None-Match", &etag), ("Cache-Control", "max-age=0")]).status_code,
            200
        );
        assert_eq!(
            run(&[("If-None-Match", &etag), ("Cache-Control", "max-age=60")]).status_code,
            304
        );
        assert_eq!(
            run(&[("If-None-Match", &etag), ("Cache-Control", "max-stale=60")]).status_code,
            304,
            "max-stale inert at origin"
        );
        // no-store also skips the LRU store: after a no-store GET the
        // entry must still be the earlier one (only-if-cached HIT
        // returns the FIRST stored body/etag). (Covered end-to-end
        // in raw_wire; here just assert no panic + 200 above.)
    }

    #[test]
    fn only_if_cached_hit_miss_and_mutation_invalidation() {
        let (state, store) = state_with_store();
        let _todo = store
            .create(&super::super::db::NewTodo {
                done: false,
                title: "oic".into(),
                description: String::new(),
                priority: 2,
                due_at: 0,
            })
            .unwrap();

        // MISS first (nothing stored): 504 + no-store + X-Cache MISS.
        let mut c = ctx_for("/api/todos");
        c.request
            .headers
            .push(("Cache-Control".into(), "only-if-cached".into()));
        install_ctx(&mut c, &state);
        let mut res = Response::new();
        assert!(!cache_before(&mut c, &mut res), "MISS short-circuits");
        assert_eq!(res.status_code, 504);
        assert_eq!(res.header("Cache-Control"), Some("no-store"));
        assert_eq!(res.header("X-Cache"), Some("MISS"));
        assert!(res.header("ETag").is_none());
        // Executed after-hook preserves the 504 (>=400 -> no-store,
        // no re-tagging beyond that).
        cache_after(&mut c, &mut res);
        assert_eq!(res.status_code, 504);

        // Populate via a normal GET (origin store + X-Cache: MISS).
        let mut c = ctx_for("/api/todos");
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut res = Response::new();
        res.set_json(200, "{\"items\":[],\"total\":0}");
        res.set_header("Vary", "Accept");
        cache_after(&mut c, &mut res);
        assert_eq!(res.header("X-Cache"), Some("MISS"));
        let stored_etag = res.header("ETag").unwrap().to_string();

        // HIT: 200 + Age + X-Cache HIT + stored validators; after
        // preserves verbatim (no re-store, no CC clobber).
        let mut c = ctx_for("/api/todos");
        c.request
            .headers
            .push(("Cache-Control".into(), "only-if-cached".into()));
        install_ctx(&mut c, &state);
        let mut res = Response::new();
        assert!(!cache_before(&mut c, &mut res), "HIT short-circuits");
        assert_eq!(res.status_code, 200);
        assert_eq!(res.header("X-Cache"), Some("HIT"));
        assert!(res.header("Age").is_some());
        assert_eq!(res.header("ETag"), Some(stored_etag.as_str()));
        assert_eq!(res.header("Cache-Control"), Some(LIST_CACHE_CONTROL));
        cache_after(&mut c, &mut res);
        assert_eq!(res.status_code, 200);
        assert_eq!(res.header("X-Cache"), Some("HIT"));

        // Mutation invalidates before dispatch -> next OIC misses.
        let mut c = ctx_for("/api/todos");
        c.request.method = "POST".into();
        install_ctx(&mut c, &state);
        assert!(cache_before(&mut c, &mut Response::new()));
        let mut c = ctx_for("/api/todos");
        c.request
            .headers
            .push(("Cache-Control".into(), "only-if-cached".into()));
        install_ctx(&mut c, &state);
        let mut res = Response::new();
        assert!(!cache_before(&mut c, &mut res));
        assert_eq!(res.status_code, 504, "invalidated -> MISS 504");
    }

    #[test]
    fn refresh_rebuilds_byte_identical_snapshots() {
        let (state, store) = state_with_store();
        let todo = store
            .create(&super::super::db::NewTodo {
                done: false,
                title: "ref".into(),
                description: "d".into(),
                priority: 3,
                due_at: 0,
            })
            .unwrap();
        // Single entity, JSON + plain.
        let snap = todo_cache_refresh(&store, &format!("GET:/api/todos/{}:0", todo.id))
            .expect("single refresh");
        assert_eq!(snap.cache_control.as_deref(), Some(SINGLE_CACHE_CONTROL));
        assert_eq!(snap.max_age_sec, 5);
        assert_eq!(snap.swr_sec, 15);
        assert!(snap.last_modified.is_some());
        let parsed: Value = serde_json::from_slice(&snap.body).unwrap();
        assert_eq!(parsed["title"], "ref");
        // Byte-identical vs the origin handler shape (serde of the
        // same row) + same ETag chain.
        let origin_body = serde_json::to_string(&todo).unwrap();
        assert_eq!(snap.body, origin_body.as_bytes());
        assert_eq!(
            snap.etag.as_deref(),
            Some(
                compute_etag(
                    &snap.body,
                    snap.content_type.as_deref(),
                    Some("Accept"),
                    snap.last_modified.as_deref()
                )
                .as_str()
            )
        );
        let snap_plain = todo_cache_refresh(&store, &format!("GET:/api/todos/{}:1", todo.id))
            .expect("plain refresh");
        assert!(String::from_utf8_lossy(&snap_plain.body).starts_with("id: "));
        assert_ne!(snap_plain.etag, snap.etag, "variant differs");
        // List envelope mirrors the handler envelope exactly.
        let list = todo_cache_refresh(&store, "GET:/api/todos:0").expect("list refresh");
        assert_eq!(list.cache_control.as_deref(), Some(LIST_CACHE_CONTROL));
        assert_eq!(list.max_age_sec, 0);
        assert_eq!(list.swr_sec, 30);
        let env: Value = serde_json::from_slice(&list.body).unwrap();
        assert_eq!(env["total"], 1);
        assert_eq!(env["items"][0]["id"], todo.id);
        // Unknown keys / bad media / mutations are refused.
        assert!(todo_cache_refresh(&store, "POST:/api/todos:0").is_none());
        assert!(todo_cache_refresh(&store, "GET:/api/todos:7").is_none());
        assert!(todo_cache_refresh(&store, "GET:/other:0").is_none());
        assert!(todo_cache_refresh(&store, "garbage").is_none());
        let _ = state;
    }

    #[test]
    fn swr_window_tags_stale_revalidating_then_hit() {
        use std::sync::atomic::{AtomicUsize, Ordering};
        let (_unused_state, store) = state_with_store();
        let todo = store
            .create(&super::super::db::NewTodo {
                done: false,
                title: "swr".into(),
                description: String::new(),
                priority: 2,
                due_at: 0,
            })
            .unwrap();
        let key = format!("GET:/api/todos/{}:0", todo.id);
        // Store a snapshot whose age is inside (5, 5+15] and count
        // refresh invocations via a wrapper cache pool.
        let calls = Arc::new(AtomicUsize::new(0));
        let calls_cb = Arc::clone(&calls);
        let store_cb = store.clone();
        let cache = Arc::new(LruCache::new(256));
        assert!(cache.enable_refresh_pool(
            1,
            4,
            Arc::new(move |k: &str| {
                calls_cb.fetch_add(1, Ordering::SeqCst);
                todo_cache_refresh(&store_cb, k)
            })
        ));
        let mut snap = todo_cache_refresh(&store, &key).unwrap();
        snap.stored_at = now_unix_seconds() - 10; // age 10 ∈ (5, 20]
        cache.put(&key, &snap);

        let mut c = ctx_for(&format!("/api/todos/{}", todo.id));
        c.request
            .headers
            .push(("Cache-Control".into(), "only-if-cached".into()));
        c.state = Some(Arc::new(AppState {
            store: Arc::new(store.clone()),
            cache: Arc::clone(&cache),
        }) as Arc<dyn std::any::Any + Send + Sync>);
        let mut res = Response::new();
        assert!(!cache_before(&mut c, &mut res));
        assert_eq!(res.header("X-Cache"), Some("STALE-REVALIDATING"));
        let age: i64 = res.header("Age").unwrap().parse().unwrap();
        assert!((9..=11).contains(&age), "age {age}");

        // Wait for the background refresh, then a fresh HIT (small
        // Age) — the live smoke sequence, unit-scale.
        let deadline = Instant::now() + std::time::Duration::from_secs(5);
        let mut refreshed_age: Option<i64> = None;
        while Instant::now() < deadline {
            std::thread::sleep(std::time::Duration::from_millis(20));
            let mut c = ctx_for(&format!("/api/todos/{}", todo.id));
            c.request
                .headers
                .push(("Cache-Control".into(), "only-if-cached".into()));
            c.state = Some(Arc::new(AppState {
                store: Arc::new(store.clone()),
                cache: Arc::clone(&cache),
            }) as Arc<dyn std::any::Any + Send + Sync>);
            let mut res = Response::new();
            assert!(!cache_before(&mut c, &mut res));
            let a: i64 = res.header("Age").unwrap().parse().unwrap();
            if res.header("X-Cache") == Some("HIT") && a <= 2 {
                refreshed_age = Some(a);
                break;
            }
        }
        assert!(
            refreshed_age.is_some(),
            "refresh must land (calls={})",
            calls.load(Ordering::SeqCst)
        );
        cache.destroy();
    }
}
