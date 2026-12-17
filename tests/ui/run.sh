#!/bin/sh
# tests/ui/run.sh - the `make test-ui` hook (opt-in; PLAN.md 10, WP-D1).
#
# 1. Unit tests of the UI's pure logic and the mock API under Node's built-in test runner
#    (tests/ui/*.test.mjs): keyboard registry, store, routing, filter grammar, marks rules,
#    and a walk over every endpoint of the docs/API.md index against the mock.
# 2. A browser smoke pass (tests/ui/smoke.mjs) through headless Chromium and the DevTools
#    protocol: the shell on the mock and on the daemon, keyboard reachability, cheat sheet,
#    dialogs, toasts, and no exceptions, console errors or CSP violations; then every module
#    pass tests/ui/*.smoke.mjs (library.smoke.mjs: grid scrolling, marks, filters, views), and
#    the WP-E2 passes against the real daemon: journey.smoke.mjs (import → marks → filter →
#    Develop → export → plan → apply → backup → restore), states.smoke.mjs (no library, no roots,
#    root offline, failed job, event stream cut, daemon restart), visual.smoke.mjs (every screen
#    at three sizes with layout, contrast and focus assertions) and perf.smoke.mjs (the track D
#    budgets on a 100,000-photo library). tests/ui/CHECKLIST.md maps every promise to its test.
#
# Every page gets its own browser storage (lib/cdp.mjs), so a daemon pass never sees what a mock
# pass saved. The E2 passes keep their scratch under $UI_SCRATCH (default ~/data/okphotos-ui-
# scratch when ~/data exists) and remove it; OKPHOTOS_SAMPLES adds a pass over real sample files.
#
# Needs Node 22 or later (built-in test runner, WebSocket) and, for step 2, a Chromium: $CHROME,
# Playwright's cached headless shell, or chromium/google-chrome in the usual places. No npm
# packages. Missing tools make a step SKIPPED (a failure with STRICT=1).
# Environment: OKPHOTOS_DAEMON (default build/okphotos-native), UI_SHOTS=dir to keep screenshots.
set -eu
cd "$(dirname "$0")/../.."
strict="${STRICT:-0}"

skip() {
  echo "test-ui: SKIPPED: $1"
  if [ "$strict" = 1 ]; then echo "test-ui: FAILED: nothing was tested (STRICT=1)" >&2; exit 1; fi
}

if ! command -v node >/dev/null 2>&1; then skip "node not found"; exit 0; fi
major=$(node -p 'process.versions.node.split(".")[0]')
if [ "$major" -lt 22 ]; then skip "Node $major is too old (22 or later)"; exit 0; fi

echo "test-ui: unit tests (node --test)"
node --test --test-reporter=dot "tests/ui/*.test.mjs"

daemon="${OKPHOTOS_DAEMON:-build/okphotos-native}"
if [ ! -x "$daemon" ]; then echo "test-ui: daemon $daemon not built (run make native)" >&2; exit 1; fi
echo "test-ui: browser smoke pass"
if [ -n "${UI_SHOTS:-}" ]; then
  node tests/ui/smoke.mjs --daemon "$daemon" --shots "$UI_SHOTS"
else
  node tests/ui/smoke.mjs --daemon "$daemon"
fi
# Module passes (tests/ui/<module>.smoke.mjs, e.g. library.smoke.mjs of WP-D2), same arguments.
for f in tests/ui/*.smoke.mjs; do
  [ -e "$f" ] || continue
  echo "test-ui: $(basename "$f" .smoke.mjs) pass"
  if [ -n "${UI_SHOTS:-}" ]; then node "$f" --daemon "$daemon" --shots "$UI_SHOTS"; else node "$f" --daemon "$daemon"; fi
done
