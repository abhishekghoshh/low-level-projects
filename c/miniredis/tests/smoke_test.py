#!/usr/bin/env python3
"""smoke_test.py — RESP + HTTP verification harness for miniredis.

Driven by tests/smoke_test.sh, which starts ./miniredis-server from a
generated miniredis.conf on an isolated port/temp dir. Covers core RESP
commands, TTL (passive) expiration, runtime CONFIG SET maxmemory/policy
with LRU eviction pressure, INFO + /api/stats persistence counters
(rdb_saves_completed / aof_rewrites_completed / aof_current_size), and
/api/keys CRUD across all five types. Exits non-zero on the first failed
assertion; prints one `ok NN - ...` line per phase otherwise.

With --skip-flush the keyspace is left intact so the shell runner can
restart the server and verify AOF replay + truncated-tail behavior.
"""
import argparse
import json
import os
import socket
import time
import urllib.error
import urllib.parse
import urllib.request

PASS = 0


def check(cond, msg):
    global PASS
    PASS += 1
    if not cond:
        raise AssertionError(f"FAIL {PASS}: {msg}")
    print(f"ok {PASS} - {msg}")


class RespClient:
    """Minimal RESP2 client returning plain Python values.

    Simple strings -> str, errors -> ("ERR", msg) tuples, integers -> int,
    bulk strings -> str (None for null), arrays -> list (None for null).
    """

    def __init__(self, host, port, timeout=3.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()

    def close(self):
        self.sock.close()

    def _read_line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("EOF while reading RESP line")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("EOF while reading RESP bulk payload")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def cmd(self, *args):
        parts = [f"*{len(args)}\r\n".encode()]
        for a in args:
            b = a.encode() if isinstance(a, str) else bytes(a)
            parts.append(f"${len(b)}\r\n".encode() + b + b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self._read_value()

    def _read_value(self):
        line = self._read_line()
        prefix, payload = line[:1], line[1:]
        if prefix == b"+":
            return payload.decode()
        if prefix == b"-":
            return ("ERR", payload.decode())
        if prefix == b":":
            return int(payload)
        if prefix == b"$":
            n = int(payload)
            if n < 0:
                return None
            data = self._read_exact(n)
            assert self._read_exact(2) == b"\r\n"
            return data.decode()
        if prefix == b"*":
            n = int(payload)
            if n < 0:
                return None
            return [self._read_value() for _ in range(n)]
        raise ValueError(f"Unsupported RESP prefix: {line!r}")


def http_json(method, url, payload=None):
    """(status, parsed-body) with a {raw: text} fallback for non-JSON
    error bodies, so status assertions never mask behind decode errors."""
    data = None if payload is None else json.dumps(payload).encode()
    headers = {"Content-Type": "application/json"} if payload is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=3.0) as resp:
            status, raw = resp.status, resp.read().decode()
    except urllib.error.HTTPError as e:
        status, raw = e.code, e.read().decode()
    try:
        return status, json.loads(raw)
    except (ValueError, TypeError):
        return status, {"raw": raw}


def parse_info(info_text):
    out = {}
    for line in info_text.splitlines():
        if ":" in line and not line.startswith("#"):
            k, v = line.split(":", 1)
            out[k.strip()] = v.strip()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--workdir", required=True)
    ap.add_argument("--skip-flush", action="store_true",
                    help="leave keys in place (shell runner verifies AOF restart)")
    args = ap.parse_args()

    base_url = f"http://{args.host}:{args.port}"
    rc = RespClient(args.host, args.port)

    try:
        # 1. Core RESP commands + collections.
        check(rc.cmd("SET", "greeting", "hello") == "OK", "SET greeting")
        check(rc.cmd("GET", "greeting") == "hello", "GET greeting")
        check(rc.cmd("EXISTS", "greeting", "missing") == 1, "EXISTS")
        check(rc.cmd("TYPE", "greeting") == "string", "TYPE string")
        check(rc.cmd("RENAME", "greeting", "greet2") == "OK", "RENAME")
        check(rc.cmd("GET", "greeting") is None, "old name gone after RENAME")
        check("greet2" in rc.cmd("KEYS", "greet*"), "KEYS glob finds greet2")

        check(rc.cmd("LPUSH", "mylist", "b") == 1, "LPUSH")
        check(rc.cmd("RPUSH", "mylist", "c") == 2, "RPUSH")
        check(rc.cmd("SADD", "myset", "m1", "m2") == 2, "SADD")
        check(rc.cmd("HSET", "myhash", "f1", "v1", "f2", "v2") == 2, "HSET")
        check(rc.cmd("ZADD", "leaderboard", "10", "alice", "25", "bob") == 2, "ZADD")
        check(rc.cmd("ZRANGE", "leaderboard", "0", "-1", "WITHSCORES") ==
              ["alice", "10", "bob", "25"], "ZRANGE WITHSCORES")

        mem_stats = rc.cmd("MEMORY", "STATS")
        check(isinstance(mem_stats, list) and "maxmemory" in mem_stats,
              "MEMORY STATS carries maxmemory")

        # 2. TTL expiration (passive on GET).
        check(rc.cmd("SET", "ephemeral", "soon") == "OK", "SET ephemeral")
        check(rc.cmd("EXPIRE", "ephemeral", "1") == 1, "EXPIRE 1s")
        ttl = rc.cmd("TTL", "ephemeral")
        check(isinstance(ttl, int) and 0 <= ttl <= 1, f"TTL in range ({ttl})")
        time.sleep(1.3)
        check(rc.cmd("GET", "ephemeral") is None, "expired key gone (passive)")

        # 3. Runtime CONFIG SET + LRU eviction pressure.
        check(rc.cmd("CONFIG", "SET", "maxmemory-policy", "lru") == "OK",
              "CONFIG SET maxmemory-policy lru")
        check(rc.cmd("CONFIG", "SET", "maxmemory", "128KB") == "OK",
              "CONFIG SET maxmemory 128KB")
        # Keep writing past the first -OOM: eviction is sampled and
        # write-triggered, so continued writes drive converged
        # eviction (and the keyspace must stay near the budget rather
        # than growing unboundedly under pressure).
        ooms = 0
        for i in range(600):
            res = rc.cmd("SET", f"evict:{i}", "x" * 512)
            if isinstance(res, tuple) and res[0] == "ERR" and "OOM" in res[1]:
                ooms += 1
        info = parse_info(rc.cmd("INFO"))
        check(int(info.get("evicted_keys", "0")) > 0,
              f"LRU evicted under pressure ({info.get('evicted_keys')} keys)")
        # The budget bounds the live keyspace: ~600B per 512B-value key
        # (sds+dict+robj overhead) means at most ~210 keys fit in
        # 128KB; without working eviction all 600 attempted keys would
        # be present. used_memory (zmalloc live bytes) additionally
        # includes retained dict capacity and AOF delta buffers, so it
        # is asserted only against a loose sanity ceiling — the
        # keyspace bound is the precise budget check.
        live = rc.cmd("DBSIZE")
        check(isinstance(live, int) and live <= 320,
              f"keyspace bounded by 128KB budget (live={live} keys, ooms={ooms})")
        check(int(info.get("used_memory", "0")) < 512 * 1024,
              f"used_memory sane (<512KB: {info.get('used_memory')})")

        # Restore a comfortable limit for RDB/AOF & HTTP CRUD checks.
        check(rc.cmd("CONFIG", "SET", "maxmemory", "64MB") == "OK",
              "CONFIG SET maxmemory 64MB (restore)")

        # 4. INFO persistence stats & artifact presence. The generated
        # conf uses `save 1 1`, so the 1s scheduler should have fired by
        # now. Write a fresh key first: the eviction phase left an
        # (almost) empty keyspace whose last rewrite legitimately
        # produced a 0-byte AOF, so aof_current_size needs a live
        # append (or a non-empty rewrite) to be > 0.
        check(rc.cmd("SET", "persist:probe", "1") == "OK", "SET persist:probe")
        time.sleep(1.2)
        info_after = parse_info(rc.cmd("INFO"))
        for key in ("rdb_saves_completed", "aof_rewrites_completed",
                    "aof_current_size"):
            check(key in info_after, f"INFO carries {key}")
        check(int(info_after["aof_current_size"]) > 0,
              f"aof_current_size > 0 ({info_after['aof_current_size']})")
        check(os.path.exists(os.path.join(args.workdir, "appendonly.aof")),
              "appendonly.aof exists in workdir")

        # 5. /api/stats + /api/keys CRUD across all five types.
        st, stats = http_json("GET", f"{base_url}/api/stats")
        check(st == 200, "GET /api/stats 200")
        for k in ("rdb_saves_completed", "aof_rewrites_completed",
                  "aof_current_size"):
            check(k in stats and isinstance(stats[k], int),
                  f"/api/stats carries numeric {k}")

        crud_cases = [
            {"key": "ui:str", "type": "string", "ttl": -1, "value": "hello-ui"},
            {"key": "ui:list", "type": "list", "ttl": -1, "items": ["one", "two"]},
            {"key": "ui:set", "type": "set", "ttl": -1, "items": ["a", "b"]},
            {"key": "ui:hash", "type": "hash", "ttl": -1,
             "entries": [{"field": "k1", "value": "v1"}]},
            {"key": "ui:zset", "type": "zset", "ttl": -1,
             "entries": [{"member": "p1", "score": 3.5}]},
        ]
        for body in crud_cases:
            st, res = http_json("POST", f"{base_url}/api/keys", body)
            check(st == 200 and res.get("ok") is True,
                  f"POST /api/keys {body['type']} ({st})")
            st, detail = http_json("GET", f"{base_url}/api/keys/{body['key']}")
            check(st == 200 and detail["type"] == body["type"],
                  f"GET /api/keys/{body['key']} type={body['type']}")

        st, listed = http_json("GET", f"{base_url}/api/keys?q=ui:")
        check(st == 200 and len(listed["keys"]) == 5,
              "GET /api/keys?q=ui: lists 5 keys")

        st, deleted = http_json("DELETE", f"{base_url}/api/keys/ui:hash")
        check(st == 200 and deleted["deleted"] == 1, "DELETE ui:hash")
        st, _ = http_json("GET", f"{base_url}/api/keys/ui:hash")
        check(st == 404, "GET deleted key -> 404")

        # 6. HTTP 507 OOM under noeviction (prev config restored in finally).
        prev_policy = rc.cmd("CONFIG", "GET", "maxmemory-policy")
        prev_maxmem = rc.cmd("CONFIG", "GET", "maxmemory")
        try:
            check(rc.cmd("CONFIG", "SET", "maxmemory-policy", "noeviction") == "OK",
                  "CONFIG SET policy noeviction")
            check(rc.cmd("CONFIG", "SET", "maxmemory", "64KB") == "OK",
                  "CONFIG SET maxmemory 64KB")
            got_507 = False
            for i in range(64):
                st, err_body = http_json(
                    "POST", f"{base_url}/api/keys",
                    {"key": f"oom:blob:{i}", "type": "string", "ttl": -1,
                     "value": "x" * 8192})
                if st == 507:
                    got_507 = True
                    break
            check(got_507, "POST /api/keys -> 507 OOM under noeviction")
        finally:
            if isinstance(prev_maxmem, list) and len(prev_maxmem) == 2:
                rc.cmd("CONFIG", "SET", "maxmemory", prev_maxmem[1])
            else:
                rc.cmd("CONFIG", "SET", "maxmemory", "64MB")
            if isinstance(prev_policy, list) and len(prev_policy) == 2:
                rc.cmd("CONFIG", "SET", "maxmemory-policy", prev_policy[1])
            else:
                rc.cmd("CONFIG", "SET", "maxmemory-policy", "lru")
            # Clean any blob keys that fit before the cap clamped.
            for k in (rc.cmd("KEYS", "oom:blob:*") or []):
                rc.cmd("DEL", k)

        # 7. HTTP 400 on malformed POST /api/keys payloads.
        bad_payloads = [
            {"type": "string", "ttl": -1, "value": "missing-key"},
            {"key": "bad:type", "type": "hyperloglog", "ttl": -1, "value": "x"},
            {"key": "bad:zset", "type": "zset", "ttl": -1,
             "entries": [{"member": "alice", "score": "not-a-number"}]},
        ]
        for body in bad_payloads:
            st, err_body = http_json("POST", f"{base_url}/api/keys", body)
            check(st == 400, f"POST malformed ({body.get('type')}) -> 400 (got {st})")
        raw_req = urllib.request.Request(
            f"{base_url}/api/keys", data=b"{not-valid-json",
            headers={"Content-Type": "application/json"}, method="POST")
        try:
            with urllib.request.urlopen(raw_req, timeout=3.0) as resp:
                raw_status = resp.status
        except urllib.error.HTTPError as e:
            raw_status = e.code
        check(raw_status == 400, f"POST invalid JSON -> 400 (got {raw_status})")

        # 8. HTTP 400 on NaN / non-integer ttl values.
        bad_ttl_bodies = [
            {"key": "bad:ttl:nan-str", "type": "string", "ttl": "NaN", "value": "x"},
            {"key": "bad:ttl:float", "type": "string", "ttl": 1.5, "value": "x"},
            {"key": "bad:ttl:alpha", "type": "string", "ttl": "abc", "value": "x"},
            {"key": "bad:ttl:bool", "type": "string", "ttl": True, "value": "x"},
        ]
        for body in bad_ttl_bodies:
            st, err_body = http_json("POST", f"{base_url}/api/keys", body)
            check(st == 400, f"POST ttl={body['ttl']!r} -> 400 (got {st})")
        nan_raw_req = urllib.request.Request(
            f"{base_url}/api/keys",
            data=b'{"key":"bad:ttl:nan","type":"string","ttl":NaN,"value":"x"}',
            headers={"Content-Type": "application/json"}, method="POST")
        try:
            with urllib.request.urlopen(nan_raw_req, timeout=3.0) as resp:
                nan_status = resp.status
        except urllib.error.HTTPError as e:
            nan_status = e.code
        check(nan_status == 400, f"POST ttl=NaN (raw) -> 400 (got {nan_status})")

        # 9. Concurrent RESP writers + HTTP /api/stats readers under load.
        from concurrent.futures import ThreadPoolExecutor, as_completed

        def resp_worker(worker_id):
            client = RespClient(args.host, args.port)
            try:
                for step in range(25):
                    key = f"conc:{worker_id}:{step}"
                    val = f"w{worker_id}-s{step}"
                    assert client.cmd("SET", key, val) == "OK"
                    assert client.cmd("GET", key) == val
                    assert client.cmd("DEL", key) == 1
                return 25
            finally:
                client.close()

        def stats_worker():
            for _ in range(30):
                st, body = http_json("GET", f"{base_url}/api/stats")
                assert st == 200, (st, body)
                assert isinstance(body.get("rdb_saves_completed", 0), int)
                assert isinstance(body.get("aof_rewrites_completed", 0), int)
                assert isinstance(body.get("aof_current_size", 0), int)
            return 30

        with ThreadPoolExecutor(max_workers=10) as pool:
            futures = [pool.submit(resp_worker, w) for w in range(8)]
            futures.extend(pool.submit(stats_worker) for _ in range(4))
            for fut in as_completed(futures):
                assert fut.result() > 0
        check(True, "concurrent RESP workers + /api/stats polls clean")

        # 10. HTTP 404 for GET and DELETE on nonexistent keys.
        missing_keys = [
            "does:not:exist",
            "missing key/slash",
            "ui:hash",  # already deleted in CRUD checks
        ]
        for mkey in missing_keys:
            encoded = urllib.parse.quote(mkey, safe="")
            st_get, _ = http_json("GET", f"{base_url}/api/keys/{encoded}")
            check(st_get == 404, f"GET missing {mkey!r} -> 404 (got {st_get})")
            st_del, _ = http_json("DELETE", f"{base_url}/api/keys/{encoded}")
            check(st_del == 404, f"DELETE missing {mkey!r} -> 404 (got {st_del})")

        # 11. HTTP 404 after TTL expiration (passive read path).
        exp_key = "ttl:expiring"
        encoded_exp = urllib.parse.quote(exp_key, safe="")
        st, res = http_json(
            "POST", f"{base_url}/api/keys",
            {"key": exp_key, "type": "string", "ttl": 1, "value": "ephemeral-http"})
        check(st == 200 and res.get("ok") is True, "POST ttl:expiring ttl=1")
        st_before, detail_before = http_json("GET", f"{base_url}/api/keys/{encoded_exp}")
        check(st_before == 200 and detail_before.get("value") == "ephemeral-http",
              "GET ttl:expiring before expiry")
        time.sleep(1.3)
        st_after, _ = http_json("GET", f"{base_url}/api/keys/{encoded_exp}")
        check(st_after == 404, f"GET expired key -> 404 (got {st_after})")
        st_del_after, _ = http_json("DELETE", f"{base_url}/api/keys/{encoded_exp}")
        check(st_del_after == 404, f"DELETE expired key -> 404 (got {st_del_after})")

        # 12. HTTP 404 for the old name after RESP RENAME; new name intact.
        old_key = "rename:old"
        new_key = "rename:new"
        check(rc.cmd("SET", old_key, "moved-value") == "OK", "SET rename:old")
        check(rc.cmd("EXPIRE", old_key, "60") == 1, "EXPIRE rename:old")
        check(rc.cmd("RENAME", old_key, new_key) == "OK", "RENAME old->new")
        encoded_old = urllib.parse.quote(old_key, safe="")
        encoded_new = urllib.parse.quote(new_key, safe="")
        st_old, _ = http_json("GET", f"{base_url}/api/keys/{encoded_old}")
        check(st_old == 404, f"GET renamed-away key -> 404 (got {st_old})")
        st_new, detail_new = http_json("GET", f"{base_url}/api/keys/{encoded_new}")
        check(st_new == 200 and detail_new.get("value") == "moved-value",
              "GET renamed key keeps value")
        st_del, _ = http_json("DELETE", f"{base_url}/api/keys/{encoded_new}")
        check(st_del == 200, "DELETE renamed key")

        # 13. RESP RENAME overwrites destination and removes source.
        src_key = "rename:src"
        dst_key = "rename:dst"
        check(rc.cmd("SET", src_key, "from-source") == "OK", "SET rename:src")
        check(rc.cmd("EXPIRE", src_key, "60") == 1, "EXPIRE rename:src")
        check(rc.cmd("SET", dst_key, "stale-dest") == "OK", "SET rename:dst")
        check(rc.cmd("RENAME", src_key, dst_key) == "OK", "RENAME src->dst (collision)")
        check(rc.cmd("EXISTS", src_key) == 0, "source gone after collision RENAME")
        check(rc.cmd("GET", dst_key) == "from-source", "dest overwritten by collision RENAME")
        encoded_src = urllib.parse.quote(src_key, safe="")
        encoded_dst = urllib.parse.quote(dst_key, safe="")
        st_src, _ = http_json("GET", f"{base_url}/api/keys/{encoded_src}")
        check(st_src == 404, f"GET collision source -> 404 (got {st_src})")
        st_dst, detail_dst = http_json("GET", f"{base_url}/api/keys/{encoded_dst}")
        check(st_dst == 200 and detail_dst.get("value") == "from-source",
              "GET collision dest keeps source value")
        st_del, _ = http_json("DELETE", f"{base_url}/api/keys/{encoded_dst}")
        check(st_del == 200, "DELETE collision dest")

        # 14. POST /api/keys type replacement & TTL reset.
        st, _ = http_json(
            "POST", f"{base_url}/api/keys",
            {"key": "morph:key", "type": "string", "ttl": 120, "value": "v1"})
        check(st == 200, "POST morph:key as string ttl=120")
        st, _ = http_json(
            "POST", f"{base_url}/api/keys",
            {"key": "morph:key", "type": "hash", "ttl": -1,
             "entries": [{"field": "a", "value": "1"}]})
        check(st == 200, "POST morph:key replaces type with hash")
        st, detail = http_json("GET", f"{base_url}/api/keys/morph%3Akey")
        check(st == 200 and detail["type"] == "hash" and detail["ttl"] == -1,
              "morph:key is now hash with ttl reset")
        st_del, _ = http_json("DELETE", f"{base_url}/api/keys/morph%3Akey")
        check(st_del == 200, "DELETE morph:key")

        # 15. TTL boundary validation (ttl < -1 and explicit null).
        for bad_ttl in (-2, -999, None):
            st, err = http_json(
                "POST", f"{base_url}/api/keys",
                {"key": "bad:ttl:bound", "type": "string", "ttl": bad_ttl,
                 "value": "x"})
            check(st == 400, f"POST ttl={bad_ttl!r} -> 400 (got {st})")

        # 16. Prefix filtering on GET /api/keys?q=.
        check(rc.cmd("SET", "qfilt:alpha", "1") == "OK", "SET qfilt:alpha")
        check(rc.cmd("SET", "qfilt:beta", "2") == "OK", "SET qfilt:beta")
        check(rc.cmd("SET", "other:gamma", "3") == "OK", "SET other:gamma")
        st, filtered = http_json("GET", f"{base_url}/api/keys?q=qfilt:")
        names = {k["key"] if isinstance(k, dict) else k
                 for k in filtered.get("keys", [])}
        check(st == 200 and {"qfilt:alpha", "qfilt:beta"}.issubset(names)
              and "other:gamma" not in names, "GET /api/keys?q=qfilt: filters")
        st, empty_q = http_json("GET", f"{base_url}/api/keys?q=definitely_no_such_prefix_")
        check(st == 200 and empty_q.get("keys") == [],
              "GET /api/keys?q=<no match> -> empty")
        check(rc.cmd("DEL", "qfilt:alpha", "qfilt:beta", "other:gamma") == 3,
              "cleanup qfilt keys")

        # 17. RESP RENAMENX collision leaves destination intact.
        check(rc.cmd("SET", "renx:src", "new") == "OK", "SET renx:src")
        check(rc.cmd("SET", "renx:dst", "keep") == "OK", "SET renx:dst")
        check(rc.cmd("RENAMENX", "renx:src", "renx:dst") == 0,
              "RENAMENX collision -> 0")
        check(rc.cmd("GET", "renx:src") == "new", "RENAMENX keeps source")
        check(rc.cmd("GET", "renx:dst") == "keep", "RENAMENX keeps dest")
        check(rc.cmd("DEL", "renx:src", "renx:dst") == 2, "cleanup renx keys")

        # 18. Unknown HTTP route returns 404.
        st_unk, _ = http_json("GET", f"{base_url}/api/does-not-exist")
        check(st_unk == 404, f"GET unknown route -> 404 (got {st_unk})")

        if args.skip_flush:
            # Fresh durable keys written after the eviction phase (which
            # legitimately evicted the phase-1 keys): these must survive
            # the shell runner's AOF restart + replay.
            check(rc.cmd("SET", "durable:1", "survives") == "OK", "SET durable:1")
            check(rc.cmd("LPUSH", "durable:list", "x") == 1, "LPUSH durable:list")
            print("ok - FLUSHDB skipped (--skip-flush; keys kept for AOF restart check)")
        else:
            check(rc.cmd("FLUSHDB") == "OK", "FLUSHDB")
    finally:
        rc.close()

    print(f"smoke_test.py: {PASS} checks passed")


if __name__ == "__main__":
    main()
