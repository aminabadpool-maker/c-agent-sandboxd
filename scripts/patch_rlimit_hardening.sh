#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

TARGET="src/main.c"
[ -f "$TARGET" ] || { echo "FAIL: missing $TARGET" >&2; exit 1; }

cp "$TARGET" "${TARGET}.bak.rlimit"

python3 - "$TARGET" <<'PY'
import sys
from pathlib import Path

p = Path(sys.argv[1])
src = p.read_text(encoding="utf-8")

for hdr in ("#include <limits.h>", "#include <stdlib.h>", "#include <string.h>"):
    if hdr not in src:
        if "#include <errno.h>" in src:
            src = src.replace("#include <errno.h>", "#include <errno.h>\n" + hdr, 1)
        elif "#include <sys/stat.h>" in src:
            src = src.replace("#include <sys/stat.h>", hdr + "\n#include <sys/stat.h>", 1)

old_verify = """static int sandbox_verify_exec_target(const char *path) {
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
}"""

new_verify = """static int sandbox_prefix_allowed(const char *resolved) {
    const char *allow = getenv("C_AGENT_ALLOWED_PREFIXES");
    const char *fallback = "/data/data/com.termux/files/usr/bin:/system/bin:/vendor/bin:/usr/bin:/bin";
    const char *list = (allow && allow[0] != '\\0') ? allow : fallback;
    size_t rlen = strlen(resolved);

    const char *cur = list;
    while (*cur) {
        const char *sep = strchr(cur, ':');
        size_t plen = sep ? (size_t)(sep - cur) : strlen(cur);
        if (plen > 0 && rlen >= plen && strncmp(resolved, cur, plen) == 0) {
            if (resolved[plen] == '\\0' || resolved[plen] == '/' || cur[plen - 1] == '/') {
                return 1;
            }
        }
        if (!sep) break;
        cur = sep + 1;
    }
    return 0;
}

static int sandbox_verify_exec_target(const char *path) {
    char resolved[PATH_MAX];
    struct stat st;
    if (!path || path[0] == '\\0') {
        errno = EINVAL;
        return -1;
    }
    if (realpath(path, resolved) == NULL) {
        return -1;
    }
    if (!sandbox_prefix_allowed(resolved)) {
        errno = EACCES;
        return -1;
    }
    if (stat(resolved, &st) != 0) {
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        errno = EACCES;
        return -1;
    }
    if (access(resolved, X_OK) != 0) {
        return -1;
    }
    return 0;
}"""

old_rlimit = """static void sandbox_apply_child_rlimits(void) {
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
}"""

new_rlimit = """static int sandbox_set_rlimit_soft(int res, rlim_t soft_val) {
    struct rlimit cur;
    if (getrlimit(res, &cur) != 0) {
        return -1;
    }
    struct rlimit next = cur;
    if (next.rlim_max != RLIM_INFINITY && soft_val > next.rlim_max) {
        soft_val = next.rlim_max;
    }
    next.rlim_cur = soft_val;
    if (setrlimit(res, &next) != 0) {
        if (errno == EPERM) {
            return 0;
        }
        return -1;
    }
    return 0;
}

static void sandbox_apply_child_rlimits(void) {
    struct rlimit core_rl = { 0, 0 };
    if (setrlimit(RLIMIT_CORE, &core_rl) != 0 && errno != EPERM) {
        _exit(126);
    }
    if (sandbox_set_rlimit_soft(RLIMIT_CPU, 5) != 0) {
        _exit(126);
    }
    if (sandbox_set_rlimit_soft(RLIMIT_FSIZE, 64ULL * 1024ULL * 1024ULL) != 0) {
        _exit(126);
    }
    if (sandbox_set_rlimit_soft(RLIMIT_NOFILE, 256) != 0) {
        _exit(126);
    }
}"""

if old_verify in src:
    src = src.replace(old_verify, new_verify, 1)
else:
    print("WARN: old_verify block not matched verbatim; inspect src/main.c", file=sys.stderr)

if old_rlimit in src:
    src = src.replace(old_rlimit, new_rlimit, 1)
else:
    print("WARN: old_rlimit block not matched verbatim; inspect src/main.c", file=sys.stderr)

p.write_text(src, encoding="utf-8")
PY
git diff src/main.c
