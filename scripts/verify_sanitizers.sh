#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

BUILD_DIR="${SAN_BUILD_DIR:-build-san}"
BIN="${BUILD_DIR}/c-agent-sandboxd"
mkdir -p "$BUILD_DIR"

CC_BIN="${CC:-clang}"
INC_FLAGS=()
for d in include src; do
    [ -d "$d" ] && INC_FLAGS+=(-I"$d")
done
SAN_FLAGS=(-std=c11 -O1 -g -Wall -Wextra -Werror "${INC_FLAGS[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer)
LDFLAGS_SAN=(-fsanitize=address,undefined)

# اگر runtime به صورت جداگانه لینک لازم داشت، این متغیر را در محیط تنظیم کنید
if [ -n "${SAN_EXTRA_LIBS:-}" ]; then
    # shellcheck disable=SC2206
    EXTRA_LIBS=(${SAN_EXTRA_LIBS})
else
    EXTRA_LIBS=()
fi

SRCS=()
while IFS= read -r -d '' f; do
    SRCS+=("$f")
done < <(find src -name '*.c' -print0 | sort -z)

[ "${#SRCS[@]}" -gt 0 ] || { echo "FAIL: no C sources under src/" >&2; exit 1; }

"$CC_BIN" "${SAN_FLAGS[@]}" "${SRCS[@]}" -o "$BIN" "${LDFLAGS_SAN[@]}" ${EXTRA_LIBS[@]+"${EXTRA_LIBS[@]}"}

export SANDBOXD_BIN="$BIN"
export ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=1"
export UBSAN_OPTIONS="halt_on_error=1:abort_on_error=1"

bash tests/stress_timeout.sh
echo "PASS: verify_sanitizers.sh"
