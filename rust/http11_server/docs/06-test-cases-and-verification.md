# 6. Test Cases & Verification Script

[← Back to README](../README.md)

Test ladder, mirroring the C suite's levels:

1. **Unit** (`--lib` + bin unit tests): wire parsing over `socketpair` (request line, headers/query, Content-Length, chunked+extensions+trailers, keep-alive rules, oversized both ways), response framing bytes, MIME table, negotiation table, router matching + interceptor order/short-circuit, plain-text formats, store CRUD/pagination/search/sort/reorder/migration, handler shapes via in-process `Context`, cache policy/ETag/ IMS/request-CC matrices, LRU promote/evict/invalidate + SWR pool dedup/bounded-queue, drain registry growth + forced shutdown counts + global-cap parking (`core::server` tests).
2. **Raw wire** (`tests/raw_wire.rs`, real listener + libc client): literal status lines/Content-Length, chunked list framing + terminator (no Content-Length), entity Content-Length, keep-alive 2nd-request-same-connection, HTTP/1.0 close, malformed close, oversized → 400, chunked POST (extension+trailer, split chunks), negotiation on the wire, traversal 400 (raw + percent-encoded), static `/`, unknown → 404 JSON, full CRUD + reorder over raw sockets, graceful-shutdown port-closed.
3. **Shell smoke** (`tests/test_http11_server.sh`): the release binary + curl end-to-end (static, CRUD, chunked in/out, negotiation, 400s, traversal 400, reorder, SIGTERM exit 0).

## Run

```bash
make test                                   # cargo test (73 tests)
make test-full                              # release build + curl smoke
cargo test                                  # direct
cargo test --release                        # optimised run
cargo clippy --all-targets -- -D warnings   # must be clean
cargo fmt --all -- --check                  # must be clean
```

Latest verified state: **73 tests pass** (54 lib unit + 1 bin unit + 18 raw-wire), `cargo clippy -D warnings` clean, `cargo fmt --check` clean, shell smoke all-pass including the cache parity block and SIGTERM-drain-exit-0. `make test-drain` / `make test-queue` select the C-named harnesses (server registry/cap unit tests; route queue wire tests). TSan has no stable equivalent (`-Z sanitizer` is nightly) — `cargo test` is the harness; see the Makefile note.

## Banned-identifier gate (must stay zero)

The from-scratch rule is enforced by grep — run it after any change:

```bash
grep -rnE 'axum|tokio|hyper|tower|TcpListener|TcpStream|std::net' \
  src/ tests/ Cargo.toml   # expect: no hits
cargo tree                 # expect: rusqlite/serde/serde_json/libc only (+their deps)
```

## Test inventory

| File | Tests | Covers (C counterpart) |
|---|---|---|
| `src/core/http.rs` | `parse_simple_get_with_query_and_headers`, `parse_post_content_length`, `parse_chunked_with_extensions_and_trailers`, `parse_chunked_split_chunks_and_crlf_consumed`, `keep_alive_rules`, `url_decode_and_query_edges`, `oversized_content_length_rejected`, `oversized_chunked_rejected`, `malformed_request_line_fails`, `mime_table_matches_c`, `response_framing_bytes_on_socketpair`, `chunked_framing_bytes_on_socketpair`, `set_json_status_phrases`, `set_header_replaces_case_insensitively` | `test_http.c` parse/framing |
| `src/core/rest.rs` | `router_matches_params_and_counts`, `negotiate_table`, `interceptor_order_before_forward_after_reverse`, `interceptor_short_circuit_skips_handler_but_runs_executed_afters`, `unmatched_route_is_404_json` | `test_rest.c` |
| `src/core/plain.rs` | `entity_list_error_and_fallback_formats`, `due_formatting_epochs` | `interceptors.c` formats |
| `src/business/db.rs` | `crud_round_trip_and_not_found`, `pagination_search_and_done_filter`, `sort_rank_then_modified_then_id_and_reorder_cross_section`, `migration_is_idempotent_and_legacy_schema_upgrades`, `max_timestamp_tracks_collection_and_wal_checkpoint` | `test_db.c` |
| `src/core/lru_cache.rs` | `put_get_round_trip_deep_copy_both_ways`, `replace_keeps_size_and_promotes`, `lru_eviction_promotion_and_prefix_invalidation`, `swr_pool_dedup_async_rebuild_and_destroy`, `swr_bounded_queue_refuses_overflow` | `test_lru.c` |
| `src/core/server.rs` | `registry_growth_and_clean_timed_drain`, `drain_timeout_force_shutdown_counts_lingerers`, `global_cap_parks_accept_and_raise_admits`, `stop_is_idempotent_and_destroy_after_stop_is_safe`, `socketpair_round_trip_via_dummy_callback` | `test_http_drain.c` |
| `src/business/todo_handlers.rs` | `parse_object_rejects_non_objects_and_garbage`, `envelope_shape_matches_c`, `priority_done_due_at_json_defaults`, `handlers_via_context_create_get_update_delete` | `test_json.c` + handler shapes |
| `src/business/interceptors.rs` | `api_path_prefix_matches_c_strncmp`, `negotiation_before_406_and_vary`, `negotiation_after_transcodes_only_when_plain`, `common_headers_sets_x_framework`, `logger_stamp_round_trip_no_leak_panic`, `fnv1a_known_answer_vectors`, `etag_token_normalization_and_lists`, `http_date_format_parse_round_trip_and_malformed`, `request_cache_control_parsing_matrix`, `cache_policy_list_single_mutation_and_errors`, `conditional_304_precedence_and_request_directive_suppression`, `only_if_cached_hit_miss_and_mutation_invalidation`, `refresh_rebuilds_byte_identical_snapshots`, `swr_window_tags_stale_revalidating_then_hit` | C interceptor hooks + `test_lru.c` refresh shape |
| `src/core/rest.rs` (queue) | covered over the wire in `tests/raw_wire.rs` (`route_queue_*`) | `test_route_queue_timeout.c` |
| `src/main.rs` | `config_defaults_when_env_absent` | wiring config |
| `tests/raw_wire.rs` | `chunked_request_with_extension_and_trailer`, `list_response_is_chunked_without_content_length`, `literal_wire_framing_status_and_lengths`, `keep_alive_second_request_same_connection`, `http10_closes_and_malformed_closes`, `oversized_body_gets_400_payload_too_large`, `traversal_and_unknown_and_static`, `negotiation_over_the_wire`, `full_crud_and_reorder_over_raw_sockets`, `graceful_shutdown_closes_port`, `cache_control_etag_last_modified_and_304_over_wire`, `request_directives_suppress_304_over_wire`, `only_if_cached_hit_then_mutation_miss_over_wire`, `single_swr_stale_revalidating_then_hit_over_wire`, `route_queue_admits_waiter_on_release_200`, `route_queue_timeout_429_with_retry_after`, `route_queue_shutdown_wakes_waiter_with_503`, `global_thread_cap_parks_third_connection_over_wire` | raw-socket suite + `test_route_queue_timeout.c` shapes |
| `tests/test_http11_server.sh` | 7 curl scenarios incl. cache Test 5 parity + SIGTERM | C shell smoke, Test 5 verbatim |

## Manual verification snippets

```bash
make test-full                    # full curl smoke (incl. chunked headers)
curl -s -i -N localhost:8080/api/todos | head   # Transfer-Encoding: chunked
curl -s --path-as-is localhost:8080/../src/main.rs   # 400 Invalid path
kill -TERM <server-pid>; echo $?    # 0 after drain
```

## Flake notes

- Raw-wire tests use `Connection: close` + read-until-EOF for one-shot requests; keep-alive tests read exact framed responses. Do not half-close before reading — the server may treat an early FIN as a reset (same caution as the C suite).
- `db.rs` temp stores use a per-call sequence tag so parallel tests never share one file (a same-nanosecond collision previously caused a ReadOnly flake; fixed and regression-guarded by design).
- The graceful-shutdown test probes the port with bounded retries (3 s) rather than assuming instant refusal.
