# 6. HTTP API & Web UI

[← Back to README](../README.md)

Sources: `src/web/http_api.{h,c}`, `src/web/ui_assets.h`, sniffing in `src/main.c`. The HTTP surface is multiplexed on the **same port** as RESP (default 6379): the first bytes decide the protocol.

## 6.1 Sniffing (blueprint bug fixed)

A verb counts only as **token + space** with correct length guards — `GET ` needs `len>=4`, `POST ` needs `len>=5`, `DELETE ` needs `len>=7` (the blueprint's `strncmp("POST ", …, 5)` behind a `len>=4` guard read out of bounds; fixed in both `sniff_is_http` and `http_handle_request`). Ambiguous prefixes (`G`, `GE`, `GET`) wait for more bytes instead of guessing; `*` goes straight to RESP.

One request per connection: every response carries `Connection: close` and an exact `Content-Length`; the client is closed once the response flushes (`http_done`).

## 6.2 Routes

| Method & path | Behavior |
|---|---|
| `GET /` | Embedded SPA (`UI_HTML` in `ui_assets.h`, static const — no `public/` dir, no CDN) |
| `GET /api/stats` | JSON: `used_bytes`, `used_memory`, `maxmemory`, `policy`, `keys`, `expires`, command/connection/expired/evicted/hit/miss counters, `rdb_saves` |
| `GET /api/keys` | JSON array of key names, **capped at 200** (`HTTP_MAX_KEYS`, documented) — legacy bare-array shape |
| `GET /api/keys?q=<prefix>` | Typed list `{"keys":[{key,type,ttl}...]}` (prefix-filtered, server-side) |
| `GET /api/keys/<key>` | Typed detail `{key,type,ttl,value\|items\|entries}` (string value; list/set `items` array; hash `entries` object; zset `entries:[{member,score}]`) or 404 `{"error":"not_found"}` |
| `POST /api/keys/<key>` | Sets a string key: JSON `{"value": …}` body, else raw body. Delegates to the dispatcher (`SET`) — so `-OOM` and AOF logging behave identically to RESP |
| `POST /api/keys` | Typed create `{key,type,ttl,value\|items\|entries}` for string/list/set/hash/zset; eviction gate first (`507 {"error":"oom"}`), `400 {"error":"invalid_payload"}` on bad input, `200 {"ok":true}` on success |
| `DELETE /api/keys/<key>` | Delegates to `DEL`; always 200 `{"deleted":1}` or `{"deleted":0}` |
| `HEAD …` | 200 empty (keep-alive probe friendly) |
| anything else | 400/404/405 |

Keys in paths are percent-decoded (`%XX`, `+` → space). JSON output escapes `"`, `\`, and control characters (`\u00XX`).

## 6.3 Threading safety

The HTTP handler runs **in the event loop** (same thread as RESP), so delegating to `execute_command` preserves single-threaded mutation with no adapters or locks (invariant 1/3).

```mermaid
flowchart TD
    A["first bytes on conn"] --> B{"GET␣ / POST␣ / DELETE␣ ?"}
    B -->|no| C["RESP path"]
    B -->|yes| D["http_handle_request"]
    D --> E{"route"}
    E -->|/| F["UI_HTML (embedded SPA)"]
    E -->|/api/stats| G["JSON counters"]
    E -->|/api/keys| H["JSON array (cap 200)"]
    E -->|/api/keys/:key GET| I["detail JSON / 404"]
    E -->|POST| J["execute_command SET"]
    E -->|DELETE| K["execute_command DEL"]
    J --> L["200 {ok:true} / 500 on -OOM"]
    K --> M["200 {deleted:1} / 404"]
```
