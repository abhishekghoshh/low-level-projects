# 8. Testing

[← Back to README](../README.md)

Workspace test ladder (§9.4): quick round-trip → integration against the real binary → sanitizer diagnostics. miniredis implements the first two fully (plus ASan verification); there is no per-module C unit harness yet — modules are exercised end-to-end because the server is the integration surface (see "Good first tasks" in doc 09 for adding `tests/test_<module>.c` linked against everything except `main.o`).

## 8.1 How to run

```sh
make clean && make            # zero warnings (-std=c23 -O2 -Wall -Wextra -Wpedantic)
make test                     # runs tests/smoke_test.sh
bash tests/smoke_test.sh      # same, directly ($PORT overrides the port, default 6399)
make san && bash tests/smoke_test.sh   # ASan+UBSan build under the same suite
```

## 8.2 What the smoke suite asserts

`tests/smoke_test.sh` (bash + embedded python3 RESP client, real binary, scratch under `build/smoke_<pid>/`, EXIT-trap cleanup, wait-for-port loop):

- **RESP correctness (76 python assertions):** PING/ECHO, SET/GET, NX/XX, PX expiry (passive) + TTL/PTTL/PERSIST, INCR/INCRBY/DECR (+ non-integer error), APPEND/STRLEN, WRONGTYPE, wrong-arity, unknown-command errors, lists (`LPUSH/RPUSH/LRANGE/LPOP/RPOP/ LLEN/LINDEX`), sets, hashes (`HGETALL` included), sorted sets (`ZRANGE WITHSCORES`), `KEYS` (glob `*`/`?`/`[]`)/`DBSIZE`/`TYPE`/`EXISTS` (duplicates), `RENAME` (TTL preserved, self/missing), `INFO` (contains `miniredis_version`), `MEMORY STATS/USAGE`, `COMMAND COUNT`, `CONFIG GET maxmemory*`, `CONFIG SET` (valid/invalid/lowering), `BGREWRITEAOF` + mid-rewrite mutation survives restart, `HELLO` RESP2 + RESP3.
- **Framing:** pipelining (two commands, one send), partial read (one command split across two sends with a delay), binary-safe values with embedded NULs.
- **HTTP:** `GET /` contains `miniredis`; `/api/stats` JSON has `used_bytes`; `/api/keys` contains a previously SET key.
- **Persistence:** `SAVE` → kill → restart → `GET` survives (RDB); `--appendonly yes --appendfsync always` variant → kill → restart → `GET` survives (AOF replay).
- **OOM:** a second instance with `--maxmemory 64KB --maxmemory-policy noeviction` filled with 32 KiB values must deterministically produce `-OOM` replies.

Ends with `ALL SMOKE TESTS PASSED!`. Verified results (this machine, macOS/arm64, kqueue backend): **0 warnings** on clean build; smoke **ALL PASSED** on both the normal and ASan builds.

## 8.3 Reading failures

- Exit 1 from the harness with `FAIL: …` → first failing assertion (python prints `ok -`/traceback context per check).
- A sanitizer abort prints ASan/UBSan report to the server log under `build/smoke_<pid>/*/server.log` (scratch is removed on EXIT only for passing runs kept for debugging — re-run with the trap noted).
- "server did not come up" → check the instance log path printed; port collisions are the usual cause (`$PORT` override).

```mermaid
flowchart LR
    A["make clean && make<br/>(0 warnings)"] --> B["make test<br/>smoke_test.sh"]
    B --> C["make san + smoke<br/>(ASan/UBSan clean)"]
    C --> D["manual curl/python<br/>spot checks"]
```
