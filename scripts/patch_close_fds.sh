#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

TARGET="src/main.c"
[ -f "$TARGET" ] || { echo "FAIL: missing $TARGET" >&2; exit 1; }

cp "$TARGET" "${TARGET}.bak.fds"

python3 - "$TARGET" <<'PY'
import sys
from pathlib import Path

p = Path(sys.argv[1])
src = p.read_text(encoding="utf-8")

if "sandbox_close_inherited_fds" in src:
    print("SKIP: sandbox_close_inherited_fds already present in src/main.c", file=sys.stderr)
    sys.exit(0)

headers = [
    "#include <dirent.h>",
    "#include <errno.h>",
    "#include <fcntl.h>",
    "#include <limits.h>",
    "#include <stdlib.h>",
    "#include <string.h>",
    "#include <sys/resource.h>",
    "#include <sys/syscall.h>",
    "#include <unistd.h>",
]

for h in headers:
    if h not in src:
        if '#include "c_agent_sandboxd.h"' in src:
            src = src.replace('#include "c_agent_sandboxd.h"', '#include "c_agent_sandboxd.h"\n' + h, 1)
        else:
            src = h + "\n" + src

helper_code = r'''
static int sandbox_fd_in_keep(int fd, const int *keep, size_t keep_len) {
    for (size_t i = 0; i < keep_len; i++) {
        if (keep[i] == fd) {
            return 1;
        }
    }
    return 0;
}

static int sandbox_close_fds_via_proc(const int *keep, size_t keep_len) {
    int dir_fd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        return -1;
    }

#ifdef SYS_getdents64
    unsigned char buf[4096];
    for (;;) {
        long nread = syscall(SYS_getdents64, dir_fd, buf, sizeof(buf));
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(dir_fd);
            return -1;
        }
        if (nread == 0) {
            break;
        }
        long pos = 0;
        while (pos < nread) {
            struct linux_dirent64 {
                unsigned long long d_ino;
                long long d_off;
                unsigned short d_reclen;
                unsigned char d_type;
                char d_name[];
            };
            const struct linux_dirent64 *d = (const struct linux_dirent64 *)(buf + pos);
            if (d->d_name[0] != '.' ||
                (d->d_name[1] != '\0' && (d->d_name[1] != '.' || d->d_name[2] != '\0'))) {
                char *end = NULL;
                errno = 0;
                long fd_val = strtol(d->d_name, &end, 10);
                if (errno == 0 && end && *end == '\0' && fd_val >= 0 && fd_val <= INT_MAX) {
                    int fd = (int)fd_val;
                    if (fd != dir_fd && !sandbox_fd_in_keep(fd, keep, keep_len)) {
                        int rc;
                        do {
                            rc = close(fd);
                        } while (rc < 0 && errno == EINTR);
                    }
                }
            }
            pos += d->d_reclen;
        }
    }
    close(dir_fd);
    return 0;
#else
    close(dir_fd);
    return -1;
#endif
}

static void sandbox_close_inherited_fds(const int *keep, size_t keep_len) {
#if defined(SYS_close_range)
    int has_high_keep = 0;
    for (size_t i = 0; i < keep_len; i++) {
        if (keep[i] > 2) {
            has_high_keep = 1;
            break;
        }
    }
    if (!has_high_keep) {
        long r = syscall(SYS_close_range, 3u, ~0u, 0u);
        if (r == 0) {
            return;
        }
    }
#endif

    if (sandbox_close_fds_via_proc(keep, keep_len) == 0) {
        return;
    }

    struct rlimit rl;
    int max_fd = 1024;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_max != RLIM_INFINITY) {
        if (rl.rlim_max > 0 && rl.rlim_max < 65536) {
            max_fd = (int)rl.rlim_max;
        } else {
            max_fd = 4096;
        }
    }

    for (int fd = 3; fd < max_fd; fd++) {
        if (!sandbox_fd_in_keep(fd, keep, keep_len)) {
            int rc;
            do {
                rc = close(fd);
            } while (rc < 0 && errno == EINTR);
        }
    }
}
'''

anchor_fn = "static int sandbox_verify_exec_target(const char *path)"
if anchor_fn in src:
    src = src.replace(anchor_fn, helper_code + "\n" + anchor_fn, 1)
else:
    print("WARN: could not find sandbox_verify_exec_target definition; append manually", file=sys.stderr)
    src = src + "\n" + helper_code

call_anchor = "if (sandbox_verify_exec_target(tool_path) != 0)"
call_code = """const int sandbox_keep_fds[3] = { 0, 1, 2 };
        sandbox_close_inherited_fds(sandbox_keep_fds, 3u);
        """
if call_anchor in src:
    src = src.replace(call_anchor, call_code + call_anchor, 1)
else:
    print("WARN: could not find sandbox_verify_exec_target call site; verify manually", file=sys.stderr)

p.write_text(src, encoding="utf-8")
PY

git diff src/main.c
