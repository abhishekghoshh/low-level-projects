# 2. RESP Protocol (RESP2/RESP3)

[← Back to README](../README.md)

Source: `src/resp/resp.{h,c}`. RESP2 is the default wire format; RESP3 is opt-in per connection via `HELLO 3` (maps for `HELLO`, `MEMORY STATS`, `HGETALL`, `COMMAND DOCS`).

## 2.1 Parser contract

`resp_parse(buf, len, out, consumed)` parses **one** command from the head of the client's accumulated input buffer:

| Return | Meaning |
|---|---|
| `RESP_OK` | `argc`/`argv` filled (each an `sds`); `consumed` = exact byte length |
| `RESP_INCOMPLETE` | more bytes needed (partial TCP read / split CRLF) |
| `RESP_ERR` | protocol violation → reply error + close |

The parser is a *pure function of the buffer* — no streaming state — so pipelining is "parse again at the remainder" and a command split across reads simply stays unparsed until complete (`sds_drop_head` consumes the finished prefix in `main.c`'s `process_resp_input`). Bulk lengths come from the `$` header and content is length-checked before copying: embedded NULs and arbitrary bytes are safe. Limits: `RESP_MAX_ARGC` 1024, `RESP_MAX_BULK` 512 MiB. Null bulks (`$-1`) in argument position become empty strings.

Cleanup discipline (learned the hard way — see doc 09): `out->argc` counts **successfully parsed elements only**, and the argv array is zero-initialized, so the incomplete/error paths free exactly the parsed prefix.

Inline commands (non-`*` first byte) fall back to a line splitter (whitespace tokens, `"..."` groups with `\"`/`\n`/`\t`/`\r` escapes) — enough for `nc`/telnet smoke tests; RESP arrays are primary.

## 2.2 Serialization

All appends go to the client's output `sds`: `resp_simple` (`+`), `resp_error` (`-`), `resp_integer` (`:`), `resp_bulk`/`resp_bulk_sds` (`$`, binary-safe), `resp_null` (`$-1`), `resp_array_len` (`*`), `resp_map_len` (`%`, RESP3), `resp_double` (bulk string of the number in RESP2 framing). Formatting uses `sdscatfmt` with `%i`/`%I`/`%s`/`%S` conversions (doc 03). Every dispatch appends **exactly one** reply.

## 2.3 RESP3 surface

`HELLO [2|3]`:

- RESP2 request → 14-element array (`server,miniredis,version,1.0.0, proto,2,id,1,mode,standalone,role,master,modules,*0`).
- RESP3 request → 7-pair map of the same keys; the connection's `resp3` flag flips so later `HGETALL`/`MEMORY STATS`/`COMMAND DOCS` encode maps.
- Bad version → `-ERR NOPROTO unsupported protocol version`.

Unknown commands reply `-ERR unknown command '<name>', with args beginning with:` (Redis wording).

## 2.4 Worked framing

```text
C: *3\r\n$3\r\nSET\r\n$5\r\nmykey\r\n$5\r\nsplit\r\n   (one send)
   …two sends if TCP splits it — parser waits for the final \r\n…
S: +OK\r\n
C: *2\r\n$4\r\nINCR\r\n$7\r\ncounter\r\n  *1\r\n$4\r\nPING\r\n  (pipelined)
S: :42\r\n+PONG\r\n                                  (order preserved)
```

```mermaid
flowchart TD
    A["bytes in c->inbuf"] --> B{"inbuf[0] == '*'?"}
    B -->|yes| C["resp_parse array"]
    B -->|no| D["resp_parse_inline line"]
    C --> E{"complete?"}
    E -->|no| F["wait for more (EAGAIN loop)"]
    E -->|yes| G["execute_command → 1 reply"]
    G --> H["drop consumed bytes; repeat"]
    D --> G
    E -->|protocol error| I["-ERR Protocol error; close"]
```
