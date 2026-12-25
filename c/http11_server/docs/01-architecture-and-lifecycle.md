# 1. Architecture & Request Lifecycle

[← Back to README](../README.md)

From-scratch HTTP/1.1 REST todo server in C23: POSIX sockets + pthreads, a tiny REST framework with Chain-of-Responsibility interceptors, SQLite storage, and a Materialize frontend served from `public/`.

> **Workspace standards:** [`../../../AGENTS.md`](../../../AGENTS.md) holds the standing rules for all projects here; [`./06-test-cases-and-verification.md`](./06-test-cases-and-verification.md) is the canonical test guide (template: [`../../huffzip/docs/07-test-cases-and-verification.md`](../../huffzip/docs/07-test-cases-and-verification.md)); [`../PROMPT.md`](../PROMPT.md) is the bootstrap prompt distilled from huffzip. Test levels are summarized in §6 ([`./06-test-cases-and-verification.md`](./06-test-cases-and-verification.md)).

Three layers, one module per concern. `http.c` owns the wire format, `rest.c` owns routing/interception, `db.c` owns persistence; `main.c` only wires them together.

```mermaid
flowchart TB
    subgraph NET["src/core/http.c — wire layer"]
        direction LR
        SK["socket/bind/listen<br/>accept loop"] --> TH["detached pthread<br/>per client"]
        TH --> PR["http_parse_request<br/>line + headers + body"]
        PR --> CB["on_request callback"]
        CB --> SN["http_send_response<br/>status + headers + body"]
    end
    subgraph FRAME["src/core/rest.c — framework layer"]
        direction LR
        IB["before-interceptors<br/>head → tail"] --> RT["route match<br/>/api/todos/:id"]
        RT --> ST["GET static fallback<br/>public/"]
        ST --> IA["after-interceptors<br/>reverse order"]
    end
    subgraph DATA["src/business/db.c — storage layer (todo domain)"]
        direction LR
        CRUD["db_todo_*<br/>prepared statements"] --> SQL[("SQLite<br/>todos.db")]
        JSON["todo_to_json<br/>+ JSON escaping"]
    end
    CB --> IB
    RT --> CRUD
    CRUD --> JSON
```

Module map (arrows = "calls"):

```mermaid
flowchart TB
    MAIN["src/main.c<br/>wiring only (routes · interceptors)"] --> REST["src/core/rest.c<br/>dispatch · matching"]
    MAIN --> DB["src/business/db.c<br/>SQLite CRUD"]
    REST --> HTTP2["src/core/http.c<br/>parse · send · static · server"]
    HTTP2 -.-> LIB["POSIX sockets · pthreads"]
    DB -.-> SQLI["libsqlite3"]
```

Request lifecycle for one client connection:

1. `accept()` returns a client fd; the accept loop spawns a **detached pthread** so slow clients never block others.
2. The thread parses requests in a **keep-alive loop** (`http_parse_request`): request line → headers → `Content-Length` body (rejecting > 4 MiB with `-2` → `400 Payload too large`).
3. It invokes the `on_request` callback — for this app, `dispatch_request` in `rest.c`.
4. Dispatch runs **before-interceptors** (registration order), then route matching (`:param` segments capture into `path_params`), then a **GET static-file fallback** under `public/`, else `404`.
5. **After-interceptors** run in reverse order (logger emits `[ip] METHOD path -> status (µs)`), the response is sent once via `http_send_response`, and the loop continues if keep-alive.

```mermaid
sequenceDiagram
    participant C as Client / browser
    participant T as client_thread (http.c)
    participant R as dispatch_request (rest.c)
    participant D as db (SQLite)
    C->>T: GET /api/todos HTTP/1.1
    T->>R: on_request(req, res)
    rect rgb(240,248,255)
        R->>R: before: logger (stamp time)
        R->>R: before: X-Framework header
        R->>D: db_todo_list_json()
        D-->>R: JSON array
        R<<-->>R: handler sets 200 + body
        R->>R: after: logger prints timing
    end
    R-->>T: res
    T-->>C: HTTP/1.1 200 … Connection: keep-alive
    Note over T,C: loop while keep-alive, else close(fd)
```

### Why the directory structure looks like this

The layout mirrors `../huffzip` (see `../../../AGENTS.md` §9.1) with one extra segment for domain logic. Each directory answers a different question — *where does this code change, and who depends on it?*

```text
http11_server/
├── Makefile                  # the ONLY build description (see §4)
├── README.md                 # TOC only — links here, holds no prose
├── docs/                     # ALL human documentation, one topic per file
│   ├── 01-…md                # architecture (this file)
│   ├── 02-…md                # algorithm walkthrough
│   ├── 03-…md                # function reference + imported-functions glossary
│   ├── 04-…md                # build / platforms / releases
│   ├── 05-…md                # API + examples
│   ├── 06-…md                # tests: ladder, unit, shell
│   ├── 07-…md                # diagnostics (sanitizer / Valgrind / perf)
│   ├── 08-…md                # contributing
│   └── 09-…md                # known issues
├── include/                  # PUBLIC core APIs (the contract other code compiles against)
│   ├── http.h                #   wire layer: request/response/server types + helpers
│   └── rest.h                #   framework layer: routes, interceptors, negotiation
├── src/
│   ├── main.c                # wiring ONLY: signals, init, registration, run loop
│   ├── core/                 # generic, reusable, domain-free framework
│   │   ├── http.c            #   sockets, parsing (CL + chunked), sending, static files, threads
│   │   ├── rest.c            #   dispatch, route matching, interceptor chain, Accept negotiation
│   │   └── json.{c,h}        #   recursive-descent JSON parser (header beside source)
│   └── business/             # todo DOMAIN logic (the only part that knows "todo")
│       ├── db.{c,h}          #   SQLite store: schema, CRUD, paging, reorder
│       ├── todo_handlers.c   #   HTTP handlers per route (JSON in/out via db)
│       └── interceptors.c    #   logging, cache (ETag/Cache-Control/Last-Modified), negotiation, headers
├── public/                   # static assets served verbatim (index.html/app.js/styles.css)
├── tests/                    # one unit binary per module + shell suite + stress harness
└── build/                    # generated objects/binaries (gitignored; never hand-edited)
```

Decisions behind it:

- **`src/core/` vs `src/business/`:** core is *mechanism* (how HTTP, routing, and JSON work) with no knowledge of todos — it could serve any REST API unchanged. Business is *policy* (what a todo is, where it lives, how it's rendered). Dependencies flow one way: `main → business → core`; core never includes business headers, so the framework stays extractable and unit-testable in isolation.
- **`src/main.c` is wiring only:** it owns process concerns (signals, init order, route/interceptor registration) and contains **no** handlers or business rules. Swapping domains means rewriting `business/` + a few registration lines, never the framework.
- **`include/` holds only the core contracts:** `http.h`/`rest.h` are what `business/` and `main.c` compile against. Keeping them public (vs. beside sources) makes the dependency direction visible in the tree and lets tests/outside code include the framework without reaching into `src/`. Conversely, `db.h`/`json.h`/`todo_handlers.h`/ `interceptors.h` live **beside their `.c` files** (core/business) because they are module-internal: `json.h` is core-internal, `db.h` is the business layer's private store API, and the handler/interceptor headers exist so `main.c` can register them without defining them. The Makefile adds `-Isrc/core -Isrc/business` so `#include "db.h"` resolves either way.
- **`public/` is data, not code:** the server treats it as an opaque static root (`http_serve_static_file`); nothing in `src/` knows about HTML/JS/CSS. Renaming/restyling the UI never touches C code.
- **`docs/` numbered, one topic per file:** the root `README.md` is a TOC only, so readers land on a single subject (build, API, tests…) without scrolling a monolith; numbering preserves reading order.
- **`tests/` mirrors `src/`:** `test_http`↔`core/http.c`, `test_rest`↔`core/rest.c`, `test_json`↔`core/json.c`, `test_db`↔`business/db.c`, `test_integration`↔the whole binary. Unit tests link every object **except** `main.c` (`LIB_OBJS`), which is precisely why `main.c` must stay wiring-only.
- **`build/` is disposable:** all objects/binaries (incl. per-variant `san/ vg/ perf/` trees) live there and are gitignored; `make clean` removes the whole tree. Nothing hand-written belongs in it.
- **No `lib/`:** the three segments link into one binary; a static library split would add archive/bookkeeping with no consumer.

### Why header files are split this way

Headers are the *contracts* between segments. `include/http.h` declares the wire types (`http_request_t`, `http_response_t`, `http_server_t`) and lifecycle helpers; `include/rest.h` builds on it (`rest_app_t`, routes, interceptors, `rest_context_t`, negotiation). Business headers (`db.h`, `todo_handlers.h`, `interceptors.h`) declare only what `main.c` and the handlers need. This buys three things:

1. **Compile-time dependency enforcement:** `business/` includes `rest.h`/`http.h`, never the reverse — swap the framework and only business code recompiles against the same declarations.
2. **Testability:** unit tests include the public headers and link `LIB_OBJS` without `main.c`, so each module is exercised through its declared API — exactly what the header promises.
3. **Independent evolution:** types/constants (limits like `HTTP_MAX_BODY_SIZE`, route caps) live in one header per layer, so tuning a limit touches one place instead of every `.c`.

### Key design choices

- **Thread-per-connection (joinable, tracked):** simple and correct for a learning server; no thread pool. Threads are joinable and registered (see `track_client` in §3) so shutdown can drain them; shared mutable state is limited to SQLite (which serializes internally), the route table (immutable after init), and the tracked-fd list (mutex-guarded).
- **Chain of Responsibility:** interceptors wrap routing like middleware; `before() == false` short-circuits the handler but the response is still sent (and `after()` still runs for already-executed links).
- **Static-file escape hatch:** unmatched `GET`s fall through to `public/`; `/` maps to `index.html`; any `..` in the path is a `400` (path-traversal guard).
- **Prepared statements everywhere:** all SQL binds parameters — no string-built queries, no SQL injection surface.
- **Ownership discipline:** request headers/query/body and response body (when `owns_body`) are heap-owned and freed by `http_request_free`/`http_response_free` on *every* path, including the payload-too-large early exit.
- **One `main.c`, wiring only:** signals, init order, and registration live there and nowhere else, so a second binary (worker, CLI check) could reuse `core/` + `business/` by linking `LIB_OBJS` without it.
- **Signals set flags; threads do the work:** handlers never call `shutdown`/`close`/`rest_app_stop` — `http_server_stop` (drain + join) runs only from normal code (see §2 Concurrency & shutdown).
- **Timeouts are shutdown infrastructure, not tuning knobs:** the 5s recv / 10s send timeouts in `set_client_timeouts` exist so an idle keep-alive client can never pin a thread past the 5s drain budget; raising them lengthens worst-case shutdown.
- **Limits are compile-time constants:** header/query caps, body size, route/interceptor counts live in `http.h`/`rest.h` so every call site shares one definition and tests can pin the boundaries.
- **POSIX-first, portable by construction:** sockets/pthreads/signals only (no platform SDKs), `-D_POSIX_C_SOURCE=200809L` pins the feature set, and `build/` keeps generated objects out of the source tree. The same `Makefile` therefore builds on Linux (glibc/musl), macOS, and MSYS2/MinGW — see §4.
- **Why SQLite (not a file/JSON store):** atomic transactions (the reorder endpoint), bound-parameter safety, and `LIKE`/ordering in SQL instead of hand-rolled file parsing in every handler.
- **Why a hand-written JSON parser:** zero dependencies beyond libsqlite3, explicit ownership (`json_free` on every path), and surrogate-pair decoding the todo payloads actually need — at the cost of documented limits (numbers are `double`; see §9).

[← Back to README](../README.md)
