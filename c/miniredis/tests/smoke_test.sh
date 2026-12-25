#!/usr/bin/env bash
# smoke_test.sh — end-to-end verification of miniredis against the real
# binary (workspace §9.4 integration level). Starts two instances:
#   1. main instance on $PORT (default 6399): correctness suite
#      (RESP commands, pipelining, partial reads, binary safety,
#      expiry, HTTP API/UI, RDB restart persistence).
#   2. memory-capped instance (tiny --maxmemory + noeviction):
#      deterministic -OOM rejection after fill.
# All state lives under build/smoke_<pid>/ (gitignored scratch), killed
# on EXIT trap. Exits non-zero on the first failed assertion.
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build/miniredis-server"
PORT="${PORT:-6399}"
OOMPORT=$((PORT + 1))
SCRATCH="$ROOT/build/smoke_$$"
PASS=0

cleanup() {
  # Kill every tracked server explicitly (never a bare `wait`: a live
  # server would block the trap forever after a phase-2 failure).
  [ -n "${SRV_PID:-}" ] && kill "$SRV_PID" 2>/dev/null
  [ -n "${OOM_PID:-}" ] && kill "$OOM_PID" 2>/dev/null
  [ -n "${CFG_PID:-}" ] && kill "$CFG_PID" 2>/dev/null
  [ -n "${SRV_PID:-}" ] && wait "$SRV_PID" 2>/dev/null
  [ -n "${OOM_PID:-}" ] && wait "$OOM_PID" 2>/dev/null
  [ -n "${CFG_PID:-}" ] && wait "$CFG_PID" 2>/dev/null
  rm -rf "$SCRATCH"
}
trap cleanup EXIT

fail() { echo "FAIL: $1" >&2; exit 1; }
note() { PASS=$((PASS + 1)); echo "ok $PASS - $1"; }

[ -x "$BIN" ] || fail "binary missing: $BIN (run make first)"
mkdir -p "$SCRATCH/main" "$SCRATCH/oom" "$SCRATCH/aof"

wait_port() {
  local port="$1" tries=0
  while [ $tries -lt 100 ]; do
    if python3 - "$port" <<'PY'
import socket, sys
port = int(sys.argv[1])
try:
    s = socket.create_connection(("127.0.0.1", port), timeout=1)
    s.sendall(b"*1\r\n$4\r\nPING\r\n")
    data = s.recv(64)
    sys.exit(0 if data.startswith(b"+PONG") else 1)
except Exception:
    sys.exit(1)
PY
    then return 0; fi
    tries=$((tries + 1)); sleep 0.1
  done
  return 1
}

start_server() {
  # $1=port $2=dir $3=extra args...
  local port="$1" dir="$2"; shift 2
  "$BIN" --port "$port" --dir "$dir" --dbfilename dump.rdb \
         --maxmemory 0 "$@" >"$dir/server.log" 2>&1 &
  echo $!
}

echo "== starting main instance on port $PORT (scratch: $SCRATCH) =="
SRV_PID="$(start_server "$PORT" "$SCRATCH/main")"
wait_port "$PORT" || { cat "$SCRATCH/main/server.log"; fail "server did not come up"; }
note "server up, PONG handshake"

python3 - "$PORT" <<'PY' || fail "python suite failed"
import socket, sys, time, json, urllib.request

PORT = int(sys.argv[1])
PASS = 0

def check(cond, msg):
    global PASS
    PASS += 1
    if not cond:
        print(f"FAIL: {msg}"); sys.exit(1)
    print(f"ok - {msg}")

class Resp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.buf = b""
    def send_raw(self, data):
        self.s.sendall(data)
    def _readline(self):
        while b"\r\n" not in self.buf:
            chunk = self.s.recv(65536)
            if not chunk: raise ConnectionError("closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line
    def read_reply(self):
        line = self._readline()
        t, rest = line[:1], line[1:]
        if t == b"+": return ("+", rest.decode())
        if t == b"-": return ("-", rest.decode())
        if t == b":": return (":", int(rest))
        if t == b"$":
            n = int(rest)
            if n == -1: return ("$", None)
            while len(self.buf) < n + 2:
                chunk = self.s.recv(65536)
                if not chunk: raise ConnectionError("closed mid-bulk")
                self.buf += chunk
            data, self.buf = self.buf[:n], self.buf[n+2:]
            return ("$", data)
        if t == b"*":
            n = int(rest)
            if n == -1: return ("*", None)
            return ("*", [self.read_reply() for _ in range(n)])
        if t == b"%":
            n = int(rest)
            return ("%", {self.read_reply()[1]: self.read_reply() for _ in range(n)})
        raise ValueError(f"bad reply type {line!r}")
    def cmd(self, *args):
        out = f"*{len(args)}\r\n".encode()
        for a in args:
            if isinstance(a, str): a = a.encode()
            out += f"${len(a)}\r\n".encode() + a + b"\r\n"
        self.s.sendall(out)
        return self.read_reply()
    def close(self):
        self.s.close()

r = Resp(PORT)
check(r.cmd("PING") == ("+", "PONG"), "PING")
check(r.cmd("ECHO", "hello") == ("$", b"hello"), "ECHO")
check(r.cmd("SET", "k1", "v1") == ("+", "OK"), "SET k1")
check(r.cmd("GET", "k1") == ("$", b"v1"), "GET k1")
check(r.cmd("GET", "missing") == ("$", None), "GET missing -> null")
check(r.cmd("SET", "k1", "v2", "NX") == ("$", None), "SET NX blocked")
check(r.cmd("GET", "k1") == ("$", b"v1"), "NX kept old value")
check(r.cmd("SET", "k1", "v2", "XX") == ("+", "OK"), "SET XX ok")
check(r.cmd("SET", "newk", "x", "XX") == ("$", None), "SET XX missing -> null")
check(r.cmd("SET", "ttlkey", "tv", "PX", "60000") == ("+", "OK"), "SET PX")
typ, ttl = r.cmd("PTTL", "ttlkey")
check(typ == ":" and 0 < ttl <= 60000, f"PTTL in range ({ttl})")
check(r.cmd("SET", "short", "x", "PX", "120") == ("+", "OK"), "SET short PX")
time.sleep(0.35)
check(r.cmd("GET", "short") == ("$", None), "expired key is gone (passive)")
check(r.cmd("SET", "expkey", "ev", "PX", "60000") == ("+", "OK"), "SET expkey")
check(r.cmd("EXPIRE", "k1", "60000") == (":", 1), "EXPIRE k1")
typ, val = r.cmd("TTL", "k1")
check(typ == ":" and val > 0, f"TTL positive ({val})")
check(r.cmd("PERSIST", "k1") == (":", 1), "PERSIST k1")
check(r.cmd("TTL", "k1") == (":", -1), "TTL -1 after persist")
check(r.cmd("INCR", "counter") == (":", 1), "INCR creates")
check(r.cmd("INCRBY", "counter", "41") == (":", 42), "INCRBY")
check(r.cmd("DECR", "counter") == (":", 41), "DECR")
check(r.cmd("GET", "counter") == ("$", b"41"), "GET counter")
bad = r.cmd("INCR", "k1")
check(bad[0] == "-" and "not an integer" in bad[1], "INCR non-integer -> error")
check(r.cmd("APPEND", "counter", "x") == (":", 3), "APPEND")
check(r.cmd("STRLEN", "counter") == (":", 3), "STRLEN")
check(r.cmd("LPUSH", "lst", "a") == (":", 1), "LPUSH")
check(r.cmd("RPUSH", "lst", "b", "c") == (":", 3), "RPUSH x2")
check(r.cmd("LRANGE", "lst", "0", "-1") == ("*", [("$", b"a"), ("$", b"b"), ("$", b"c")]), "LRANGE")
check(r.cmd("LPOP", "lst") == ("$", b"a"), "LPOP")
check(r.cmd("RPOP", "lst") == ("$", b"c"), "RPOP")
check(r.cmd("LLEN", "lst") == (":", 1), "LLEN")
check(r.cmd("LINDEX", "lst", "0") == ("$", b"b"), "LINDEX")
check(r.cmd("SADD", "st", "m1", "m2") == (":", 2), "SADD")
check(r.cmd("SADD", "st", "m1") == (":", 0), "SADD dup")
check(r.cmd("SISMEMBER", "st", "m1") == (":", 1), "SISMEMBER yes")
check(r.cmd("SISMEMBER", "st", "nope") == (":", 0), "SISMEMBER no")
typ, members = r.cmd("SMEMBERS", "st")
check(typ == "*" and sorted(m[1] for m in members) == [b"m1", b"m2"], "SMEMBERS")
check(r.cmd("SCARD", "st") == (":", 2), "SCARD")
check(r.cmd("SREM", "st", "m1") == (":", 1), "SREM")
check(r.cmd("HSET", "h", "f1", "v1", "f2", "v2") == (":", 2), "HSET x2")
check(r.cmd("HGET", "h", "f2") == ("$", b"v2"), "HGET")
typ, allv = r.cmd("HGETALL", "h")
pairs = {}
vals = [v[1] for v in allv]
for i in range(0, len(vals), 2): pairs[vals[i]] = vals[i+1]
check(pairs == {b"f1": b"v1", b"f2": b"v2"}, "HGETALL")
check(r.cmd("HLEN", "h") == (":", 2), "HLEN")
check(r.cmd("HEXISTS", "h", "f1") == (":", 1), "HEXISTS")
check(r.cmd("HDEL", "h", "f1") == (":", 1), "HDEL")
check(r.cmd("ZADD", "z", "1.5", "one", "2.5", "two") == (":", 2), "ZADD")
check(r.cmd("ZSCORE", "z", "one") == ("$", b"1.5"), "ZSCORE")
check(r.cmd("ZRANGE", "z", "0", "-1", "WITHSCORES") ==
      ("*", [("$", b"one"), ("$", b"1.5"), ("$", b"two"), ("$", b"2.5")]), "ZRANGE WITHSCORES")
check(r.cmd("ZCARD", "z") == (":", 2), "ZCARD")
check(r.cmd("ZREM", "z", "one") == (":", 1), "ZREM")
wt = r.cmd("LPUSH", "k1", "x")
check(wt[0] == "-" and "WRONGTYPE" in wt[1], "WRONGTYPE on LPUSH string key")
ar = r.cmd("GET")
check(ar[0] == "-" and "wrong number of arguments" in ar[1], "wrong-arity error")
unk = r.cmd("NOSUCHCMD", "x")
check(unk[0] == "-" and "unknown command" in unk[1], "unknown command error")
typ, keys = r.cmd("KEYS", "k*")
keyset = sorted(k[1] for k in keys)
check(b"k1" in keyset, f"KEYS k* contains k1 ({keyset})")
typ, n = r.cmd("DBSIZE")
check(typ == ":" and n >= 5, f"DBSIZE >= 5 ({n})")
check(r.cmd("TYPE", "k1") == ("+", "string"), "TYPE string")
check(r.cmd("TYPE", "lst") == ("+", "list"), "TYPE list")
check(r.cmd("EXISTS", "k1", "nope") == (":", 1), "EXISTS")
# INFO / MEMORY / COMMAND / CONFIG
typ, info = r.cmd("INFO")
check(typ == "$" and b"miniredis_version" in info, "INFO has miniredis_version")
check(b"used_memory" in info, "INFO has used_memory")
typ, ms = r.cmd("MEMORY", "STATS")
check(typ == "*" and len(ms) >= 2, "MEMORY STATS array")
typ, usage = r.cmd("MEMORY", "USAGE", "k1")
check(typ == ":" and usage > 0, f"MEMORY USAGE ({usage})")
typ, cnt = r.cmd("COMMAND", "COUNT")
check(typ == ":" and cnt >= 40, f"COMMAND COUNT ({cnt})")
typ, cfg = r.cmd("CONFIG", "GET", "maxmemory*")
vals = [v[1] for v in cfg]
check(b"maxmemory" in vals, "CONFIG GET maxmemory*")
# HELLO
typ, hello = r.cmd("HELLO")
check(typ == "*" and hello[1][1] == b"miniredis", "HELLO RESP2 array")
typ, hello3 = r.cmd("HELLO", "3")
check(typ == "%" and hello3[b"server"][1] == b"miniredis", "HELLO 3 map")
# binary-safe value with embedded NUL
binval = b"a\x00b\x00c"
check(r.cmd("SET", "bin", binval) == ("+", "OK"), "SET binary value")
check(r.cmd("GET", "bin") == ("$", binval), "GET binary value round-trips")
check(r.cmd("STRLEN", "bin") == (":", 5), "STRLEN binary")
# pipelining: two commands in one send
r.s.sendall(b"*1\r\n$4\r\nPING\r\n*1\r\n$4\r\nPING\r\n")
check(r.read_reply() == ("+", "PONG"), "pipelined PING #1")
check(r.read_reply() == ("+", "PONG"), "pipelined PING #2")
# partial read: split one command across two sends
r.s.sendall(b"*3\r\n$3\r\nSET\r\n$7\r\npartial\r\n$5\r\nspl")
time.sleep(0.15)
r.s.sendall(b"it\r\n")
check(r.read_reply() == ("+", "OK"), "partial-read SET completes")
check(r.cmd("GET", "partial") == ("$", b"split"), "partial value correct")
r.close()

# HTTP surface on the same port
base = f"http://127.0.0.1:{PORT}"
html = urllib.request.urlopen(base + "/", timeout=5).read().decode()
check("miniredis" in html, "GET / serves the SPA")
stats = json.load(urllib.request.urlopen(base + "/api/stats", timeout=5))
check("used_bytes" in stats and stats["used_bytes"] > 0, "GET /api/stats used_bytes")
keys = json.load(urllib.request.urlopen(base + "/api/keys", timeout=5))
check("k1" in keys, "GET /api/keys contains k1")

print(f"python suite: {PASS} assertions passed")
PY
note "RESP + HTTP python suite"

echo "== RDB persistence: SAVE, restart, GET survives =="
python3 - "$PORT" <<'PY' || fail "RDB phase-1 failed"
import socket, sys
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
def cmd(*a):
    out = f"*{len(a)}\r\n".encode()
    for x in a:
        if isinstance(x, str): x = x.encode()
        out += f"${len(x)}\r\n".encode() + x + b"\r\n"
    s.sendall(out)
    data = b""
    # read one reply (simple/bulk/int sufficient here)
    resp = s.recv(65536)
    return resp
assert cmd("SET", "persistkey", "persistval").startswith(b"+OK"), "SET"
assert cmd("SAVE").startswith(b"+OK"), "SAVE"
print("rdb phase-1 ok")
PY
note "SAVE ok"

kill "$SRV_PID" 2>/dev/null; wait "$SRV_PID" 2>/dev/null
SRV_PID="$(start_server "$PORT" "$SCRATCH/main")"
wait_port "$PORT" || { cat "$SCRATCH/main/server.log"; fail "restart (RDB) failed"; }
python3 - "$PORT" <<'PY' || fail "RDB restart check failed"
import socket, sys
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.sendall(b"*2\r\n$3\r\nGET\r\n$10\r\npersistkey\r\n")
data = s.recv(65536)
assert b"persistval" in data, f"GET after RDB restart: {data!r}"
print("rdb restart ok")
PY
note "RDB restart persistence"

# AOF variant: fresh dir with appendonly, kill, restart, value survives.
mkdir -p "$SCRATCH/aof"
"$BIN" --port "$PORT" --dir "$SCRATCH/aof" --dbfilename dump.rdb \
       --appendonly yes --appendfsync always >"$SCRATCH/aof/server.log" 2>&1 &
SRV_PID=$!
wait_port "$PORT" || fail "AOF instance did not come up"
python3 - "$PORT" <<'PY' || fail "AOF phase-1 failed"
import socket, sys, time
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.sendall(b"*3\r\n$3\r\nSET\r\n$6\r\naofkey\r\n$6\r\naofval\r\n")
resp = s.recv(65536)
assert resp.startswith(b"+OK"), resp
time.sleep(0.3)  # let BIO fsync job drain
print("aof phase-1 ok")
PY
note "AOF SET ok"
kill "$SRV_PID" 2>/dev/null; wait "$SRV_PID" 2>/dev/null
"$BIN" --port "$PORT" --dir "$SCRATCH/aof" --dbfilename dump.rdb \
       --appendonly yes --appendfsync always >>"$SCRATCH/aof/server.log" 2>&1 &
SRV_PID=$!
wait_port "$PORT" || fail "AOF restart failed"
python3 - "$PORT" <<'PY' || fail "AOF restart check failed"
import socket, sys
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
s.sendall(b"*2\r\n$3\r\nGET\r\n$6\r\naofkey\r\n")
data = s.recv(65536)
assert b"aofval" in data, f"GET after AOF restart: {data!r}"
print("aof restart ok")
PY
note "AOF restart persistence"
kill "$SRV_PID" 2>/dev/null; wait "$SRV_PID" 2>/dev/null; SRV_PID=""

echo "== OOM instance (tiny maxmemory + noeviction) =="
# 64 KiB cap: server overhead alone approaches it; filling with a few
# 32 KiB values must eventually produce -OOM deterministically.
"$BIN" --port "$OOMPORT" --dir "$SCRATCH/oom" --dbfilename dump.rdb \
       --maxmemory 64KB --maxmemory-policy noeviction \
       >"$SCRATCH/oom/server.log" 2>&1 &
OOM_PID=$!
wait_port "$OOMPORT" || fail "OOM instance did not come up"
python3 - "$OOMPORT" <<'PY' || fail "OOM behaviour wrong"
import socket, sys
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port), timeout=5)
buf = b""
def cmd(*a):
    global buf
    out = f"*{len(a)}\r\n".encode()
    for x in a:
        if isinstance(x, str): x = x.encode()
        out += f"${len(x)}\r\n".encode() + x + b"\r\n"
    s.sendall(out)
    while b"\r\n" not in buf:
        chunk = s.recv(65536)
        if not chunk: raise ConnectionError("closed")
        buf += chunk
    line, buf = buf.split(b"\r\n", 1)
    return line
big = "x" * 32768
oom = ok = 0
for i in range(30):
    r = cmd("SET", f"big{i}", big)
    if r.startswith(b"-OOM"):
        oom += 1
    elif r.startswith(b"+OK"):
        ok += 1
    else:
        print(f"unexpected reply: {r!r}"); sys.exit(1)
# at least one success path then a rejection (or immediate OOM if the
# cap is below baseline — both deterministic given noeviction)
assert ok + oom == 30, (ok, oom)
assert oom >= 1, f"expected at least one -OOM (ok={ok} oom={oom})"
print(f"oom ok={ok} oom_replies={oom}")
PY
note "OOM deterministic (-OOM under noeviction after fill)"
kill "$OOM_PID" 2>/dev/null; wait "$OOM_PID" 2>/dev/null; OOM_PID=""

echo ""
echo "ALL SMOKE TESTS PASSED! ($PASS harness checks + python assertions above)"

# =====================================================================
# Phase 2: config-file driven instance (tests/smoke_test.py) +
# AOF restart replay, truncated-tail, and corrupt-RDB behavior.
# Runs from a generated miniredis.conf; separate scratch dir so the
# trunc/corrupt fixtures never touch the phase-1 instance.
# =====================================================================
CFGPORT=$((PORT + 2))
CFGDIR="$SCRATCH/cfg"
mkdir -p "$CFGDIR"
CFG_PID=""

cfg_stop() {
  [ -n "${CFG_PID:-}" ] && kill "$CFG_PID" 2>/dev/null
  [ -n "${CFG_PID:-}" ] && wait "$CFG_PID" 2>/dev/null
  CFG_PID=""
}
cfg_start() {
  # $1 = logfile, rest = extra CLI args
  local log="$1"; shift
  "$BIN" --config "$CFGDIR/miniredis.conf" "$@" >"$log" 2>&1 &
  CFG_PID=$!
  wait_port "$CFGPORT"
}

cat >"$CFGDIR/miniredis.conf" <<EOF
port $CFGPORT
maxclients 256
maxmemory 64MB
maxmemory-policy lru
maxmemory-samples 5
rdb-enabled yes
rdb-path $CFGDIR/dump.rdb
save 1 1
appendonly yes
aof-path $CFGDIR/appendonly.aof
appendfsync everysec
aof-rewrite-min-bytes 1024
bio-threads 1
EOF

echo "== config-file instance on port $CFGPORT (RESP + CONFIG SET/LRU + INFO persistence + HTTP CRUD) =="
cfg_start "$CFGDIR/server.log" || fail "config-file instance did not come up"
python3 "$ROOT/tests/smoke_test.py" --host 127.0.0.1 --port "$CFGPORT" \
        --workdir "$CFGDIR" --skip-flush || { cat "$CFGDIR/server.log"; fail "smoke_test.py failed"; }
note "smoke_test.py (RESP core/TTL/LRU/CONFIG SET/INFO persistence//api CRUD)"

# Graceful SIGTERM (flushes AOF via BIO), restart, verify replay.
cfg_stop
[ -s "$CFGDIR/appendonly.aof" ] || fail "appendonly.aof missing/empty after phase 2"
cfg_start "$CFGDIR/server-restart.log" || fail "restart against appendonly.aof failed"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "AOF restart replay check failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("GET", "durable:1") == "survives", "durable:1 survives AOF replay"
    assert rc.cmd("GET", "persist:probe") == "1", "persist:probe survives AOF replay"
    assert rc.cmd("EXISTS", "durable:list") == 1, "durable:list survives AOF replay"
    # Leave a fresh key at the AOF tail for the truncation case below
    # (a FLUSHDB here would legitimately empty the replayed keyspace).
    assert rc.cmd("SET", "pretrunc", "1") == "OK"
finally:
    rc.close()
print("aof restart replay ok")
PY
note "AOF restart replay (keys survive)"
cfg_stop

# Truncated AOF tail: append an incomplete RESP frame. Accept either a
# clean non-zero exit (strict load failure) or tail-tolerant recovery
# that still serves pre-truncation keys.
cp "$CFGDIR/appendonly.aof" "$CFGDIR/appendonly.aof.bak"
printf '*2\r\n$3\r\nSET\r\n$4\r\ntrunc' >>"$CFGDIR/appendonly.aof"
"$BIN" --config "$CFGDIR/miniredis.conf" >"$CFGDIR/server-trunc.log" 2>&1 &
CFG_PID=$!
TRUNC_ALIVE=0
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
  if wait_port "$CFGPORT"; then TRUNC_ALIVE=1; break; fi
  kill -0 "$CFG_PID" 2>/dev/null || break
  sleep 0.1
done
if [ "$TRUNC_ALIVE" = 1 ]; then
  python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "truncated-AOF server lost pre-truncation keys"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("GET", "pretrunc") == "1", "prefix keys intact after truncated tail"
finally:
    rc.close()
print("truncated tail tolerated, prefix intact")
PY
  note "truncated AOF tail tolerated (prefix keys served)"
  cfg_stop
else
  set +e
  wait "$CFG_PID"; TRUNC_RC=$?
  set -e 2>/dev/null || true
  CFG_PID=""
  [ "$TRUNC_RC" -ne 0 ] || fail "truncated AOF: server exited 0 (expected clean failure or live recovery)"
  grep -qi "aof" "$CFGDIR/server-trunc.log" || fail "truncated AOF: no AOF error in log"
  note "truncated AOF rejected cleanly (exit $TRUNC_RC)"
fi
mv "$CFGDIR/appendonly.aof.bak" "$CFGDIR/appendonly.aof"

# Corrupted RDB magic: 8-byte BADMAGIC header. Default policy
# (rdb-fail-on-error no) must warn and either serve (AOF replay) or —
# if it instead aborts — exit non-zero with an rdb_load log line.
printf 'BADMAGIC' >"$CFGDIR/dump.rdb"
"$BIN" --config "$CFGDIR/miniredis.conf" >"$CFGDIR/server-rdb-corrupt.log" 2>&1 &
CFG_PID=$!
RDB_ALIVE=0
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
  if wait_port "$CFGPORT"; then RDB_ALIVE=1; break; fi
  kill -0 "$CFG_PID" 2>/dev/null || break
  sleep 0.1
done
if [ "$RDB_ALIVE" = 1 ]; then
  note "corrupted RDB tolerated (warn + serve; rdb-fail-on-error=no default)"
  cfg_stop
else
  set +e
  wait "$CFG_PID"; RDB_RC=$?
  set -e 2>/dev/null || true
  CFG_PID=""
  [ "$RDB_RC" -ne 0 ] || fail "corrupted RDB: server exited 0"
  grep -q "rdb_load failed" "$CFGDIR/server-rdb-corrupt.log" \
    || fail "corrupted RDB: no rdb_load failure logged"
  note "corrupted RDB rejected cleanly (exit $RDB_RC, default policy aborts pre-BIO)"
fi

# Strict policy: --rdb-fail-on-error yes must exit 1 on the same fixture.
printf 'BADMAGIC' >"$CFGDIR/dump.rdb"
set +e
"$BIN" --config "$CFGDIR/miniredis.conf" --rdb-fail-on-error yes \
    >"$CFGDIR/server-rdb-strict.log" 2>&1
STRICT_RC=$?
set -e 2>/dev/null || true
if [ "$STRICT_RC" -ne 1 ]; then
  cat "$CFGDIR/server-rdb-strict.log" >&2 || true
  fail "strict rdb-fail-on-error: expected exit 1, got $STRICT_RC"
fi
grep -q "rdb_load failed" "$CFGDIR/server-rdb-strict.log" \
  || fail "strict rdb-fail-on-error: missing rdb_load failure log"
note "strict --rdb-fail-on-error yes exits 1 on corrupted RDB"
rm -f "$CFGDIR/dump.rdb"

# =====================================================================
# Phase 3: persistence-policy matrix on isolated instances:
#   (a) missing RDB + --rdb-fail-on-error yes still starts cleanly
#   (b) appendonly no: dump.rdb replay on restart
#   (c) both files present: AOF replay wins over stale RDB
#   (d) live TTLs survive BGREWRITEAOF + restart
#   (e) expired keys are excluded from rewrite (no resurrection)
# =====================================================================
P3DIR="$SCRATCH/cfg3"
mkdir -p "$P3DIR"
cfg_start_conf() {
  # $1=conf $2=logfile, rest=extra CLI args; returns wait_port status
  local conf="$1" log="$2"; shift 2
  "$BIN" --config "$conf" "$@" >"$log" 2>&1 &
  CFG_PID=$!
  wait_port "$CFGPORT"
}
mkconf() {
  # $1=path $2=extra-lines... (heredoc body supplied by caller via stdin)
  cat >"$1"
  printf 'port %s\nmaxclients 256\nmaxmemory 64MB\nmaxmemory-policy lru\nmaxmemory-samples 5\nbio-threads 1\n' "$CFGPORT" >>"$1"
}

# (a) Missing RDB must not trip the strict policy (ENOENT = empty start).
echo "== phase 3a: missing dump.rdb + --rdb-fail-on-error yes starts cleanly =="
mkconf "$P3DIR/missing.conf" <<EOF
rdb-enabled yes
rdb-path $P3DIR/missing.rdb
appendonly no
EOF
rm -f "$P3DIR/missing.rdb"
cfg_start_conf "$P3DIR/missing.conf" "$P3DIR/server-missing.log" \
  --rdb-fail-on-error yes \
  || { cat "$P3DIR/server-missing.log"; fail "missing-RDB strict start did not come up"; }
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "missing-RDB INFO check failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    info = rc.cmd("INFO")
    assert isinstance(info, str) and "rdb_saves_completed:" in info, info[:120]
finally:
    rc.close()
print("missing-rdb info ok")
PY
if grep -q "rdb_load failed" "$P3DIR/server-missing.log"; then
  cat "$P3DIR/server-missing.log" >&2
  fail "unexpected rdb_load failure when dump.rdb is absent"
fi
note "missing RDB allowed startup with --rdb-fail-on-error yes"
cfg_stop

# (b) RDB-only replay: appendonly no, SAVE, restart.
echo "== phase 3b: RDB-only restart replay (appendonly no) =="
mkconf "$P3DIR/rdonly.conf" <<EOF
rdb-enabled yes
rdb-path $P3DIR/rdonly.rdb
save 1 1
appendonly no
EOF
rm -f "$P3DIR/rdonly.rdb"
cfg_start_conf "$P3DIR/rdonly.conf" "$P3DIR/server-rdonly-1.log" \
  || fail "rdb-only instance did not come up"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "rdb-only seed failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("SET", "rdb:key", "persisted-rdb") == "OK"
    assert rc.cmd("HSET", "rdb:hash", "env", "prod") == 1
    assert rc.cmd("SAVE") == "OK"
finally:
    rc.close()
print("rdb-only seed ok")
PY
cfg_stop
[ -s "$P3DIR/rdonly.rdb" ] || fail "rdonly.rdb missing/empty after SAVE"
cfg_start_conf "$P3DIR/rdonly.conf" "$P3DIR/server-rdonly-2.log" \
  || fail "rdb-only restart failed"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "rdb-only replay check failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("GET", "rdb:key") == "persisted-rdb", "rdb:key replayed from RDB"
    assert rc.cmd("HGET", "rdb:hash", "env") == "prod", "rdb:hash replayed from RDB"
    assert rc.cmd("FLUSHDB") == "OK"
finally:
    rc.close()
print("rdb-only replay ok")
PY
note "RDB-only restart replay (appendonly=no)"
cfg_stop

# (c) AOF precedence: stale RDB value overwritten by newer AOF writes.
echo "== phase 3c: AOF replay wins over stale RDB =="
mkconf "$P3DIR/prec.conf" <<EOF
rdb-enabled yes
rdb-path $P3DIR/prec.rdb
appendonly yes
aof-path $P3DIR/prec.aof
appendfsync always
EOF
rm -f "$P3DIR/prec.rdb" "$P3DIR/prec.aof"
cfg_start_conf "$P3DIR/prec.conf" "$P3DIR/server-prec-1.log" \
  || fail "precedence instance did not come up"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "precedence seed failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("SET", "prec:key", "from-rdb") == "OK"
    assert rc.cmd("SAVE") == "OK"
    assert rc.cmd("SET", "prec:key", "from-aof") == "OK"
    assert rc.cmd("SET", "prec:aof-only", "present") == "OK"
finally:
    rc.close()
print("precedence seed ok")
PY
cfg_stop
[ -s "$P3DIR/prec.rdb" ] || fail "prec.rdb missing/empty after SAVE"
[ -s "$P3DIR/prec.aof" ] || fail "prec.aof missing/empty"
cfg_start_conf "$P3DIR/prec.conf" "$P3DIR/server-prec-2.log" \
  || fail "precedence restart failed"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "AOF precedence check failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("GET", "prec:key") == "from-aof", "AOF value wins over stale RDB"
    assert rc.cmd("GET", "prec:aof-only") == "present", "AOF-only key present"
    assert rc.cmd("FLUSHDB") == "OK"
finally:
    rc.close()
print("aof precedence ok")
PY
note "AOF precedence over stale RDB"
cfg_stop

# (d) Live TTLs survive BGREWRITEAOF + restart (absolute-expiry emission).
echo "== phase 3d: TTLs survive AOF rewrite + restart =="
mkconf "$P3DIR/ttl.conf" <<EOF
rdb-enabled no
appendonly yes
aof-path $P3DIR/ttl.aof
appendfsync always
aof-rewrite-min-bytes 1048576
EOF
rm -f "$P3DIR/ttl.aof"
cfg_start_conf "$P3DIR/ttl.conf" "$P3DIR/server-ttl-1.log" \
  || fail "ttl-rewrite instance did not come up"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "ttl-rewrite seed failed"
import sys, time
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient, parse_info
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("SET", "ttl:rewrite:live", "still-alive") == "OK"
    assert rc.cmd("EXPIRE", "ttl:rewrite:live", "120") == 1
    before_ttl = rc.cmd("TTL", "ttl:rewrite:live")
    assert isinstance(before_ttl, int) and 1 <= before_ttl <= 120, before_ttl
    before = int(parse_info(rc.cmd("INFO")).get("aof_rewrites_completed", "0"))
    assert rc.cmd("BGREWRITEAOF") == "Background append only file rewriting started"
    for _ in range(50):
        now = int(parse_info(rc.cmd("INFO")).get("aof_rewrites_completed", "0"))
        if now > before:
            break
        time.sleep(0.1)
    assert int(parse_info(rc.cmd("INFO")).get("aof_rewrites_completed", "0")) > before, \
        "rewrite did not complete"
finally:
    rc.close()
print("ttl-rewrite phase ok")
PY
cfg_stop
[ -s "$P3DIR/ttl.aof" ] || fail "ttl.aof missing/empty after rewrite"
cfg_start_conf "$P3DIR/ttl.conf" "$P3DIR/server-ttl-2.log" \
  || fail "ttl-rewrite restart failed"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "TTL-after-rewrite check failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("GET", "ttl:rewrite:live") == "still-alive"
    after_ttl = rc.cmd("TTL", "ttl:rewrite:live")
    assert isinstance(after_ttl, int) and 1 <= after_ttl <= 120, after_ttl
    assert rc.cmd("FLUSHDB") == "OK"
finally:
    rc.close()
print("ttl preserved across rewrite+restart ok")
PY
note "AOF rewrite TTL preservation"
cfg_stop

# (e) Expired keys must not resurrect from a rewritten AOF.
echo "== phase 3e: expired keys excluded from AOF rewrite =="
mkconf "$P3DIR/exp.conf" <<EOF
rdb-enabled no
appendonly yes
aof-path $P3DIR/exp.aof
appendfsync always
aof-rewrite-min-bytes 1048576
EOF
rm -f "$P3DIR/exp.aof"
cfg_start_conf "$P3DIR/exp.conf" "$P3DIR/server-exp-1.log" \
  || fail "expired-rewrite instance did not come up"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "expired-rewrite seed failed"
import sys, time
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient, parse_info
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("SET", "exp:gone", "bye") == "OK"
    assert rc.cmd("EXPIRE", "exp:gone", "1") == 1
    assert rc.cmd("SET", "exp:keep", "here") == "OK"
    time.sleep(1.3)
    assert rc.cmd("GET", "exp:gone") is None, "exp:gone expired passively"
    before = int(parse_info(rc.cmd("INFO")).get("aof_rewrites_completed", "0"))
    assert rc.cmd("BGREWRITEAOF") == "Background append only file rewriting started"
    for _ in range(50):
        now = int(parse_info(rc.cmd("INFO")).get("aof_rewrites_completed", "0"))
        if now > before:
            break
        time.sleep(0.1)
    assert int(parse_info(rc.cmd("INFO")).get("aof_rewrites_completed", "0")) > before, \
        "rewrite did not complete"
finally:
    rc.close()
print("expired-rewrite phase ok")
PY
cfg_stop
[ -s "$P3DIR/exp.aof" ] || fail "exp.aof missing/empty after rewrite"
cfg_start_conf "$P3DIR/exp.conf" "$P3DIR/server-exp-2.log" \
  || fail "expired-rewrite restart failed"
python3 - "$CFGPORT" "$ROOT/tests" <<'PY' || fail "expired-key exclusion check failed"
import sys
sys.path.insert(0, sys.argv[2])
from smoke_test import RespClient
rc = RespClient("127.0.0.1", int(sys.argv[1]))
try:
    assert rc.cmd("GET", "exp:gone") is None, "expired key resurrected by rewrite!"
    assert rc.cmd("GET", "exp:keep") == "here", "live key lost across rewrite"
    assert rc.cmd("FLUSHDB") == "OK"
finally:
    rc.close()
print("expired exclusion ok")
PY
note "Expired-key exclusion across AOF rewrite & restart"
cfg_stop

# The phase server PIDs are owned by cfg_stop; clear the phase-1 vars
# so the EXIT trap does not touch already-reaped processes.
SRV_PID=""; OOM_PID=""; CFG_PID=""
echo ""
echo "ALL SMOKE TESTS PASSED (INCLUDING AOF RESTART, TRUNCATION, RDB CORRUPTION, STRICT FAIL-ON-ERROR, MISSING-RDB STARTUP, RDB-ONLY REPLAY, AOF PRECEDENCE, REWRITE TTL & EXPIRY EXCLUSION) ($PASS harness checks + python assertions above)"
