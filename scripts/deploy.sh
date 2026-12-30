#!/usr/bin/env bash
set -euo pipefail

RUNTIME_DIR="${RUNTIME_DIR:-$HOME/c-agent-runtime}"
SANDBOXD_DIR="${SANDBOXD_DIR:-$HOME/c-agent-sandboxd}"
PREFIX="${PREFIX:-/usr/local}"
SYSTEMDDIR="${SYSTEMDDIR:-/etc/systemd/system}"
STATE_DIR="${STATE_DIR:-/var/lib/c-agent-sandboxd}"
SERVICE_NAME="${SERVICE_NAME:-c-agent-sandboxd.service}"
RUN_HEAVY_STRESS="${RUN_HEAVY_STRESS:-0}"

BIN_DEST="$PREFIX/bin/c-agent-sandboxd"
UNIT_DEST="$SYSTEMDDIR/$SERVICE_NAME"
RELEASES_DIR="$STATE_DIR/releases"
MANIFEST="$STATE_DIR/last_deploy.env"

USE_SUDO=""
if [ "$(id -u)" -ne 0 ]; then
  if command -v sudo >/dev/null 2>&1; then
    USE_SUDO="sudo"
  fi
fi

run_priv() {
  if [ -n "$USE_SUDO" ]; then
    sudo "$@"
  else
    "$@"
  fi
}

usage() {
  cat <<USAGE
Usage: $0 [--rollback] [--dry-systemd]
  --rollback     Restore previous backed-up binary and unit from STATE_DIR
  --dry-systemd  Skip systemctl daemon-reload/restart (for non-systemd shells)
USAGE
}

DO_ROLLBACK=0
DRY_SYSTEMD=0
for arg in "$@"; do
  case "$arg" in
    --rollback) DO_ROLLBACK=1 ;;
    --dry-systemd) DRY_SYSTEMD=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown arg: $arg" >&2; usage; exit 2 ;;
  esac
done

restore_previous() {
  if [ ! -f "$MANIFEST" ]; then
    echo "rollback failed: no manifest at $MANIFEST" >&2
    exit 1
  fi

  # shellcheck disable=SC1090
  source "$MANIFEST"
  if [ -z "${PREV_BIN:-}" ] || [ ! -f "$PREV_BIN" ]; then
    echo "rollback failed: PREV_BIN missing" >&2
    exit 1
  fi

  local rt_rev sb_rev
  rt_rev="${PREV_RUNTIME_REV:-${RUNTIME_REV_CUR:-unknown}}"
  sb_rev="${PREV_SANDBOXD_REV:-${SANDBOXD_REV_CUR:-unknown}}"
  echo "rolling back to runtime=${rt_rev} sandboxd=${sb_rev} (deployed_at=${DEPLOYED_AT:-unknown})"
  run_priv install -d "$(dirname "$BIN_DEST")"
  run_priv install -m 0755 "$PREV_BIN" "$BIN_DEST"

  if [ -n "${PREV_UNIT:-}" ] && [ -f "$PREV_UNIT" ]; then
    run_priv install -d "$(dirname "$UNIT_DEST")"
    run_priv install -m 0644 "$PREV_UNIT" "$UNIT_DEST"
  fi

  if [ "$DRY_SYSTEMD" -eq 0 ] && command -v systemctl >/dev/null 2>&1; then
    run_priv systemctl daemon-reload
    run_priv systemctl restart "$SERVICE_NAME"
    run_priv systemctl is-active "$SERVICE_NAME"
  fi
}

if [ "$DO_ROLLBACK" -eq 1 ]; then
  restore_previous
  exit 0
fi

git -C "$RUNTIME_DIR" pull --ff-only
git -C "$SANDBOXD_DIR" pull --ff-only

RUNTIME_REV="$(git -C "$RUNTIME_DIR" rev-parse --short HEAD)"
SANDBOXD_REV="$(git -C "$SANDBOXD_DIR" rev-parse --short HEAD)"
TS="$(date -u +%Y%m%dT%H%M%SZ)"
REL_DIR="$RELEASES_DIR/${TS}_${SANDBOXD_REV}"

echo "deploying runtime_rev=$RUNTIME_REV sandboxd_rev=$SANDBOXD_REV arch=$(uname -m)"

make -C "$RUNTIME_DIR" -s clean
make -C "$RUNTIME_DIR" -s lib
run_priv make -C "$RUNTIME_DIR" -s install PREFIX="$PREFIX"
make -C "$RUNTIME_DIR" -s clean

export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
pkg-config --exists c-agent-runtime
pkg-config --modversion c-agent-runtime >/dev/null

make -C "$SANDBOXD_DIR" -s clean
make -C "$SANDBOXD_DIR" -s test
make -C "$SANDBOXD_DIR" -s
make -C "$SANDBOXD_DIR" -s smoke

run_priv install -d "$REL_DIR" "$STATE_DIR"
PREV_BIN=""
PREV_UNIT=""
if [ -f "$BIN_DEST" ]; then
  PREV_BIN="$REL_DIR/c-agent-sandboxd.prev"
  run_priv cp -p "$BIN_DEST" "$PREV_BIN"
fi
if [ -f "$UNIT_DEST" ]; then
  PREV_UNIT="$REL_DIR/c-agent-sandboxd.service.prev"
  run_priv cp -p "$UNIT_DEST" "$PREV_UNIT"
fi

PREV_RUNTIME_REV=""
PREV_SANDBOXD_REV=""
if [ -f "$MANIFEST" ]; then
  # shellcheck disable=SC1090
  source "$MANIFEST"
  PREV_RUNTIME_REV="${RUNTIME_REV_CUR:-}"
  PREV_SANDBOXD_REV="${SANDBOXD_REV_CUR:-}"
fi

on_deploy_err() {
  local rc=$?
  echo "deploy failed (rc=$rc), attempting rollback..." >&2
  if [ -n "$PREV_BIN" ] && [ -f "$PREV_BIN" ]; then
    run_priv install -m 0755 "$PREV_BIN" "$BIN_DEST" || true
    if [ -n "$PREV_UNIT" ] && [ -f "$PREV_UNIT" ]; then
      run_priv install -m 0644 "$PREV_UNIT" "$UNIT_DEST" || true
    fi
    if [ "$DRY_SYSTEMD" -eq 0 ] && command -v systemctl >/dev/null 2>&1; then
      run_priv systemctl daemon-reload || true
      run_priv systemctl restart "$SERVICE_NAME" || true
    fi
  fi
  exit "$rc"
}
trap on_deploy_err ERR

if [ "${RUN_HEAVY_STRESS:-0}" -eq 1 ]; then
  tmp_dir="${TMPDIR:-/tmp}"
  stress_bin="$tmp_dir/heavy_stress_$$"
  sock="$tmp_dir/deploy-heavy-$$.sock"
  log="$tmp_dir/deploy-heavy-$$.log"
  pfx="$tmp_dir/deploy-pfx-$$"
  to_sock="$tmp_dir/deploy-to-$$.sock"
  to_log="$tmp_dir/deploy-to-$$.log"
  dpid=""
  tpid=""
  cleanup_stress() {
    [ -n "$tpid" ] && kill -TERM "$tpid" 2>/dev/null || true
    [ -n "$tpid" ] && wait "$tpid" 2>/dev/null || true
    [ -n "$dpid" ] && kill -TERM "$dpid" 2>/dev/null || true
    [ -n "$dpid" ] && wait "$dpid" 2>/dev/null || true
    rm -rf "$stress_bin" "$sock" "$log" "$pfx" "$to_sock" "$to_log"
  }
  cc -std=c11 -O2 -pthread -Wall -Wextra -Werror "$SANDBOXD_DIR/tests/heavy_stress.c" -o "$stress_bin"
  mkdir -p "$pfx/bin"
  cat > "$pfx/bin/pwd" <<'P'
#!/usr/bin/env sh
sleep 4
P
  chmod +x "$pfx/bin/pwd"
  stress_tool_prefix="${C_AGENT_TOOL_PREFIX:-}"
  if [ -z "$stress_tool_prefix" ] && [ ! -x "/usr/bin/echo" ]; then
    if [ -n "${TERMUX__PREFIX:-}" ] && [ -x "$TERMUX__PREFIX/bin/echo" ]; then
      stress_tool_prefix="$TERMUX__PREFIX"
    else
      echo_bin="$(which echo 2>/dev/null || true)"
      case "$echo_bin" in
        /*)
          if [ -x "$echo_bin" ]; then
            stress_tool_prefix="$(cd "$(dirname "$echo_bin")/.." && pwd)"
          fi
          ;;
      esac
    fi
  fi
  if [ -n "$stress_tool_prefix" ]; then
    C_AGENT_SANDBOX_SOCK="$sock" C_AGENT_TOOL_PREFIX="$stress_tool_prefix" C_AGENT_TIMEOUT_MS=3000 "$SANDBOXD_DIR/build/c-agent-sandboxd" >"$log" 2>&1 &
  else
    C_AGENT_SANDBOX_SOCK="$sock" C_AGENT_TIMEOUT_MS=3000 "$SANDBOXD_DIR/build/c-agent-sandboxd" >"$log" 2>&1 &
  fi
  dpid=$!
  for _ in $(seq 1 60); do [ -S "$sock" ] && break; sleep 0.05; done
  C_AGENT_SANDBOX_SOCK="$to_sock" C_AGENT_TOOL_PREFIX="$pfx" C_AGENT_TIMEOUT_MS=250 "$SANDBOXD_DIR/build/c-agent-sandboxd" >"$to_log" 2>&1 &
  tpid=$!
  for _ in $(seq 1 60); do [ -S "$to_sock" ] && break; sleep 0.05; done
  "$stress_bin" "$sock" "$to_sock"
  kill -TERM "$tpid"; wait "$tpid"; tpid=""
  kill -TERM "$dpid"; wait "$dpid"; dpid=""
  grep -q "c-agent-sandboxd stopped cleanly" "$log"
  grep -q "c-agent-sandboxd stopped cleanly" "$to_log"
  cleanup_stress
fi
run_priv make -C "$SANDBOXD_DIR" -s install PREFIX="$PREFIX" SYSTEMDDIR="$SYSTEMDDIR"

if [ "$DRY_SYSTEMD" -eq 0 ] && command -v systemctl >/dev/null 2>&1; then
  run_priv systemctl daemon-reload
  run_priv systemctl restart "$SERVICE_NAME"
  run_priv systemctl is-active "$SERVICE_NAME"
fi

trap - ERR

tmp_manifest="$(mktemp)"
cat > "$tmp_manifest" <<MANIFEST_EOF
DEPLOYED_AT=$TS
RUNTIME_REV_CUR=$RUNTIME_REV
SANDBOXD_REV_CUR=$SANDBOXD_REV
PREV_RUNTIME_REV=$PREV_RUNTIME_REV
PREV_SANDBOXD_REV=$PREV_SANDBOXD_REV
PREV_BIN=$PREV_BIN
PREV_UNIT=$PREV_UNIT
MANIFEST_EOF
run_priv install -m 0644 "$tmp_manifest" "$MANIFEST"
rm -f "$tmp_manifest"

echo "deploy ok: runtime_rev=$RUNTIME_REV sandboxd_rev=$SANDBOXD_REV manifest=$MANIFEST"
