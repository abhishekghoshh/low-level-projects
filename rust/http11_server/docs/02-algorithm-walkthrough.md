# 2. Algorithm Walkthrough

[← Back to README](../README.md)

The algorithms that carry observable behaviour, ported step-for-step from C. Socket-level details (byte-wise reads, EINTR retries, framing) are in §1/§3; this file covers the *logic*.

## 1. Content negotiation (`core::rest::negotiate_accept`)

Port of `rest_negotiate_accept` (C `rest.c`). Input: the raw `Accept` header (`None` when absent).

1. Absent/empty → `Json` (C default).
2. Split on `,` (max 32 ranges, C cap). For each range: split off `;params`; scan params for `q=` (case-insensitive key, like `strncasecmp(pt,"q=",2)`); default `q = 1.0`. Lowercase the range; a range without `/` is *skipped* (garbage tolerance). Specificity: `*/*` = 1, `type/*` = 2, exact = 3.
3. No valid ranges → `Json` (C `count == 0` default; e.g. `Accept: garbage`).
4. Best range = highest `q` among `q > 0`; ties break by higher specificity, then earlier order.
5. Map the winner: `application/json`, `application/*`, `*/*` → `Json`; `text/plain`, `text/*` → `TextPlain`; anything else → `Unsupported` (→ 406). If every range has `q <= 0` → `Unsupported`.

```mermaid
flowchart TD
    A["Accept header (or absent)"] --> B{"empty?"}
    B -- yes --> J["Json (default)"]
    B -- no --> C["parse ranges: q, specificity, order"]
    C --> D{"any valid range?"}
    D -- no --> J
    D --> E{"best q>0 ?"}
    E -- none --> U["Unsupported -> 406"]
    E -- best --> F{"best type/subtype"}
    F -- application json/* or */* --> J
    F -- text plain/* --> P["TextPlain"]
    F -- other --> U
```

The negotiation interceptor (`business::interceptors::content_negotiation_before`) short-circuits `Unsupported` with the C 406 body *before* the handler runs — and sets `Vary: Accept` on that 406 too (matching C, where the after-hook path kept it; the shell smoke asserts it). Supported API responses carry `Vary: Accept`. Non-`/api/` paths skip negotiation entirely (static unaffected).

## 2. Plain-text transcoding (`core::plain::json_to_plain_text`)

Port of `json_to_plain_text` (C `interceptors.c`). The handler still emits JSON; the after-hook rewrites the buffered body in place:

- `{"error": "…"}` → `error: …\n`
- List envelope (`items` + `total`) → `count: <total>\n` then one `- [#<id>] <title> (done=<bool>, priority=<n>)\n` per item.
- Bare array → same list rendering (C legacy shape).
- Entity (object with `title`) → field-per-line: `id/done/title/description/priority/due_at/last_modified_timestamp`, with `due_at` formatted `YYYY-MM-DD HH:MM` local when `> 0`, else `N/A` (C `localtime_r`+`strftime`; Rust: `libc::localtime_r` `tm_gmtoff` offset + arithmetic civil-date conversion, no chrono).
- Anything else/unparseable → verbatim copy.

Because the response body is buffered (C-style), a chunked list that gets transcoded *stays chunked* (1024-byte frames of the plain text) — the framing deviation the old framework port had is gone (§9).

## 3. List ordering, search, pagination (`business::db::TodoStore::list_page`)

Port of `db_todo_list_page` (C `db.c`):

1. Normalize: `page < 1 → 1`, `per_page < 0 → 0` (0 = all). `TodoFilter::default()` is the C "everything" filter (`done_filter = -1`, `page = 1`, `per_page = 0`) — deliberately *not* the derived i32 zeros.
2. Build a shared `WHERE`: `done = <0|1>` when filtering; search adds `(title LIKE ? ESCAPE '\' OR description LIKE ? ESCAPE '\')` with the term wrapped `%term%`. Rust additionally escapes `\ % _` in the term so search matches literally (C bound the raw term; behaviour differs only for terms containing `%`/`_` — §9).
3. `COUNT(*)` over the same WHERE → `total`; `total_pages = ceil(total/per_page)` floored at 1 (1 when `per_page = 0`).
4. Slice: `ORDER BY (sort_order IS NULL OR sort_order < 0) ASC, sort_order ASC, last_modified_timestamp DESC, id DESC` with `LIMIT/OFFSET` when paginating. Manual rank first (unranked -1 last), then newest-modified, then id — drag order survives reloads while untouched rows stay newest-first.

The handler wraps the page as `{"items":[…],"total":N,"page":P,"per_page":M,"total_pages":T}` and sets `res.chunked = true`; `send_response` then splits the buffered body into ≤1024-byte frames (C's split size).

## 4. Reorder (`TodoStore::reorder`)

Port of `db_todo_reorder` (C `db.c`): inside one transaction, `UPDATE todos SET sort_order = index*1024, done = ? WHERE id = ?` for each listed id in order (1024-step gaps leave room for future inserts between neighbours; setting `done` makes cross-section drops complete/reopen the card). Unlisted rows keep their rank. Empty `ids` is a no-op success. Any failure rolls the transaction back. The route is registered before `/:id` so `PUT /api/todos/reorder` never parses as an id.

```mermaid
flowchart TD
    A["PUT /api/todos/reorder {done, ids}"] --> B{"valid object?"}
    B -- no --> E1["400 Invalid JSON body"]
    B -- yes --> C{"ids is array?"}
    C -- no --> E2["400 ids array is required"]
    C -- yes --> D["BEGIN; per id: sort_order=i*1024, done; COMMIT"]
    D --> OK["200 {reordered:true}"]
    D -- error --> RB["ROLLBACK -> 500"]
```

## 5. JSON defaults & partial update (`business::todo_handlers`)

Serde replaces the C JSON AST; the *rules* are the C rules:

| Operation | Rule |
|---|---|
| POST | `title` required (empty → `400 title is required`); `description` default `""`; `done` default `false`; `priority` default `2`; `due_at` default `0`; wrong-typed fields fall back to defaults (C `json_get_*`). New rows: `sort_order = -1`, timestamp = now. → `201` + created row. |
| PUT `/:id` | Existence checked **first** (404 before body validation, C order). Present fields overwrite (`title`, `description`, `done`, `priority`); `due_at` overwrites iff the key is *present* — explicit `0` clears, absent keeps (`Map::contains_key`, C `json_object_get`). Timestamp refreshed. |
| Errors | Invalid/non-object JSON → `400 {"error":"Invalid JSON body"}`; missing id → `404 {"error":"TODO not found"}`; DB failure → `500`. |
| `\u` escapes | `serde_json` decodes `\uXXXX` incl. surrogate pairs to UTF-8 (C hand-decoded them too). |

## 6. Wire parsing details (`core::http::parse_request`)

Port of `http_parse_request` + `read_chunked_body`, step for step:

- **Request line**: split on space/tab/CR/LF runs (strtok semantics); method capped at 15 chars, target/path at 1023 (C snprintf bounds); missing token → parse failure → silent close.
- **Path/query**: target split at the first `?`; query pairs are `&`-separated `k=v` (pairs without `=` skipped), both sides URL-decoded (`+`→space, `%XX`→byte, invalid `%` literal); path URL-decoded. Max 32 query pairs, 64 headers (colon-less header lines skipped, keys/values trimmed).
- **Keep-alive**: HTTP/1.0 ⇒ only `Connection: keep-alive`; else unless `Connection: close` (case-insensitive exact value, C `strcasecmp`).
- **Body**: a `chunked` Transfer-Encoding token (comma-split, trimmed, case-insensitive) wins over Content-Length. Chunked: hex size line (`;ext` stripped) → payload → CRLF; `0` chunk → trailers to the blank line; cumulative > 4 MiB → `ParseError::Oversized` the moment the size line is seen (the rest is not drained — the connection closes after the 400 anyway). Content-Length: exact read; unparseable ⇒ 0 (C `strtoull` degrade); > 4 MiB → Oversized; short read → failure.
- **Oversized** (`400 {"error":"Payload too large"}`, close) is the C `-2` path, now reachable again (the framework port 413'd, §9).

## 7. Traversal guard & static serving (`core::http::serve_static_file`)

C URL-decodes the path, then rejects any path containing the substring `..` with `400 {"error":"Invalid path"}` (sent with `Connection: close`) before touching the filesystem. Rust is identical, including percent-encoded dots (`/%2e%2e/...` decodes to `/../...` upstream and hits the same check). `/` maps to `/index.html`; missing files/directories return `NotFound` so dispatch falls through to `404 {"error":"Not Found"}` (C behaviour). MIME comes from the same extension table as C `http_guess_mime_type` (`.txt` included — C has it; the old framework port's table lacked it, §9). Unlike C, a served file on a keep-alive connection does not end the connection: byte-wise reads never over-consumed, so the loop continues (an improvement, noted in §9).
