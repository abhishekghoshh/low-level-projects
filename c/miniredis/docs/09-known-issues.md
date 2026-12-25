# 9. Known Issues & Limitations

[← Back to README](../README.md)

## 9.1 Bugs found & fixed during bring-up (all regression-tested)

| Bug | Root cause | Fix |
|---|---|---|
| Corrupt simple replies (`\x00PONG`) | `sds_make_room_for` memcpy'd from the stale pre-realloc `s` | copy from the new block's old offset; same-type path relies on realloc preservation |
| Overlapping header widening | `memcpy` where dest is a few bytes past src in the same block | `memmove` in the widening path |
| UBSan misaligned header access | `sdshdr32/64` members accessed at odd offsets | all header field access via `memcpy` helpers (`sds_read/write_field`) |
| Padded `sizeof(hdr)` mismatch | `sizeof(sdshdr16/32/64)` = 6/12/24, not 5/9/17 — flags byte landed at the wrong offset | explicit `2*w+1` header sizes, never `sizeof` |
| `%lld` printed literally | `resp_integer` used printf verbs `sdscatfmt` doesn't implement | `sdscatfmt` `%i/%I/%U` verbs; serializers switched to `%i` |
| Partial-command crash | `resp_argv_free` freed uninitialized slots on the INCOMPLETE path (`argc` preset to full count) | zero-init argv; `argc` counts parsed elements only |
| HTTP 404s | route length constants miscounted (`/api/stats` = 10, `/api/keys/` = 10) | corrected lengths/prefix offsets |

The smoke suite (doc 08) covers every row; the ASan build runs it clean.

## 9.2 Platform quirks

- **macOS (`kevent`)**: the timeout parameter is `struct timespec*` (not `timeval`) — the kqueue backend converts. Apple `gcc` is clang; no Homebrew deps are needed (pthread only).
- **Orphaned test servers**: `make clean` deletes `build/` including pid files of debug servers started by hand — if a smoke run fails with stale-state symptoms (values surviving "fresh" restarts), check for a listener with `lsof -nP -iTCP:6399` and kill it.
- **Linux backend** (`ae_epoll.c`) is written to the same API and shares the timer scheduler verbatim, but was compiled/tested here only via the kqueue path — treat first Linux run with the smoke suite before trusting it.

## 9.3 Deliberate simplifications (documented deviations)

- **Hashing is FNV-1a**, not SipHash: fast and fine for a local teaching server; unsafe against adversarial hash-flooding.
- **Eviction is approximate** (sample 5/round); LFU increments are log-probabilistic with a cheap hash instead of `rand()`.
- **Default policy is `volatile-lru`** (upstream Redis: `noeviction`).
- **`ZRANGE` is index-based only** (no BYLEX/BYSCORE/REV); **`KEYS` returns sorted** output (Redis: unordered) for determinism.
- **Skiplist** has no backward links or span counters (range-by-rank is a walk).
- **`daemonize`** is a bare fork+setsid (stdio stays attached).
- **Shutdown-save** fires only when save points are configured, the keyspace is dirty, and a point is satisfied (`config_should_snapshot`).
- **Inline (telnet) commands** support a restricted quoting subset.
- `INFO` reports `connected_clients:1` (the loop doesn't track a client registry — honest simplification, documented here).
- No clustering, replication, ACLs, modules, scripting, or >1 DB.

## 9.4 Contributing / good first tasks

1. **Unit harness**: `tests/test_<module>.c` binaries linked against everything except `main.o` (`LIB_OBJS` parity), `check()`-counted. Best first targets: RESP parser edge cases (split CRLF, bad lengths), sds growth across the 255/65535 boundaries, dict rehash under load, RDB corrupt-input rejection.
2. **Linux epoll smoke** on a real Linux host (CI matrix entry).
3. `ZRANGE BYSCORE`, `SCAN`, and a real client registry for INFO.
