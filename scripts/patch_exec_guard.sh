#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

TARGET="src/main.c"
[ -f "$TARGET" ] || { echo "FAIL: missing $TARGET" >&2; exit 1; }

BACKUP="${TARGET}.bak.$(date +%s)"
cp "$TARGET" "$BACKUP"
echo "backup: $BACKUP"

python3 - "$TARGET" <<'PY'
import sys
from pathlib import Path

path = Path(sys.argv[1])
src = path.read_text(encoding="utf-8")

helper = '''
static int sandbox_verify_exec_target(const char *path) {
    struct stat st;
    if (!path || path[0] == '\\0') {
        return -1;
    }
    if (stat(path, &st) != 0) {
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        errno = EACCES;
        return -1;
    }
    if (access(path, X_OK) != 0) {
        return -1;
    }
    return 0;
}

static void sandbox_apply_child_rlimits(void) {
    struct rlimit rl;

    rl.rlim_cur = 5;
    rl.rlim_max = 5;
    (void)setrlimit(RLIMIT_CPU, &rl);

    rl.rlim_cur = 1024ULL * 1024ULL * 64ULL;
    rl.rlim_max = 1024ULL * 1024ULL * 64ULL;
    (void)setrlimit(RLIMIT_FSIZE, &rl);

    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t target = (rl.rlim_max > 0 && rl.rlim_max < 256) ? rl.rlim_max : 256;
        if (rl.rlim_cur > target) {
            rl.rlim_cur = target;
            (void)setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
}
'''

anchor = "static int resolve_allowed_tool("
if anchor not in src:
    raise SystemExit("FAIL: anchor resolve_allowed_tool not found")

if "sandbox_apply_child_rlimits" not in src:
    src = src.replace(anchor, helper + "\n" + anchor, 1)

exec_needle = "execve("
if exec_needle not in src:
    raise SystemExit("FAIL: execve call not found in src/main.c")

# اگر قبل از execve بررسی نشده باشد، یک هشدار برای بازبینی دستی چاپ می‌کند
if "sandbox_verify_exec_target" not in src:
    print("WARN: add sandbox_apply_child_rlimits() and sandbox_verify_exec_target() calls inside child branch before execve().")

path.write_text(src, encoding="utf-8")
print("updated:", path)
PY

echo "==> check required headers in src/main.c"
grep -nE 'sys/resource\.h|sys/stat\.h|unistd\.h' src/main.c || true
