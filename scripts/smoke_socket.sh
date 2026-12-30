#!/usr/bin/env bash
set -euo pipefail

BIN_PATH="${1:-${PREFIX:-/usr/local}/bin/c-agent-sandboxd}"
if [ ! -x "$BIN_PATH" ] && [ -x "./build/c-agent-sandboxd" ]; then
  BIN_PATH="./build/c-agent-sandboxd"
fi

if [ ! -x "$BIN_PATH" ]; then
  echo "smoke_socket: binary not found: $BIN_PATH" >&2
  exit 1
fi

tmp_dir="${TMPDIR:-/tmp}"
mkdir -p "$tmp_dir"
sock_path="$tmp_dir/c-agent-sandboxd-smoke-$$.sock"
log_path="$tmp_dir/c-agent-sandboxd-smoke-$$.log"
err_prefix="$tmp_dir/c-agent-sandboxd-errprefix-$$"
err_sock="$tmp_dir/c-agent-sandboxd-err-$$.sock"
err_log="$tmp_dir/c-agent-sandboxd-err-$$.log"
to_prefix="$tmp_dir/c-agent-sandboxd-toprefix-$$"
to_sock="$tmp_dir/c-agent-sandboxd-to-$$.sock"
to_log="$tmp_dir/c-agent-sandboxd-to-$$.log"
pid=""
err_pid=""
to_pid=""

cleanup() {
  local rc=$?
  if [ -n "$to_pid" ]; then
    kill -TERM "$to_pid" 2>/dev/null || true
    wait "$to_pid" 2>/dev/null || true
  fi
  if [ -n "$err_pid" ]; then
    kill -TERM "$err_pid" 2>/dev/null || true
    wait "$err_pid" 2>/dev/null || true
  fi
  if [ -n "$pid" ]; then
    kill -TERM "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
  fi
  rm -rf "$sock_path" "$log_path" "$err_prefix" "$err_sock" "$err_log" "$to_prefix" "$to_sock" "$to_log"
  exit "$rc"
}
trap cleanup EXIT

smoke_tool_prefix="${C_AGENT_TOOL_PREFIX:-}"
if [ -z "$smoke_tool_prefix" ] && [ ! -x "/usr/bin/echo" ]; then
  if [ -n "${PREFIX:-}" ] && [ -x "$PREFIX/bin/echo" ]; then
    smoke_tool_prefix="$PREFIX"
  elif [ -n "${TERMUX__PREFIX:-}" ] && [ -x "$TERMUX__PREFIX/bin/echo" ]; then
    smoke_tool_prefix="$TERMUX__PREFIX"
  else
    echo_bin="$(which echo 2>/dev/null || true)"
    case "$echo_bin" in
      /*)
        if [ -x "$echo_bin" ]; then
          smoke_tool_prefix="$(cd "$(dirname "$echo_bin")/.." && pwd)"
        fi
        ;;
    esac
  fi
fi
if [ -n "$smoke_tool_prefix" ]; then
  C_AGENT_SANDBOX_SOCK="$sock_path" C_AGENT_TOOL_PREFIX="$smoke_tool_prefix" "$BIN_PATH" >"$log_path" 2>&1 &
else
  C_AGENT_SANDBOX_SOCK="$sock_path" "$BIN_PATH" >"$log_path" 2>&1 &
fi
pid=$!

ready=0
for _ in $(seq 1 50); do
  if [ -S "$sock_path" ]; then
    ready=1
    break
  fi
  if ! kill -0 "$pid" 2>/dev/null; then
    cat "$log_path" >&2 || true
    exit 1
  fi
  sleep 0.05
done

if [ "$ready" -ne 1 ]; then
  echo "smoke_socket: socket did not appear: $sock_path" >&2
  cat "$log_path" >&2 || true
  exit 1
fi

python3 - "$sock_path" <<'PY'
import socket
import sys
import time

sock_path = sys.argv[1]

def send_cmd(payload: bytes, timeout: float = 3.0) -> bytes:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(sock_path)
        s.sendall(payload)
        chunks = []
        while True:
            data = s.recv(64)
            if not data:
                break
            chunks.append(data)
        return b"".join(chunks)

# 1. Sequential valid & invalid clients
for i in range(10):
    resp = send_cmd(b"ping\n")
    assert resp == b"pong\n", f"iter {i} unexpected pong: {resp!r}"

bad = send_cmd(b"noop\n")
assert bad == b"err\n", f"unexpected err: {bad!r}"

# 2. Half-open client: partial write without newline, then abrupt close
s_half = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s_half.settimeout(3.0)
s_half.connect(sock_path)
s_half.sendall(b"pi")
time.sleep(0.1)
s_half.close()

# 3. Half-open client left idle until server SO_RCVTIMEO (2s) fires
s_idle = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s_idle.settimeout(3.5)
s_idle.connect(sock_path)
s_idle.sendall(b"ping_no_nl")
t0 = time.monotonic()
idle_resp = b""
try:
    while True:
        chunk = s_idle.recv(64)
        if not chunk:
            break
        idle_resp += chunk
except socket.timeout:
    pass
finally:
    s_idle.close()
elapsed = time.monotonic() - t0
assert elapsed >= 1.5, f"expected recv timeout (~2s), got {elapsed:.2f}s"

# 3b. Tool execution allowlist & rejection checks
with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
    s.settimeout(3.0)
    s.connect(sock_path)
    s.sendall(b"exec echo hello_sandbox\n")
    hdr = b""
    while not hdr.endswith(b"\n"):
        ch = s.recv(1)
        if not ch:
            break
        hdr += ch
    assert hdr.startswith(b"ok 0 "), f"unexpected exec hdr: {hdr!r}"
    parts = hdr.decode().split()
    out_len = int(parts[2])
    err_len = int(parts[3]) if len(parts) > 3 else 0
    body = b""
    while len(body) < out_len:
        ch = s.recv(out_len - len(body))
        if not ch:
            break
        body += ch
    err_body = b""
    while len(err_body) < err_len:
        ch = s.recv(err_len - len(err_body))
        if not ch:
            break
        err_body += ch
    assert body == b"hello_sandbox\n", f"unexpected exec body: {body!r}"
    assert err_body == b"", f"unexpected exec stderr: {err_body!r}"

denied = send_cmd(b"exec sh -c id\n")
assert denied.startswith(b"err "), f"expected err for disallowed tool: {denied!r}"

# 4. Daemon still responsive after both half-open cases
after = send_cmd(b"ping\n")
assert after == b"pong\n", f"post-half-open ping failed: {after!r}"

oversized = b"exec echo " + (b"X" * 4200) + b"\n"
ltl = send_cmd(oversized)
assert ltl == b"err line_too_long\n", f"unexpected line_too_long resp: {ltl!r}"
post_ltl = send_cmd(b"ping\n")
assert post_ltl == b"pong\n", f"post-line_too_long ping failed: {post_ltl!r}"

print(f"smoke_socket ok: sequential=10, half-open timeout={elapsed:.2f}s")
PY

# 3d. Tool execution timeout check via temporary C_AGENT_TOOL_PREFIX
mkdir -p "$to_prefix/bin"
cat > "$to_prefix/bin/pwd" <<'TOBIN'
#!/usr/bin/env sh
exec sleep 3
TOBIN
chmod +x "$to_prefix/bin/pwd"

C_AGENT_SANDBOX_SOCK="$to_sock" C_AGENT_TOOL_PREFIX="$to_prefix" C_AGENT_TIMEOUT_MS=300 "$BIN_PATH" >"$to_log" 2>&1 &
to_pid=$!

to_ready=0
for _ in $(seq 1 50); do
  if [ -S "$to_sock" ]; then
    to_ready=1
    break
  fi
  if ! kill -0 "$to_pid" 2>/dev/null; then
    cat "$to_log" >&2 || true
    exit 1
  fi
  sleep 0.05
done

if [ "$to_ready" -ne 1 ]; then
  echo "smoke_socket: timeout socket did not appear: $to_sock" >&2
  cat "$to_log" >&2 || true
  exit 1
fi

python3 - "$to_sock" <<'TOPY'
import socket, sys, time
path = sys.argv[1]
t0 = time.monotonic()
with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
    s.settimeout(5.0)
    s.connect(path)
    s.sendall(b"exec pwd\n")
    resp = b""
    while True:
        ch = s.recv(64)
        if not ch:
            break
        resp += ch
elapsed = time.monotonic() - t0
assert resp == b"err timeout\n", f"unexpected timeout resp: {resp!r}"
assert elapsed < 2.8, f"tool was not killed early on timeout: {elapsed:.2f}s"

with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
    s.settimeout(3.0)
    s.connect(path)
    s.sendall(b"ping\n")
    assert s.recv(64) == b"pong\n"
TOPY

kill -TERM "$to_pid"
wait "$to_pid"
to_pid=""


# 3c. Real stderr isolation check via temporary C_AGENT_TOOL_PREFIX
mkdir -p "$err_prefix/bin"
cat > "$err_prefix/bin/uname" <<'ERRBIN'
#!/usr/bin/env sh
printf "err_from_tool\n" >&2
printf "out_from_tool\n"
exit 2
ERRBIN
chmod +x "$err_prefix/bin/uname"

C_AGENT_SANDBOX_SOCK="$err_sock" C_AGENT_TOOL_PREFIX="$err_prefix" "$BIN_PATH" >"$err_log" 2>&1 &
err_pid=$!

err_ready=0
for _ in $(seq 1 50); do
  if [ -S "$err_sock" ]; then
    err_ready=1
    break
  fi
  if ! kill -0 "$err_pid" 2>/dev/null; then
    cat "$err_log" >&2 || true
    exit 1
  fi
  sleep 0.05
done

if [ "$err_ready" -ne 1 ]; then
  echo "smoke_socket: err socket did not appear: $err_sock" >&2
  cat "$err_log" >&2 || true
  exit 1
fi

python3 - "$err_sock" <<'ERRPY'
import socket, sys
path = sys.argv[1]
with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
    s.settimeout(3.0)
    s.connect(path)
    s.sendall(b"exec uname\n")
    hdr = b""
    while not hdr.endswith(b"\n"):
        ch = s.recv(1)
        if not ch:
            break
        hdr += ch
    parts = hdr.decode().split()
    assert len(parts) == 4 and parts[0] == "ok", f"unexpected err hdr: {hdr!r}"
    code = int(parts[1])
    out_len = int(parts[2])
    err_len = int(parts[3])
    assert code == 2, f"unexpected exit code: {code}"
    assert out_len > 0 and err_len > 0, f"expected out_len>0 and err_len>0: {parts}"
    out_body = b""
    while len(out_body) < out_len:
        ch = s.recv(out_len - len(out_body))
        if not ch:
            break
        out_body += ch
    err_body = b""
    while len(err_body) < err_len:
        ch = s.recv(err_len - len(err_body))
        if not ch:
            break
        err_body += ch
    assert out_body == b"out_from_tool\n", f"unexpected out_body: {out_body!r}"
    assert err_body == b"err_from_tool\n", f"unexpected err_body: {err_body!r}"
ERRPY

kill -TERM "$err_pid"
wait "$err_pid"
err_pid=""

kill -TERM "$pid"
wait "$pid"
pid=""
grep -q "c-agent-sandboxd stopped cleanly" "$log_path"
