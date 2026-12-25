#!/usr/bin/env bash
# test_http11_server.sh — end-to-end verification for the Rust server.
# Mirrors ../../c/http11_server/tests/test_http11_server.sh: boots the
# release binary on a scratch PORT with a temp DB + copy of public/,
# drives CRUD, chunked in/out, negotiation (JSON/plain/406), cache
# (Cache-Control/Last-Modified/ETag/304/only-if-cached), static
# serving + traversal guard, and error paths over real HTTP.
# Usage:
#   make test-full
#   SERVER=/path/to/binary PORT=18080 ./tests/test_http11_server.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SERVER="${SERVER:-$PROJECT_ROOT/target/release/server}"
PORT="${PORT:-18080}"
BASE="http://localhost:$PORT"

if [ ! -x "$SERVER" ]; then
    echo "error: $SERVER not found — run 'cargo build --release' (or make) first" >&2
    exit 1
fi

# Scratch dir so artifacts stay out of the tree; server fixes todos.db
# + ./public relative to its CWD, so run it from there.
WORK="$(mktemp -d)"
cp -r "$PROJECT_ROOT/public" "$WORK/public"
echo "server binary: $SERVER"
echo "working dir  : $WORK  port: $PORT"
echo

# Launch in a subshell that immediately execs/cds but keeps the PID
# in THIS shell's job table by using a background pipeline on the
# subshell itself — simpler: start directly with env vars (the binary
# takes DB/public/port from env, so CWD is irrelevant).
TODOS_DB="$WORK/todos.db" PORT="$PORT" PUBLIC_DIR="$WORK/public" \
    "$SERVER" > "$WORK/server.log" 2>&1 &
SRV_PID=$!
cleanup() { kill "$SRV_PID" 2>/dev/null || true; wait "$SRV_PID" 2>/dev/null || true; }
trap cleanup EXIT

for _ in $(seq 1 50); do
    if curl -s -o /dev/null "$BASE/api/todos" 2>/dev/null; then break; fi
    sleep 0.1
done

pass() { echo "  PASS $1"; }
fail() { echo "  FAIL $1" >&2; echo "--- server.log ---" >&2; cat "$WORK/server.log" >&2 || true; exit 1; }

echo "=== Test 1: static serving ==="
code=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/")
[ "$code" = 200 ] || fail "GET / -> $code (want 200)"
curl -s "$BASE/" | grep -q "TODO Manager" || fail "index.html body"
code=$(curl -s -o /dev/null -w '%{http_code} %{content_type}' "$BASE/styles.css")
[[ "$code" == *"text/css"* ]] || fail "styles.css MIME: $code"
pass "static index + css"

echo "=== Test 2: CRUD round-trip ==="
out=$(curl -s -X POST "$BASE/api/todos" -H 'Content-Type: application/json' \
  -d '{"title":"ship it","description":"demo","priority":3}')
echo "$out" | grep -q '"ship it"' || fail "POST create: $out"
id=$(printf '%s' "$out" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
[ -n "$id" ] || fail "no id in POST response"
curl -s "$BASE/api/todos" | grep -q '"ship it"' || fail "list missing todo"
curl -s "$BASE/api/todos/$id" | grep -q '"ship it"' || fail "get one"
curl -s -X PUT "$BASE/api/todos/$id" -H 'Content-Type: application/json' \
  -d '{"done":true}' | grep -q '"done":true' || fail "PUT update"
curl -s -X DELETE "$BASE/api/todos/$id" | grep -q '"deleted":true' || fail "DELETE"
code=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/todos/$id")
[ "$code" = 404 ] || fail "GET deleted -> $code (want 404)"
pass "CRUD lifecycle"

echo "=== Test 3: chunked request body + chunked list response ==="
curl -s -X POST "$BASE/api/todos" -H 'Content-Type: application/json' \
  -H 'Transfer-Encoding: chunked' -d '{"title":"chunked-in","priority":2}' | grep -q 'chunked-in' \
  || fail "chunked POST"
hdr=$(curl -s -i -N "$BASE/api/todos" | head -20)
printf '%s\n' "$hdr" | grep -qi 'Transfer-Encoding: chunked' || fail "list not chunked: $hdr"
printf '%s\n' "$hdr" | grep -qi 'Content-Length:' && fail "list carried Content-Length: $hdr" || true
pass "chunked POST + chunked list response (no Content-Length)"

echo "=== Test 4: content negotiation ==="
curl -s -H 'Accept: application/json' "$BASE/api/todos" | grep -q '"chunked-in"' \
  || fail "JSON list"
plain=$(curl -s -H 'Accept: application/json;q=0.4, text/plain;q=0.9' "$BASE/api/todos")
printf '%s' "$plain" | grep -q 'count:' || fail "plain list: $plain"
printf '%s' "$plain" | grep -q -- '- \[#' || fail "plain items: $plain"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Accept: application/xml' "$BASE/api/todos")
[ "$code" = 406 ] || fail "xml Accept -> $code (want 406)"
vary=$(curl -s -i -H 'Accept: application/json' "$BASE/api/todos" | grep -i '^Vary:' || true)
printf '%s' "$vary" | grep -qi 'Accept' || fail "missing Vary: Accept ($vary)"
pass "JSON / plain (q-values) / 406 / Vary"

echo "=== Test 5: Cache-Control + Last-Modified + ETag ==="
list_hdrs=$(curl -s -o /dev/null -D - "$BASE/api/todos")
cc=$(printf '%s' "$list_hdrs" | awk -F': ' 'tolower($1)=="cache-control"{gsub(/\r/,"");print $2}')
[ "$cc" = "public, max-age=0, must-revalidate, stale-while-revalidate=30" ] || fail "list Cache-Control: '$cc'"
lm=$(printf '%s' "$list_hdrs" | awk -F': ' 'tolower($1)=="last-modified"{gsub(/\r/,"");print $2}')
[[ "$lm" == *" GMT" ]] || fail "list Last-Modified not IMF-fixdate: '$lm'"
echo "  Last-Modified: $lm"
etag=$(printf '%s' "$list_hdrs" | awk -F': ' 'tolower($1)=="etag"{gsub(/\r/,"");print $2}')
[[ "$etag" == W/* ]] || fail "no weak ETag emitted: '$etag'"
echo "  ETag: $etag"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" "$BASE/api/todos")
[ "$code" = 304 ] || fail "If-None-Match -> $code (want 304)"
len=$(curl -s -o /dev/null -D - -H "If-None-Match: $etag" "$BASE/api/todos" | awk -F': ' 'tolower($1)=="content-length"{gsub(/\r/,"");print $2}')
[ "$len" = 0 ] || fail "304 Content-Length: '$len' (want 0)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Accept: text/plain' -H "If-None-Match: $etag" "$BASE/api/todos")
[ "$code" = 200 ] || fail "JSON etag + plain Accept -> $code (want 200, variant isolation)"
petag=$(curl -s -o /dev/null -D - -H 'Accept: text/plain' "$BASE/api/todos" | awk -F': ' 'tolower($1)=="etag"{gsub(/\r/,"");print $2}')
[ -n "$petag" ] && [ "$petag" != "$etag" ] || fail "text/plain ETag missing or identical to JSON"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Accept: text/plain' -H "If-None-Match: $petag" "$BASE/api/todos")
[ "$code" = 304 ] || fail "plain revalidation -> $code (want 304)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'If-None-Match: W/"0000000000000000"' "$BASE/api/todos")
[ "$code" = 200 ] || fail "stale etag -> $code (want 200)"
# 304 must preserve ETag + Last-Modified + Cache-Control + Vary
hdrs304=$(curl -s -o /dev/null -D - -H "If-None-Match: $etag" "$BASE/api/todos")
printf '%s' "$hdrs304" | grep -qi "^ETag: $etag" || fail "304 lost ETag"
printf '%s' "$hdrs304" | grep -qi "^Last-Modified: $lm" || fail "304 lost Last-Modified"
printf '%s' "$hdrs304" | grep -qi "^Cache-Control: public, max-age=0, must-revalidate, stale-while-revalidate=30" || fail "304 lost Cache-Control"
printf '%s' "$hdrs304" | grep -qi "^Vary: Accept" || fail "304 lost Vary"
# If-Modified-Since fallback (no If-None-Match): == LM -> 304, future -> 304
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: $lm" "$BASE/api/todos")
[ "$code" = 304 ] || fail "IMS == LM -> $code (want 304)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT" "$BASE/api/todos")
[ "$code" = 304 ] || fail "future IMS -> $code (want 304)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: Wed, 01 Jan 1970 00:00:00 GMT" "$BASE/api/todos")
[ "$code" = 200 ] || fail "epoch IMS -> $code (want 200)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: not-a-date" "$BASE/api/todos")
[ "$code" = 200 ] || fail "malformed IMS -> $code (want 200, ignored)"
# If-None-Match precedence: stale tag overrides a satisfied IMS
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'If-None-Match: "stale"' -H "If-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT" "$BASE/api/todos")
[ "$code" = 200 ] || fail "stale INM + future IMS -> $code (want 200, INM wins)"
# Request Cache-Control suppression: explicit freshness demand beats validators
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: no-cache" "$BASE/api/todos")
[ "$code" = 200 ] || fail "INM + no-cache -> $code (want 200, suppressed)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: max-age=0" "$BASE/api/todos")
[ "$code" = 200 ] || fail "INM + max-age=0 -> $code (want 200, suppressed)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: max-age=60" "$BASE/api/todos")
[ "$code" = 304 ] || fail "INM + max-age=60 -> $code (want 304, validators govern)"
# only-if-cached against the LRU: populate -> HIT; mutate -> MISS 504
# (the list GETs above populated the entry; re-GET to be deterministic)
curl -s "$BASE/api/todos" >/dev/null
oic_hdrs=$(curl -s -o /dev/null -D - -H "Cache-Control: only-if-cached" "$BASE/api/todos")
printf '%s' "$oic_hdrs" | head -1 | grep -q "200" || fail "only-if-cached populated -> $(printf '%s' "$oic_hdrs" | head -1) (want 200 HIT)"
printf '%s' "$oic_hdrs" | grep -qi "^X-Cache: HIT" || fail "only-if-cached lost X-Cache HIT"
printf '%s' "$oic_hdrs" | grep -qi "^Age:" || fail "HIT lost Age"
printf '%s' "$oic_hdrs" | grep -qi "^ETag:" || fail "HIT lost stored ETag"
# Mutate (fresh POST + delete) invalidates todo prefixes -> next OIC misses
tmp=$(curl -s -X POST "$BASE/api/todos" -H 'Content-Type: application/json' \
  -d '{"title":"lru-invalidate","priority":1}')
tid=$(printf '%s' "$tmp" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
oic_hdrs=$(curl -s -o /dev/null -D - -H "Cache-Control: only-if-cached" "$BASE/api/todos")
printf '%s' "$oic_hdrs" | head -1 | grep -q "504" || fail "only-if-cached after POST -> $(printf '%s' "$oic_hdrs" | head -1) (want 504 MISS)"
printf '%s' "$oic_hdrs" | grep -qi "^Cache-Control: no-store" || fail "504 lost no-store"
printf '%s' "$oic_hdrs" | grep -qi "^X-Cache: MISS" || fail "504 lost X-Cache MISS"
printf '%s' "$oic_hdrs" | grep -qi "^ETag:" && fail "504 must not carry ETag" || true
curl -s -X DELETE "$BASE/api/todos/$tid" >/dev/null
# max-stale tracked but inert at an origin: validators still govern
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: max-stale=60" "$BASE/api/todos")
[ "$code" = 304 ] || fail "INM + max-stale=60 -> $code (want 304, inert)"
# Single item: private/max-age=5 + body-derived Last-Modified.
# ($id from Test 2 was deleted there, so create a fresh row.)
new=$(curl -s -X POST "$BASE/api/todos" -H 'Content-Type: application/json' \
  -d '{"title":"cache-check","priority":2}')
nid=$(printf '%s' "$new" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
[ -n "$nid" ] || fail "cache fixture create: $new"
one_hdrs=$(curl -s -o /dev/null -D - "$BASE/api/todos/$nid")
printf '%s' "$one_hdrs" | grep -qi "^Cache-Control: private, max-age=5, must-revalidate, stale-while-revalidate=15" || fail "single Cache-Control"
printf '%s' "$one_hdrs" | grep -qi "^Last-Modified: .* GMT" || fail "single Last-Modified missing"
printf '%s' "$one_hdrs" | grep -qi "^ETag: W/" || fail "single ETag missing"
# Mutation: no-store
postcc=$(curl -s -o /dev/null -D - -X POST "$BASE/api/todos/$nid" \
  -H 'Content-Type: application/json' -d '{"done":true}' | awk -F': ' 'tolower($1)=="cache-control"{gsub(/\r/,"");print $2}')
# NOTE: the C suite POSTs to /api/todos/$nid (an unmatched route -> 404);
# cache_after still tags mutations no-store before the status check.
[ "$postcc" = "no-store" ] || fail "mutation Cache-Control: '$postcc' (want no-store)"
curl -s -X DELETE "$BASE/api/todos/$nid" >/dev/null
pass "Cache-Control/Last-Modified + ETag emit + 304 revalidation + variant isolation"

echo "=== Test 6: errors & guards ==="
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "$BASE/api/todos" \
  -H 'Content-Type: application/json' -d '{not json')
[ "$code" = 400 ] || fail "invalid JSON -> $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "$BASE/api/todos" \
  -H 'Content-Type: application/json' -d '{}')
[ "$code" = 400 ] || fail "empty title -> $code"
code=$(curl -s --path-as-is -o /dev/null -w '%{http_code}' "$BASE/../src/main.rs")
[ "$code" = 400 ] || fail "traversal -> $code (want 400)"
# Reorder persistence: create two, reorder, list order reflects ranks.
a=$(curl -s -X POST "$BASE/api/todos" -H 'Content-Type: application/json' -d '{"title":"ra"}' | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
b=$(curl -s -X POST "$BASE/api/todos" -H 'Content-Type: application/json' -d '{"title":"rb"}' | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
curl -s -X PUT "$BASE/api/todos/reorder" -H 'Content-Type: application/json' \
  -d "{\"done\":false,\"ids\":[$a,$b]}" | grep -q '"reordered":true' || fail "reorder"
first=$(curl -s "$BASE/api/todos?page=1&per_page=1" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
[ "$first" = "$a" ] || fail "reorder first=$first want $a"
pass "400s (invalid JSON, empty title, traversal) + reorder"

echo "=== Test 7: graceful SIGTERM ==="
kill -TERM "$SRV_PID"
# Wait synchronously for exit code (bash `wait` semantics: its status
# is the child's). Do NOT use `set -e`-sensitive patterns here.
set +e
wait "$SRV_PID"
rc=$?
set -e
[ "$rc" = 0 ] || fail "SIGTERM exit code $rc (want 0)"
if curl -s -m 1 -o /dev/null "$BASE/api/todos" 2>/dev/null; then
    fail "port still serving after SIGTERM drain"
fi
pass "SIGTERM drained and exited 0, port closed"

echo
echo "ALL TESTS PASSED!"
