#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

mkdir -p build
cc -std=c11 -O3 -Wall -Wextra -Werror \
  -Iinclude -I/data/data/com.termux/files/usr/include/c-agent-runtime \
  src/main.c src/cfg.c -o build/c-agent-sandboxd \
  -L/data/data/com.termux/files/usr/lib -lcagentruntime

SANDBOXD_BIN="$ROOT_DIR/build/c-agent-sandboxd" bash tests/stress_timeout.sh
