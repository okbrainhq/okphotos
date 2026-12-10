#!/bin/sh
# tests/ci.sh - `make ci`: the whole check in one command, from a plain shell on Linux or macOS
# (WP-E1; PLAN.md 10; docs/GATES.md). No hosted-CI configuration: run it on the machine.
#
# Steps, in order (each a make target; its output goes to the terminal and to build/ci/<step>.log):
#   build          everything builds (a failure stops here: nothing else can run)
#   test           the quick baseline
#   storage-gate   crash and fault matrices, invariant coverage
#   bench-gate     PLAN 7.7 budgets (enforced ones only fail)
#   test-ui        unit tests and browser passes of the web UI (SKIPPED without Node/Chromium)
#   test-samples   needs the local RAW sample set (SKIPPED without it)
#   test-roots     needs the owner's three directories (SKIPPED without OKPHOTOS_TEST_ROOTS,
#                  OKPHOTOS_TEST_ROOT_* or OKPHOTOS_TEST_ROOTS_FILE)
#   test-dist      the Linux tarball: reproducible, installed into a scratch prefix, run as its
#                  systemd unit would, uninstalled (WP-E4; SKIPPED on macOS, which has
#                  `make test-macos` instead)
# Every step runs even when an earlier one (after build) failed; the summary lists them all and
# the exit status is 1 when any failed. CI_STEPS="test storage-gate" runs a subset;
# STRICT=1 turns the SKIPPED steps into failures (it is passed on to make).
set -u
cd "$(dirname "$0")/.."
MAKE="${MAKE:-make}"
steps="${CI_STEPS:-build test storage-gate bench-gate test-ui test-samples test-roots test-dist}"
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
    storage-gate) note=$(grep -E '^storage-gate: (PASSED|FAILED)' "$log" | tail -1) ;;
    bench-gate)   note=$(grep -E '^bench-gate: (PASSED|FAILED)' "$log" | tail -1) ;;
    test)         note="$(grep -c '^ok ' "$log") Go packages ok" ;;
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

roots_given() {
  [ -n "${OKPHOTOS_TEST_ROOTS:-}" ] || [ -n "${OKPHOTOS_TEST_ROOT_WORKING:-}" ] || [ -n "${OKPHOTOS_TEST_ROOTS_FILE:-}" ]
}

for step in $steps; do
  case "$step" in
    test-roots)
      if ! roots_given; then
        if [ "${STRICT:-0}" = 1 ]; then
          add test-roots FAILED 0 "needs OKPHOTOS_TEST_ROOTS=working,picked,backup (STRICT=1)"
          failed=1
        else
          add test-roots SKIPPED 0 "needs the owner's directories: OKPHOTOS_TEST_ROOTS=working,picked,backup"
        fi
        continue
      fi
      run_step test-roots ;;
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
echo "==== ci summary ($(uname -s), $(date '+%Y-%m-%d %H:%M'), ${total}s) ===="
printf '%s' "$summary"
if [ "$failed" -ne 0 ]; then
  echo "ci: FAILED (logs in $logs/)"
  exit 1
fi
echo "ci: PASSED (SKIPPED steps need input that is not here; see docs/GATES.md)"
