#!/usr/bin/env bash
# test_http11_server.sh — end-to-end verification for http11_server (Go port).
#
# Adaptation of the C suite (c/http11_server/tests/test_http11_server.sh):
# boots the Go binary on :8080 (or $PORT) with a scratch DB + copy of
# public/, drives CRUD, chunked in/out, negotiation (JSON/plain/406),
# static serving + traversal guard, reorder, and error paths over real HTTP.
# curl is an external client here (allowed); the SERVER under test is
# the from-scratch syscall stack in internal/core.
#
# Usage:  make test-full   (or: ./tests/test_http11_server.sh)
#         SERVER=/path/to/binary ./tests/test_http11_server.sh
#         PORT=18080 ./tests/test_http11_server.sh   (avoid a busy 8080)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SERVER="${SERVER:-$PROJECT_ROOT/build/server}"
PORT="${PORT:-8080}"

if [ ! -x "$SERVER" ]; then
    echo "error: $SERVER not found — run 'make' first" >&2
    exit 1
fi

# Scratch dir under build/ so artifacts stay gitignored; the server resolves
# todos.db + ./public relative to its CWD, so run it from there.
WORK="$PROJECT_ROOT/build/test_http"
rm -rf "$WORK"; mkdir -p "$WORK"
cp -r "$PROJECT_ROOT/public" "$WORK/public"
cd "$WORK"
echo "server binary: $SERVER"
echo "working dir  : $WORK"
echo "port         : $PORT"
echo

"$SERVER" -port "$PORT" > server.log 2>&1 &
SRV_PID=$!
cleanup() { kill "$SRV_PID" 2>/dev/null || true; kill -9 "$SRV_PID" 2>/dev/null || true; wait "$SRV_PID" 2>/dev/null || true; }
trap cleanup EXIT

for _ in $(seq 1 50); do
    if curl -s -o /dev/null "http://localhost:$PORT/api/todos" 2>/dev/null; then break; fi
    sleep 0.1
done

pass() { echo "  PASS $1"; }
fail() { echo "  FAIL $1" >&2; exit 1; }

echo "=== Test 1: static serving ==="
code=$(curl -s -o /dev/null -w '%{http_code}' "http://localhost:$PORT/")
[ "$code" = 200 ] || fail "GET / -> $code (want 200)"
curl -s "http://localhost:$PORT/" | grep -q "TODO Manager" || fail "index.html body"
code=$(curl -s -o /dev/null -w '%{http_code} %{content_type}' "http://localhost:$PORT/styles.css")
[[ "$code" == *"text/css"* ]] || fail "styles.css MIME: $code"
pass "static index + css"

echo "=== Test 2: CRUD round-trip ==="
out=$(curl -s -X POST "http://localhost:$PORT/api/todos" -H 'Content-Type: application/json' \
  -d '{"title":"ship it","description":"demo","priority":3}')
echo "$out" | grep -q '"ship it"' || fail "POST create: $out"
id=$(printf '%s' "$out" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
[ -n "$id" ] || fail "no id in POST response"
curl -s "http://localhost:$PORT/api/todos" | grep -q '"ship it"' || fail "list missing todo"
curl -s "http://localhost:$PORT/api/todos/$id" | grep -q '"ship it"' || fail "get one"
curl -s -X PUT "http://localhost:$PORT/api/todos/$id" -H 'Content-Type: application/json' \
  -d '{"done":true}' | grep -q '"done":true' || fail "PUT update"
curl -s -X DELETE "http://localhost:$PORT/api/todos/$id" | grep -q '"deleted":true' || fail "DELETE"
code=$(curl -s -o /dev/null -w '%{http_code}' "http://localhost:$PORT/api/todos/$id")
[ "$code" = 404 ] || fail "GET deleted -> $code (want 404)"
pass "CRUD lifecycle"

echo "=== Test 3: chunked request body + chunked list response ==="
curl -s -X POST "http://localhost:$PORT/api/todos" -H 'Content-Type: application/json' \
  -H 'Transfer-Encoding: chunked' -d '{"title":"chunked-in","priority":2}' | grep -q 'chunked-in' \
  || fail "chunked POST"
hdr=$(curl -s -i -N "http://localhost:$PORT/api/todos" | head -20)
printf '%s' "$hdr" | grep -qi 'transfer-encoding: chunked' || fail "list response not chunked: $hdr"
pass "chunked POST + chunked list response"

echo "=== Test 4: content negotiation ==="
curl -s -H 'Accept: application/json' "http://localhost:$PORT/api/todos" | grep -q '"chunked-in"' \
  || fail "JSON list"
plain=$(curl -s -H 'Accept: application/json;q=0.4, text/plain;q=0.9' "http://localhost:$PORT/api/todos")
printf '%s' "$plain" | grep -q 'count:' || fail "plain list: $plain"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Accept: application/xml' "http://localhost:$PORT/api/todos")
[ "$code" = 406 ] || fail "xml Accept -> $code (want 406)"
vary=$(curl -s -o /dev/null -D - -H 'Accept: text/plain' "http://localhost:$PORT/api/todos" | grep -ci '^vary: Accept' || true)
[ "$vary" != 0 ] || fail "missing Vary: Accept"
pass "JSON / plain (q-values) / 406 / Vary"

echo "=== Test 5: Cache-Control + Last-Modified + ETag ==="
list_hdrs=$(curl -s -o /dev/null -D - "http://localhost:$PORT/api/todos")
cc=$(printf '%s' "$list_hdrs" | awk -F': ' 'tolower($1)=="cache-control"{gsub(/\r/,"");print $2}')
[ "$cc" = "public, max-age=0, must-revalidate, stale-while-revalidate=30" ] || fail "list Cache-Control: '$cc'"
lm=$(printf '%s' "$list_hdrs" | awk -F': ' 'tolower($1)=="last-modified"{gsub(/\r/,"");print $2}')
[[ "$lm" == *" GMT" ]] || fail "list Last-Modified not IMF-fixdate: '$lm'"
echo "  Last-Modified: $lm"
etag=$(printf '%s' "$list_hdrs" | awk -F': ' 'tolower($1)=="etag"{gsub(/\r/,"");print $2}')
[[ "$etag" == W/* ]] || fail "no weak ETag emitted: '$etag'"
echo "  ETag: $etag"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" "http://localhost:$PORT/api/todos")
[ "$code" = 304 ] || fail "If-None-Match -> $code (want 304)"
len=$(curl -s -o /dev/null -D - -H "If-None-Match: $etag" "http://localhost:$PORT/api/todos" | awk -F': ' 'tolower($1)=="content-length"{gsub(/\r/,"");print $2}')
[ "$len" = 0 ] || fail "304 Content-Length: '$len' (want 0)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Accept: text/plain' -H "If-None-Match: $etag" "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "cross-variant revalidation -> $code (want 200)"
petag=$(curl -s -o /dev/null -D - -H 'Accept: text/plain' "http://localhost:$PORT/api/todos" | awk -F': ' 'tolower($1)=="etag"{gsub(/\r/,"");print $2}')
[ -n "$petag" ] && [ "$petag" != "$etag" ] || fail "text/plain ETag missing or identical to JSON"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'Accept: text/plain' -H "If-None-Match: $petag" "http://localhost:$PORT/api/todos")
[ "$code" = 304 ] || fail "plain revalidation -> $code (want 304)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'If-None-Match: W/"0000000000000000"' "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "stale etag -> $code (want 200)"
# 304 must preserve ETag + Last-Modified + Cache-Control + Vary
hdrs304=$(curl -s -o /dev/null -D - -H "If-None-Match: $etag" "http://localhost:$PORT/api/todos")
printf '%s' "$hdrs304" | grep -qi "^ETag: $etag" || fail "304 lost ETag"
printf '%s' "$hdrs304" | grep -qi "^Last-Modified: $lm" || fail "304 lost Last-Modified"
printf '%s' "$hdrs304" | grep -qi "^Cache-Control: public, max-age=0, must-revalidate, stale-while-revalidate=30" || fail "304 lost Cache-Control"
printf '%s' "$hdrs304" | grep -qi "^Vary: Accept" || fail "304 lost Vary"
# If-Modified-Since fallback (no If-None-Match): == LM -> 304, future -> 304
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: $lm" "http://localhost:$PORT/api/todos")
[ "$code" = 304 ] || fail "IMS == LM -> $code (want 304)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT" "http://localhost:$PORT/api/todos")
[ "$code" = 304 ] || fail "future IMS -> $code (want 304)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: Wed, 01 Jan 1970 00:00:00 GMT" "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "epoch IMS -> $code (want 200)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-Modified-Since: not-a-date" "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "malformed IMS -> $code (want 200, ignored)"
# If-None-Match precedence: stale tag overrides a satisfied IMS
code=$(curl -s -o /dev/null -w '%{http_code}' -H 'If-None-Match: "stale"' -H "If-Modified-Since: Wed, 31 Dec 2099 23:59:59 GMT" "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "stale INM + future IMS -> $code (want 200, INM wins)"
# Request Cache-Control suppression: explicit freshness demand beats validators
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: no-cache" "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "INM + no-cache -> $code (want 200, suppressed)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: max-age=0" "http://localhost:$PORT/api/todos")
[ "$code" = 200 ] || fail "INM + max-age=0 -> $code (want 200, suppressed)"
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: max-age=60" "http://localhost:$PORT/api/todos")
[ "$code" = 304 ] || fail "INM + max-age=60 -> $code (want 304, validators govern)"
# only-if-cached against the LRU: populate -> HIT; mutate -> MISS 504
curl -s "http://localhost:$PORT/api/todos" >/dev/null
oic_hdrs=$(curl -s -o /dev/null -D - -H "Cache-Control: only-if-cached" "http://localhost:$PORT/api/todos")
printf '%s' "$oic_hdrs" | head -1 | grep -q "200" || fail "only-if-cached populated -> $(printf '%s' "$oic_hdrs" | head -1) (want 200 HIT)"
printf '%s' "$oic_hdrs" | grep -qi "^X-Cache: HIT" || fail "only-if-cached lost X-Cache HIT"
printf '%s' "$oic_hdrs" | grep -qi "^Age:" || fail "HIT lost Age"
printf '%s' "$oic_hdrs" | grep -qi "^ETag:" || fail "HIT lost stored ETag"
tmp=$(curl -s -X POST "http://localhost:$PORT/api/todos" -H 'Content-Type: application/json' \
  -d '{"title":"lru-invalidate","priority":1}')
tid=$(printf '%s' "$tmp" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
oic_hdrs=$(curl -s -o /dev/null -D - -H "Cache-Control: only-if-cached" "http://localhost:$PORT/api/todos")
printf '%s' "$oic_hdrs" | head -1 | grep -q "504" || fail "only-if-cached after POST -> $(printf '%s' "$oic_hdrs" | head -1) (want 504 MISS)"
printf '%s' "$oic_hdrs" | grep -qi "^Cache-Control: no-store" || fail "504 lost no-store"
printf '%s' "$oic_hdrs" | grep -qi "^X-Cache: MISS" || fail "504 lost X-Cache MISS"
printf '%s' "$oic_hdrs" | grep -qi "^ETag:" && fail "504 must not carry ETag" || true
curl -s -X DELETE "http://localhost:$PORT/api/todos/$tid" >/dev/null
# max-stale tracked but inert at an origin: validators still govern
code=$(curl -s -o /dev/null -w '%{http_code}' -H "If-None-Match: $etag" -H "Cache-Control: max-stale=60" "http://localhost:$PORT/api/todos")
# (etag may be stale after the POSTs above; a 200 or 304 both prove no hang)
[ "$code" = 200 ] || [ "$code" = 304 ] || fail "INM + max-stale=60 -> $code (want 200/304, inert)"
# Single item: private/max-age=5 + body-derived Last-Modified.
new=$(curl -s -X POST "http://localhost:$PORT/api/todos" -H 'Content-Type: application/json' \
  -d '{"title":"cache-check","priority":2}')
nid=$(printf '%s' "$new" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
[ -n "$nid" ] || fail "cache fixture create: $new"
one_hdrs=$(curl -s -o /dev/null -D - "http://localhost:$PORT/api/todos/$nid")
printf '%s' "$one_hdrs" | grep -qi "^Cache-Control: private, max-age=5, must-revalidate, stale-while-revalidate=15" || fail "single Cache-Control"
printf '%s' "$one_hdrs" | grep -qi "^Last-Modified: .* GMT" || fail "single Last-Modified missing"
printf '%s' "$one_hdrs" | grep -qi "^ETag: W/" || fail "single ETag missing"
postcc=$(curl -s -o /dev/null -D - -X POST "http://localhost:$PORT/api/todos/$nid" \
  -H 'Content-Type: application/json' -d '{"done":true}' | awk -F': ' 'tolower($1)=="cache-control"{gsub(/\r/,"");print $2}')
[ "$postcc" = "no-store" ] || fail "mutation Cache-Control: '$postcc' (want no-store)"
curl -s -X DELETE "http://localhost:$PORT/api/todos/$nid" >/dev/null
pass "Cache-Control/Last-Modified + ETag emit + 304 revalidation + variant isolation"

echo "=== Test 6: errors & guards ==="
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "http://localhost:$PORT/api/todos" \
  -H 'Content-Type: application/json' -d '{not json')
[ "$code" = 400 ] || fail "invalid JSON -> $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "http://localhost:$PORT/api/todos" \
  -H 'Content-Type: application/json' -d '{}')
[ "$code" = 400 ] || fail "empty title -> $code"
code=$(curl -s --path-as-is -o /dev/null -w '%{http_code}' "http://localhost:$PORT/../src/db.c")
[ "$code" = 400 ] || fail "traversal -> $code"
pass "400s (invalid JSON, empty title, traversal)"

echo "=== Test 7: reorder persistence ==="
out=$(curl -s -X POST "http://localhost:$PORT/api/todos" -H 'Content-Type: application/json' -d '{"title":"r1"}')
r1=$(printf '%s' "$out" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
out=$(curl -s -X POST "http://localhost:$PORT/api/todos" -H 'Content-Type: application/json' -d '{"title":"r2"}')
r2=$(printf '%s' "$out" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
curl -s -X PUT "http://localhost:$PORT/api/todos/reorder" -H 'Content-Type: application/json' \
  -d "{\"done\":true,\"ids\":[$r2,$r1]}" | grep -q '"reordered":true' || fail "reorder call"
first=$(curl -s "http://localhost:$PORT/api/todos" | sed -n 's/.*"items":\[{"id":\([0-9]*\).*/\1/p')
[ "$first" = "$r2" ] || fail "reorder order: first=$first want $r2"
pass "reorder persists (r2 first, cross-section done)"

echo
echo "ALL TESTS PASSED!"
