#!/usr/bin/env bash
set -euo pipefail
trap 'echo "FAIL at line $LINENO (rc=$?)" >&2' ERR

BIN="${SANDBOXD_BIN:-build/c-agent-sandboxd}"
[ -x "$BIN" ] || { echo "FAIL: binary not executable: $BIN" >&2; exit 1; }

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/sandboxd_timeout.XXXXXX")"
SOCK_PATH="$TMP_DIR/d.sock"
TOOL_BIN_DIR="$TMP_DIR/bin"
mkdir -p "$TOOL_BIN_DIR"

cat >"$TOOL_BIN_DIR/echo" <<'INNER'
#!/bin/sh
sleep 30 &
wait
INNER
chmod +x "$TOOL_BIN_DIR/echo"

DAEMON_PID=""
cleanup() {
    if [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; then
        kill "$DAEMON_PID" 2>/dev/null || true
        wait "$DAEMON_PID" 2>/dev/null || true
    fi
    pkill -f '[s]leep 30' 2>/dev/null || true
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

count_fds() {
    local pid="$1"
    if [ -d "/proc/$pid/fd" ]; then
        ls -1 "/proc/$pid/fd" 2>/dev/null | wc -l | tr -d '[:space:]'
    else
        echo "-1"
    fi
}

count_children_and_zombies() {
    local ppid="$1"
    local children=0 zombies=0 p p_ppid state
    for p in /proc/[0-9]*; do
        [ -r "$p/stat" ] || continue
        p_ppid="$(awk '{print $4}' "$p/stat" 2>/dev/null || echo "")"
        state="$(awk '{print $3}' "$p/stat" 2>/dev/null || echo "")"
        if [ "$p_ppid" = "$ppid" ]; then
            children=$((children + 1))
            [ "$state" = "Z" ] && zombies=$((zombies + 1))
        fi
    done
    printf '%s %s' "$children" "$zombies"
}

C_AGENT_SANDBOX_SOCK="$SOCK_PATH" \
C_AGENT_TOOL_PREFIX="$TMP_DIR" \
C_AGENT_ALLOWED_PREFIXES="$TOOL_BIN_DIR" \
C_AGENT_TIMEOUT_MS=500 \
"$BIN" >"$TMP_DIR/out.log" 2>"$TMP_DIR/err.log" &
DAEMON_PID="$!"

for _ in $(seq 1 60); do
    [ -S "$SOCK_PATH" ] && break
    sleep 0.05
done
[ -S "$SOCK_PATH" ] || {
    echo "FAIL: socket did not appear" >&2
    cat "$TMP_DIR/err.log" >&2 || true
    exit 1
}

fd0="$(count_fds "$DAEMON_PID")"
read -r ch0 z0 <<<"$(count_children_and_zombies "$DAEMON_PID")"
echo "baseline: fds=$fd0 children=$ch0 zombies=$z0"

python3 - "$SOCK_PATH" <<'PY'
import socket, sys, time

sock_path = sys.argv[1]
with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
    s.settimeout(5.0)
    s.connect(sock_path)

    t0 = time.perf_counter()
    s.sendall(b"exec echo hold\n")
    chunks = []
    while True:
        d = s.recv(4096)
        if not d:
            break
        chunks.append(d)
        if b"\n" in d:
            break
    dt = time.perf_counter() - t0
    resp = bytes().join(chunks)
    print(f"timeout_resp: elapsed={dt:.3f}s resp={resp!r}")
    assert resp == b"err timeout\n", f"expected err timeout, got {resp!r}"
    assert 0.35 <= dt <= 2.5, f"unexpected timeout elapsed: {dt:.3f}s"

with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s2:
    s2.settimeout(5.0)
    s2.connect(sock_path)
    s2.sendall(b"ping\n")
    pong = s2.recv(64)
    assert pong == b"pong\n", f"unexpected pong: {pong!r}"
    print(f"post_timeout_ping: {pong!r}")
PY


sleep 0.3
fd1="$(count_fds "$DAEMON_PID")"
read -r ch1 z1 <<<"$(count_children_and_zombies "$DAEMON_PID")"
stray="$( { pgrep -f '[s]leep 30' 2>/dev/null || true; } | awk 'NF{c++} END{print c+0}' )"
echo "settled:  fds=$fd1 children=$ch1 zombies=$z1 stray_sleep30=$stray"

kill -0 "$DAEMON_PID" 2>/dev/null
[ "$ch1" -eq 0 ] && [ "$z1" -eq 0 ]
[ "$stray" -eq 0 ]
[ "$fd1" -le "$((fd0 + 2))" ]
echo "PASS: stress_timeout.sh"
