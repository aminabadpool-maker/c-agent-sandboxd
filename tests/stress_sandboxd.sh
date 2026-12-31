#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

echo "[1/4] Build release binary + unit tests..."
make clean
make all
make test

echo "[2/4] ASan + UBSan soak stress on c_agent_sandboxd_validate_cfg..."
clang -std=c11 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Iinclude src/cfg.c tests/stress_cfg_validate.c \
  -o "$TMP_DIR/stress_cfg_validate"

ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  "$TMP_DIR/stress_cfg_validate"

echo "[3/4] Socket drain / line_too_long stress (if unix socket path exists)..."
SOCK_PATH="${SANDBOXD_SOCK:-/data/data/com.termux/files/usr/var/run/c-agent-sandboxd.sock}"
if [ -S "$SOCK_PATH" ] && command -v python3 >/dev/null 2>&1; then
  python3 - "$SOCK_PATH" <<'PY'
import socket, sys, threading, time

sock_path = sys.argv[1]
errors = []

def worker(tid: int):
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(3.0)
            s.connect(sock_path)
            # خط بلندتر از بافر برای تست drain و err line_too_long
            payload = (b"X" * 65536) + b"\n"
            s.sendall(payload)
            data = s.recv(4096)
            if b"err line_too_long" not in data:
                errors.append(f"tid={tid}: unexpected={data!r}")
            # پینگ پس از خطا
            s.sendall(b"PING\n")
            pong = s.recv(4096)
            if not pong:
                errors.append(f"tid={tid}: empty pong after overflow")
    except Exception as exc:
        errors.append(f"tid={tid}: {exc}")

threads = [threading.Thread(target=worker, args=(i,)) for i in range(16)]
for t in threads: t.start()
for t in threads: t.join()

if errors:
    print("FAIL:", *errors[:10], sep="\n")
    sys.exit(1)
print("socket_stress: OK (16 concurrent overflow+PING clients)")
PY
else
  echo "SKIP: live unix socket not found at $SOCK_PATH (set SANDBOXD_SOCK to test live daemon)"
fi

echo "[4/4] Re-check build artifacts..."
test -x build/c-agent-sandboxd
echo "DONE: stress suite finished."
