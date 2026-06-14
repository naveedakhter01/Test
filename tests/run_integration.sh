#!/usr/bin/env bash
#
# End-to-end integration tests for ftserver / ftclient.
#
# Exercises the behaviour a user actually cares about (not just internal
# functions): full transfers of text/large/binary files, many concurrent
# downloads, the delta path with a real bandwidth saving, and the error and
# security paths (missing file, directory-traversal attempt). Every transferred
# file is byte-compared against the original.
#
# Runs on Linux and on MSYS2/Cygwin. Exit status is non-zero if any test fails.

# Intentionally NOT using `set -e`: several tests expect a command to fail and
# assert on that, which we track explicitly below.
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SERVER="$ROOT/ftserver"
CLIENT="$ROOT/ftclient"

if [ ! -x "$SERVER" ] && [ ! -x "$SERVER.exe" ]; then
    echo "error: $SERVER not built. Run 'make' first." >&2
    exit 1
fi

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1" >&2; }

WORK="$(mktemp -d)"
SERVE="$WORK/serve"
OUT="$WORK/out"
mkdir -p "$SERVE" "$OUT"
SERVER_LOG="$WORK/server.log"
SERVER_PID=""

cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null            # ask for graceful shutdown
        for _ in 1 2 3 4 5; do                    # give it a moment to drain
            kill -0 "$SERVER_PID" 2>/dev/null || break
            sleep 0.2
        done
        kill -9 "$SERVER_PID" 2>/dev/null         # force-kill if still alive
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

# --- start the server on an ephemeral port and discover which one ------------
"$SERVER" -v -d "$SERVE" -p 0 >"$SERVER_LOG" 2>&1 &
SERVER_PID=$!

PORT=""
for _ in $(seq 1 50); do
    PORT="$(grep -oE 'on port [0-9]+' "$SERVER_LOG" 2>/dev/null | grep -oE '[0-9]+' | head -1)"
    [ -n "$PORT" ] && break
    sleep 0.1
done
if [ -z "$PORT" ]; then
    echo "error: server did not start; log follows:" >&2
    cat "$SERVER_LOG" >&2
    exit 1
fi
echo "server listening on port $PORT (serving $SERVE)"
echo

# --- create sample files ----------------------------------------------------
echo "hello, world — a small text file" >"$SERVE/small.txt"
head -c 2000000 /dev/urandom >"$SERVE/big.bin"          # ~2 MB random
printf 'binary\0with\0embedded\0nulls\0' >"$SERVE/nulls.bin"
# A file outside the served directory, used by the traversal test.
echo "TOP SECRET" >"$WORK/secret.txt"

# --- 1. full transfers ------------------------------------------------------
echo "[1] full transfers"
for f in small.txt big.bin nulls.bin; do
    if "$CLIENT" -p "$PORT" -o "$OUT/$f" 127.0.0.1 "$f" >/dev/null 2>&1 && \
       cmp -s "$SERVE/$f" "$OUT/$f"; then
        pass "full transfer of $f matches original"
    else
        fail "full transfer of $f"
    fi
done
echo

# --- 2. concurrent transfers ------------------------------------------------
echo "[2] concurrent transfers (10 clients at once)"
pids=""
for i in $(seq 1 10); do
    "$CLIENT" -p "$PORT" -o "$OUT/concurrent_$i.bin" 127.0.0.1 big.bin >/dev/null 2>&1 &
    pids="$pids $!"
done
ok=1
for p in $pids; do wait "$p" || ok=0; done
for i in $(seq 1 10); do
    cmp -s "$SERVE/big.bin" "$OUT/concurrent_$i.bin" || ok=0
done
[ "$ok" -eq 1 ] && pass "all 10 concurrent downloads matched" \
                || fail "concurrent downloads"
echo

# --- 3. delta transfer ------------------------------------------------------
echo "[3] delta transfer with a minor change"
# Establish the client's "old copy".
"$CLIENT" -p "$PORT" -o "$OUT/delta.bin" 127.0.0.1 big.bin >/dev/null 2>&1
# Modify the server's copy slightly: flip a few interior bytes and append.
cp "$SERVE/big.bin" "$SERVE/big.bin.v2"
printf 'XXXX' | dd of="$SERVE/big.bin.v2" bs=1 seek=1000000 count=4 conv=notrunc 2>/dev/null
head -c 4096 /dev/urandom >>"$SERVE/big.bin.v2"
mv "$SERVE/big.bin.v2" "$SERVE/big.bin"

# Re-download over the old copy; the client defaults to delta.
"$CLIENT" -v -p "$PORT" -o "$OUT/delta.bin" 127.0.0.1 big.bin >"$WORK/delta_client.log" 2>&1

if cmp -s "$SERVE/big.bin" "$OUT/delta.bin"; then
    pass "delta-reconstructed file matches the modified original"
else
    fail "delta reconstruction"
fi

# Confirm the delta actually saved bandwidth (copied > 0, literal < file size).
dline="$(grep 'delta ok' "$SERVER_LOG" | tail -1)"
if [ -n "$dline" ]; then
    lit="$(echo "$dline" | sed -nE 's/.* ([0-9]+) literal .*/\1/p')"
    cop="$(echo "$dline" | sed -nE 's/.* ([0-9]+) copied .*/\1/p')"
    tot="$(echo "$dline" | sed -nE 's/.* of ([0-9]+) bytes/\1/p')"
    echo "  server reported: $lit literal + $cop copied of $tot bytes"
    if [ "${cop:-0}" -gt 0 ] && [ "${lit:-0}" -lt "${tot:-0}" ]; then
        pass "delta reused old data (sent ~$lit of $tot bytes as literal)"
    else
        fail "delta did not save bandwidth"
    fi
else
    fail "no delta summary found in server log"
fi
echo

# --- 4. error handling ------------------------------------------------------
echo "[4] error handling"
if "$CLIENT" -p "$PORT" -o "$OUT/missing" 127.0.0.1 does-not-exist.txt >/dev/null 2>&1; then
    fail "missing file should fail"
else
    pass "missing file reported as an error (non-zero exit)"
fi

# Directory traversal must be refused and must NOT create the file.
if "$CLIENT" -p "$PORT" -o "$OUT/escaped" 127.0.0.1 "../secret.txt" >/dev/null 2>&1 \
   || [ -f "$OUT/escaped" ]; then
    fail "directory traversal was not blocked"
else
    pass "directory traversal blocked (../secret.txt refused)"
fi
echo

# --- 5. listing -------------------------------------------------------------
echo "[5] directory listing"
if "$CLIENT" -p "$PORT" --list 127.0.0.1 2>/dev/null | grep -q "big.bin"; then
    pass "listing includes served files"
else
    fail "listing"
fi
echo

# --- summary ----------------------------------------------------------------
echo "============================================"
echo "integration tests: $PASS passed, $FAIL failed"
echo "============================================"
[ "$FAIL" -eq 0 ]
