#!/usr/bin/env bash
set -euo pipefail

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

old_resolve = """static const char *resolve_allowed_tool(const char *name) {
    static char resolved[512];"""

new_resolve = """static int resolve_allowed_tool(const char *name, char *out, size_t out_cap) {
    if (!name || !out || out_cap == 0u) {
        return 0;
    }"""

if old_resolve not in src:
    raise SystemExit("FAIL: resolve_allowed_tool signature/static buffer not found")

src = src.replace(old_resolve, new_resolve, 1)

start = src.find("static int resolve_allowed_tool(")
end = src.find("\n}", start)
if start != -1 and end != -1:
    body = src[start:end].replace("return NULL;", "return 0;")
    src = src[:start] + body + src[end:]

replacements = [
    (
        "if (pick_tool_path(env_prefix, name, resolved, sizeof(resolved))) {\n        return resolved;\n    }",
        "if (pick_tool_path(env_prefix, name, out, out_cap)) {\n        return 1;\n    }",
    ),
    (
        "if (pick_tool_path(C_AGENT_DEFAULT_TOOL_PREFIX, name, resolved, sizeof(resolved))) {\n        return resolved;\n    }",
        "if (pick_tool_path(C_AGENT_DEFAULT_TOOL_PREFIX, name, out, out_cap)) {\n        return 1;\n    }",
    ),
    (
        "if (pick_tool_path(sys_prefix, name, resolved, sizeof(resolved))) {\n        return resolved;\n    }",
        "if (pick_tool_path(sys_prefix, name, out, out_cap)) {\n        return 1;\n    }",
    ),
    (
        "if (pick_tool_path(\"/usr\", name, resolved, sizeof(resolved))) {\n        return resolved;\n    }",
        "if (pick_tool_path(\"/usr\", name, out, out_cap)) {\n        return 1;\n    }",
    ),
    (
        "if (pick_tool_path(\"\", name, resolved, sizeof(resolved))) {\n        return resolved;\n    }",
        "if (pick_tool_path(\"\", name, out, out_cap)) {\n        return 1;\n    }",
    ),
    (
        "    const char *tool_path = resolve_allowed_tool(argv[1]);\n    if (!tool_path) {",
        "    char tool_path[512];\n    if (!resolve_allowed_tool(argv[1], tool_path, sizeof(tool_path))) {",
    ),
]

for old, new in replacements:
    if old not in src:
        raise SystemExit(f"FAIL: snippet not found:\n{old}")
    src = src.replace(old, new, 1)

old_fork = """    pid_t pid = fork();
    if (pid < 0) {"""

new_fork = """    const char *env_prefix = getenv("C_AGENT_TOOL_PREFIX");
    char prefix_buf[256];
    const char *src_prefix = (env_prefix && env_prefix[0] != '\\0')
        ? env_prefix
        : C_AGENT_DEFAULT_TOOL_PREFIX;
    (void)snprintf(prefix_buf, sizeof(prefix_buf), "%s", src_prefix);

    pid_t pid = fork();
    if (pid < 0) {"""

if old_fork not in src:
    raise SystemExit("FAIL: fork block not found")
src = src.replace(old_fork, new_fork, 1)

old_child_env = """        char path_env[512];
        const char *env_prefix = getenv("C_AGENT_TOOL_PREFIX");
        const char *prefix = (env_prefix && env_prefix[0] != '\\0')
            ? env_prefix
            : C_AGENT_DEFAULT_TOOL_PREFIX;
        (void)snprintf(path_env, sizeof(path_env), "PATH=%s/bin:/usr/bin:/bin", prefix);"""

new_child_env = """        char path_env[512];
        (void)snprintf(path_env, sizeof(path_env), "PATH=%s/bin:/usr/bin:/bin", prefix_buf);"""

if old_child_env not in src:
    raise SystemExit("FAIL: child path_env block not found")
src = src.replace(old_child_env, new_child_env, 1)

old_timeout_wait = """    if (timed_out) {
        if (kill(-pid, SIGKILL) != 0) {
            (void)kill(pid, SIGKILL);
        }
        (void)waitpid(pid, &status, 0);"""

new_timeout_wait = """    if (timed_out) {
        if (kill(-pid, SIGKILL) != 0) {
            (void)kill(pid, SIGKILL);
        }
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) {
                break;
            }
        }"""

if old_timeout_wait not in src:
    raise SystemExit("FAIL: timeout waitpid block not found")
src = src.replace(old_timeout_wait, new_timeout_wait, 1)

path.write_text(src, encoding="utf-8")
print("patched:", path)
PY
