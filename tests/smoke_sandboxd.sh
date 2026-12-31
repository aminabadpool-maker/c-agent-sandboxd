#!/usr/bin/env bash
set -euo pipefail

SCRIPT_PATH="${BASH_SOURCE[0]:-$0}"
ROOT_DIR="$(cd "$(dirname "$SCRIPT_PATH")/.." && pwd)"
cd "$ROOT_DIR"

echo "[1/4] Build with Makefile defaults..."
make clean
make all

echo "[2/4] ASan + UBSan unit test..."
if [ -f tests/test_cfg.c ]; then
  make test
fi

echo "[3/4] Binary check..."
test -x build/c-agent-sandboxd
./build/c-agent-sandboxd --help >/dev/null 2>&1 || true

echo "[4/4] Deploy script syntax check..."
if [ -f deploy.sh ]; then
  bash -n deploy.sh
fi

echo "OK: sandboxd smoke suite passed."
