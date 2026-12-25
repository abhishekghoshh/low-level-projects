# 6. Test Cases & Verification Script

[← Back to README](../README.md)

Automated ladder mirroring `../huffzip` (see the ladder below for the canonical guide): `make test-unit` (123 checks) → `make test` → `make test-full` → `make stress-san`. All four pass on macOS/Linux; run them in order before submitting.

```mermaid
flowchart LR
    U["C unit tests<br/>make test-unit<br/>123 checks · per-module"] --> Q["Quick check<br/>make test"]
    Q --> I["Integration suite<br/>make test-full<br/>real binary + HTTP"]
    I --> S["Diagnostics (as needed)<br/>make stress-san · Valgrind · perf"]
    S --> R{"all green?"}
    R -- "yes" --> OK["safe to submit"]
    R -- "no" --> FIX["fix · smallest failing<br/>module first"]
    FIX --> U
```

### How to Run the Tests

```sh
make test-unit     # test_http 27 · test_rest 21 · test_json 26 · test_db 32 · test_integration 17
make test          # build/server exists and is executable
make test-full     # tests/test_http11_server.sh: static · CRUD · chunked · negotiation · errors
make stress-san    # tests/stress_san.sh under ASan+UBSan (needs `make san` objects)
```

The `Error: ...` lines a suite prints during negative tests are **expected** — judge by the `N checks, 0 failed` summary and exit code. The sanitizer harness caught a real bug on first run (a 1-byte over-read of the 406 body literal in `content_negotiation_before`, passed length `74` vs actual `73`) — now fixed via `strlen`.

### Manual verification (quick smoke, do all of these)

```sh
make clean && make                 # zero warnings; build/server created
make run                           # in another terminal (runs ./build/server):
curl -s -X POST localhost:8080/api/todos -H 'Content-Type: application/json' \
  -d '{"title":"t1","description":"d","priority":1}'     # expect 201 + id
curl -s localhost:8080/api/todos                         # expect [ {...} ]
curl -s localhost:8080/api/todos/1                       # expect the todo
curl -s -X PUT localhost:8080/api/todos/1 -H 'Content-Type: application/json' \
  -d '{"done":true}'                                     # expect done:true
curl -s -X DELETE localhost:8080/api/todos/1             # expect {"deleted":true}
curl -s -w ' [%{http_code}]\n' localhost:8080/api/todos/1  # expect 404
curl -s -o /dev/null -w '%{http_code} %{content_type}\n' localhost:8080/  # 200 text/html
curl -s --path-as-is 'http://localhost:8080/../src/business/db.c'  # expect {"error":"Invalid path"} [400]
# NOTE: plain curl normalizes `..` client-side (you'd get 404 on /src/business/db.c);
#   --path-as-is sends the raw path so the server's traversal guard fires.
curl -s -X POST localhost:8080/api/todos -H 'Content-Type: application/json' \
  -d '{}'                                                # expect 400 title required
sqlite3 todos.db 'select id,title,done,priority from todos;'  # (empty after the DELETE above)
```

Expected server log lines per request: `[127.0.0.1] POST /api/todos -> 201 (N us)` (times vary; static-file hits log status `0` — see Known Issues). stdout is block-buffered when redirected to a file, so lines may not appear until the buffer flushes; run with `stdbuf -oL ./server` (or in a terminal) for live logging.

## Test ladder (run in this order)

| Level | Command | What it proves | Time |
| ----- | ------- | -------------- | ---- |
| 1. Unit | `make test-unit` | Each core module correct in isolation (123 checks) | seconds |
| 2. Quick | `make test` | Binary builds and starts | seconds |
| 3. Integration | `make test-full` | Real server on real HTTP traffic (CRUD + static + negotiation) | seconds |
| 4. Diagnostics | `make stress-san` (+ Valgrind/perf) | Memory safety, UB, leaks, corruption resistance | minutes |

All four must pass before submitting. A failure at level *N* means the bug is in that module — fix the smallest failing unit first.

Layout under test (mirrors `../huffzip`):

```
src/main.c        entry/wiring only — excluded from unit-test links
src/core/http.c   wire layer      → tests/test_http.c
src/core/rest.c   framework       → tests/test_rest.c
src/core/json.c   JSON AST parser → tests/test_json.c
src/business/db.{h,c} SQLite store → tests/test_db.c
src/business/todo_handlers.c + interceptors.c → (via test_integration)
(end-to-end via real binary)      → tests/test_integration.c + tests/test_http11_server.sh
```

## Level 1 — C unit tests (`make test-unit`)

One binary per core module under `tests/`, linked against the library objects (`build/core/*.o` — everything except `main.c`). Each counts checks with a `chk(cond, "name")` helper, prints `test_<name>: N checks, M failed`, and exits non-zero on any failure. (`-Isrc/core` is in `CFLAGS` so `#include "db.h"`/`"json.h"` resolve.)

| Binary | Checks | Covers |
| ------ | ------ | ------ |
| `test_http` | 27 | init/free, header/query lookup, MIME, `socketpair` parse (Content-Length + chunked/ext/trailer, keep-alive, oversized → `-2`, malformed → `-1`), buffered-chunked + streaming (`headers`/`chunk`/`finish`) framing |
| `test_rest` | 21 | `rest_negotiate_accept`: q-values, wildcards, tie-breaks, `q=0` exclusion, absent/garbage→JSON; MIME mapping |
| `test_json` | 26 | all types, escapes + surrogate pairs → UTF-8, 12 invalid inputs + trailing garbage rejected, len-bounded unterminated string |
| `test_db` | 32 | temp-DB CRUD: create→get, list shape/escaping (quotes/backslash), update/delete found/not-found, `todo_to_json` tab/quote escaping |
| `test_integration` | 17 | real server: static + traversal 400, CRUD, chunked in/out, negotiation (JSON/plain/406), invalid JSON 400 |

Run one suite alone:

```sh
make build/test_json && ./build/test_json
```

> `Error: ...` lines printed during negative tests are **expected** — judge by the `N checks, 0 failed` summary and exit code.

**Conventions for new unit tests:**

- No external framework; plain `check()` helper copied per file.
- Known-answer vectors must be machine-verified before embedding.
- Use `socketpair()` for wire tests and temp DBs under `build/` — never the dev `todos.db`, never port 8080 in unit tests.
- Scratch dirs must never share a name with a test binary (e.g. `build/test_db_data/`, not `build/test_db/`).

## Level 2 — Quick check (`make test`)

Confirms `build/server` exists/executable. (The full compress→decompress-style round-trip for a server is level 3.)

## Level 3 — Integration suite (`make test-full`)

`tests/test_http11_server.sh` drives the real binary (honors `$SERVER` to test another build; artifacts under `build/test_http/`, run from the project root so `./public` resolves):

1. `GET /` → 200 HTML; `/styles.css`, `/app.js` MIME types.
2. CRUD: POST → GET list/one → PUT → DELETE → GET 404.
3. Negotiation: JSON default, plain via q-values, XML → 406, static unaffected.
4. Chunked: chunked POST body (extensions/trailers), chunked list response.
5. Errors: invalid JSON → 400, empty title → 400, traversal → 400, oversized → 400.
6. Concurrency smoke: parallel clients (keep-alive + separate connections).

Ends with `ALL TESTS PASSED!`. **Corrupt mid-payload / malformed on purpose**, never depend on tail bytes.

---

## Adding tests — checklist

- [ ] `tests/test_<module>.c` per `src/core/` module (linked vs lib objects)
- [ ] Every rejection path has a negative test (400/404/405/406, clean close)
- [ ] Integration: static · CRUD · chunked in/out · negotiation · errors · concurrency smoke
- [ ] `tests/stress_san.sh` adapted: corpus + mutations, 1/42/43 discipline, OS-gated leak detection
- [ ] Record check counts here and in §6 of the docs; keep them honest

---

[← Back to README](../README.md)
