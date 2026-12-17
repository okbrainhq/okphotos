#!/bin/sh
# tests/ci.sh - `make ci`: the whole check in one command, from a plain shell on Linux or macOS
# (native C backend only; no Go required; see docs/GATES.md).
#
# Steps, in order (each a make target; its output goes to the terminal and to build/ci/<step>.log):
#   build          everything builds (a failure stops here: nothing else can run)
#   test           C core unit tests (`core-test`) + native daemon suite (`native-check`)
#   test-sdk       vendored OkCore SDK verification, standalone clone & negative tamper checks
#   bench-gate     C core performance budgets (tests/bench/budgets.txt; enforced ones only fail)
#   test-ui        UI unit tests and browser passes against build/okphotos-native (SKIPPED without Node/Chromium)
#   test-dist      Linux: tarball reproducibility, install, systemd-style run, uninstall (SKIPPED on macOS)
#   test-macos     macOS: bundle, icon, menu and launcher lifecycle checks (SKIPPED on Linux)
# Every step runs even when an earlier one (after build) failed; the summary lists them all and
# the exit status is 1 when any failed. CI_STEPS="test bench-gate" runs a subset;
# STRICT=1 turns SKIPPED steps into failures (passed on to make).
set -u
cd "$(dirname "$0")/.."
MAKE="${MAKE:-make}"
HOST_OS=$(uname -s)
default_steps="build test test-sdk bench-gate test-ui test-dist"
[ "$HOST_OS" = Darwin ] && default_steps="build test test-sdk bench-gate test-ui test-macos"
steps="${CI_STEPS:-$default_steps}"
logs="${BUILD:-build}/ci"
mkdir -p "$logs"

summary=""
failed=0
start_all=$(date +%s)

add() { # step result seconds note
  summary="$summary$(printf '  %-14s %-8s %6ss  %s' "$1" "$2" "$3" "$4")
"
}

run_step() {
  step="$1"
  log="$logs/$step.log"
  echo
  echo "==== ci: $step ===================================================================="
  t0=$(date +%s)
  rcfile="$logs/.$step.rc"
  { "$MAKE" "$step"; echo $? > "$rcfile"; } 2>&1 | tee "$log"
  rc=$(cat "$rcfile" 2>/dev/null || echo 1)
  rm -f "$rcfile"
  secs=$(( $(date +%s) - t0 ))
  note=""
  case "$step" in
    bench-gate) note=$(grep -E '^bench-gate: (PASSED|FAILED)' "$log" | tail -1) ;;
    test-sdk)   note=$(grep -E '^test-sdk: ' "$log" | tail -1) ;;
    test)
      n_nat=$(grep -c '^native-check: ' "$log" 2>/dev/null || true)
      note="core-test + ${n_nat} native suites"
      ;;
  esac
  if [ "$rc" -eq 0 ] && grep -qE "^$step: (SKIPPED|PLACEHOLDER)" "$log"; then
    add "$step" SKIPPED "$secs" "$(grep -E "^$step: (SKIPPED|PLACEHOLDER)" "$log" | head -1 | cut -c1-90)"
  elif [ "$rc" -eq 0 ]; then
    add "$step" ok "$secs" "$note"
  else
    add "$step" FAILED "$secs" "exit $rc; log $log ${note:+($note)}"
    failed=1
  fi
  return "$rc"
}

for step in $steps; do
  case "$step" in
    test-macos)
      if [ "$HOST_OS" != Darwin ]; then
        if [ "${STRICT:-0}" = 1 ]; then
          add test-macos FAILED 0 "macOS only (this is $HOST_OS; STRICT=1)"
          failed=1
        else
          add test-macos SKIPPED 0 "macOS only (on Linux: make test-dist)"
        fi
        continue
      fi
      run_step test-macos ;;
    build)
      if ! run_step build; then
        echo "ci: the build failed; nothing else can run" >&2
        break
      fi ;;
    *)
      run_step "$step" ;;
  esac
done

total=$(( $(date +%s) - start_all ))
echo
echo "==== ci summary ($HOST_OS, $(date '+%Y-%m-%d %H:%M'), ${total}s) ===="
printf '%s' "$summary"
if [ "$failed" -ne 0 ]; then
  echo "ci: FAILED (logs in $logs/)"
  exit 1
fi
echo "ci: PASSED (SKIPPED steps need input or OS that is not here; see docs/GATES.md)"
