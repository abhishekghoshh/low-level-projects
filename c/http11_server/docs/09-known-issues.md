# Known Issues

[← Back to README](../README.md)

## macOS: sqlite3 headers/libs not found

Apple clang (also invoked as `gcc`) may not search Homebrew by default, and some SDKs ship no `sqlite3.h` — builds then fail with `'sqlite3.h' file not found` or `library not found for -lsqlite3`:

```bash
brew install sqlite
make CFLAGS="-std=c23 -O2 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -I$(brew --prefix sqlite)/include" \
     LDFLAGS="-L$(brew --prefix sqlite)/lib -lsqlite3 -lpthread"
# or via pkg-config:
gcc -std=c23 -O2 -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc src/*.c -o server \
  $(pkg-config --cflags --libs sqlite3) -lpthread
```

The same trap applies to OpenSSL in sibling projects — the workspace `Makefile`s auto-detect via `pkg-config`/Homebrew prefixes (see `AGENTS.md` §9.3); this project's Makefile is intentionally minimal (`?=` overrides), so pass the flags above on macOS.

## Other known limitations

- **Fixed port/database:** port `8080`, `./public`, and `todos.db` are hard-coded in `main.c` — run from the project root; change `rest_app_init`/`db_init` call sites to parameterize.
- **Single global DB handle:** `g_db` is process-global, opened `SQLITE_OPEN_FULLMUTEX` (serialized) so request threads + LRU refresh workers can share it safely; concurrent writes still contend under load — consider WAL mode or a connection pool for scale. Shutdown order matters: drain/join request threads, then `cache_lru_destroy()` (joins workers), then `db_close()`.
- **JSON parser limits:** full recursive-descent AST (`src/json.*`) with `\uXXXX` surrogate-pair UTF-8 decoding, but numbers are `double` (large integers lose precision), duplicate object keys keep the first match, and deeply nested input (**no depth cap**) can exhaust the stack — treat hostile bodies accordingly.
- **`?done=` filter is a no-op:** parsed in `handle_list_todos` but the unfiltered list is returned; filtering is left to the frontend.
- **LRU response cache never expires by age:** entries are evicted only by capacity (LRU, 256) or `/api/` mutation invalidation — `only-if-cached` HITs can return arbitrarily old snapshots (Age grows unboundedly). Fine for this single-process demo; a real deployment would honor `max-age`/`stale-while-revalidate` windows at lookup. Query strings are not part of the cache key (`/api/todos?page=…` variants share the bare-path entry).
- **Static serving slurps whole files** into memory and the traversal guard is a substring `..` check — adequate for the demo `public/` assets, not a hardened static file server. No `Range` support, and static sends carry no caching headers on the wire: `http_serve_static_file` sends directly (status 0 sentinel), so the cache after-hook's `public, max-age=3600` lands only on the dispatcher's response object (e.g. a later 404 fallthrough), never on the actual file response — and no `ETag`/`Last-Modified` either. Dynamic GET/HEAD 200s do get the full treatment (Cache-Control + Last-Modified + weak ETag + `If-None-Match`/`If-Modified-Since` → 304); keep-alive is handled per-connection in `client_thread`.
- **Shutdown is graceful but bounded:** `SIGINT`/`SIGTERM` drain in-flight requests for up to `HTTP_SHUTDOWN_DRAIN_SECONDS` (5s), then force-close stragglers; a second signal exits `1` immediately. Slow clients are bounded by the 5s recv / 10s send socket timeouts. (Fixed from the previous SIGINT-only, detached-thread behavior.)
- **Log quirks:** (a) stdout is block-buffered when redirected — use `stdbuf -oL ./server` for live request logs; (b) static-file hits log status `0` (the dispatcher sets `status_code=0` after a static send to suppress a double response, and the logger prints that verbatim); (c) after a static send the keep-alive loop may emit a second empty `HTTP/1.1 0 OK` header block — harmless for browsers/`curl`, but worth knowing if you add raw-socket tests.

[← Back to README](../README.md)
