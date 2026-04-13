#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CHECK_ROOT="$ROOT_DIR/reports/check"
STAMP="$(date +%Y%m%d-%H%M%S)"
LOG_DIR="$CHECK_ROOT/$STAMP"
LATEST_LINK="$CHECK_ROOT/latest"

MAKE_JOBS="${MAKE_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}"
BOOT_CPUS="${BOOT_CPUS:-1}"
BOOT_TIMEOUT="${BOOT_TIMEOUT:-20s}"
RUN_GRADE="${RUN_GRADE:-0}"

mkdir -p "$LOG_DIR"
ln -sfn "$STAMP" "$LATEST_LINK"

BUILD_LOG="$LOG_DIR/build.log"
BOOT_LOG="$LOG_DIR/boot.log"
GRADE_LOG="$LOG_DIR/grade.log"

info() {
  printf '[check] %s\n' "$1"
}

run_and_log() {
  local name="$1"
  local logfile="$2"
  shift 2

  info "$name"
  (
    cd "$ROOT_DIR"
    "$@"
  ) >"$logfile" 2>&1
}

require_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    printf '[check] missing command: %s\n' "$1" >&2
    exit 1
  fi
}

require_cmd make
require_cmd timeout
require_cmd qemu-system-riscv64

run_and_log "make clean" "$LOG_DIR/clean.log" make clean
run_and_log "make -j$MAKE_JOBS" "$BUILD_LOG" make -j"$MAKE_JOBS"

info "minimal boot smoke test"
set +e
(
  cd "$ROOT_DIR"
  timeout "$BOOT_TIMEOUT" make qemu CPUS="$BOOT_CPUS"
) >"$BOOT_LOG" 2>&1
boot_rc=$?
set -e

if [ "$boot_rc" -ne 0 ] && [ "$boot_rc" -ne 124 ]; then
  printf '[check] qemu boot failed, see %s\n' "$BOOT_LOG" >&2
  exit "$boot_rc"
fi

if ! grep -q "xv6 kernel is booting" "$BOOT_LOG"; then
  printf '[check] boot marker missing: xv6 kernel is booting\n' >&2
  printf '[check] see %s\n' "$BOOT_LOG" >&2
  exit 1
fi

if ! grep -q "init: starting sh" "$BOOT_LOG"; then
  printf '[check] boot marker missing: init: starting sh\n' >&2
  printf '[check] see %s\n' "$BOOT_LOG" >&2
  exit 1
fi

if grep -q "panic:" "$BOOT_LOG"; then
  printf '[check] kernel panic detected during boot, see %s\n' "$BOOT_LOG" >&2
  exit 1
fi

if [ "$RUN_GRADE" = "1" ]; then
  if [ -f "$ROOT_DIR/grade-lab-util" ]; then
    run_and_log "make grade" "$GRADE_LOG" make grade
  else
    info "RUN_GRADE=1 but no grade script found for current LAB, skip"
  fi
fi

info "all checks passed"
info "logs: $LOG_DIR"
