# native/compat/okdisk/server.sh - shared OKDisk server helper for native/compat/okdisk/*.sh.
#
#   OKDISK_SERVER=go (default): builds okdiskctl + okdisk-dav from tracked sources of OKDISK_REPO
#                               (default ../okdisk, OKDISK_REV default main) via `git archive` and
#                               seeds a synthetic pilot/fixture.sh state.
#   OKDISK_SERVER=c:            runs a real prebuilt C okdisk-native daemon (OKDISK_C_BIN) with its
#                               matching okdiskctl (OKDISK_C_CLI) in full `--state` + `--service-dir`
#                               mode (no `--fixture` or test-only routes), enabling the writable
#                               127.0.0.1 share listener via PUT /api/share (persisting service.json)
#                               and verifying reload from service.json on restart.
#
# Callers define: die, say, pass, fail, eq, and (after mktemp) T (and GO when OKDISK_SERVER=go).
# Outputs: OKDISK_SERVER, OKDISK_SHARE, OKDISK_LABEL, CLI, DAVPID, PORT.

okdisk_init() {
  OKDISK_SERVER=${OKDISK_SERVER:-go}
  OKDISK_SHARE=empty
  OKDISK_LABEL=
  OKDISK_FX=
  OKDISK_ADMIN_URL=
  DAVPID=
  PORT=
  case "$OKDISK_SERVER" in
    go)
      OKDISK_REV=${OKDISK_REV:-main}
      if [ -z "${OKDISK_REPO:-}" ]; then
        local common
        common=$(git rev-parse --path-format=absolute --git-common-dir) || die "git common dir"
        OKDISK_REPO=$(dirname "$(dirname "$common")")/okdisk
      fi
      ;;
    c)
      local v
      for v in "${OKDISK_C_BIN:-}" "${OKDISK_C_CLI:-}"; do
        case "$v" in
          /*) [ -x "$v" ] || die "not executable: $v" ;;
          *) die "OKDISK_SERVER=c needs absolute OKDISK_C_BIN and OKDISK_C_CLI" ;;
        esac
      done
      ;;
    *) die "OKDISK_SERVER must be go or c" ;;
  esac
}

okdisk_free_port() {
  python3 -I - "${1:-0}" <<'EOF'
import socket, sys
avoid = int(sys.argv[1])
for _ in range(64):
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    if p != avoid:
        print(p)
        sys.exit(0)
sys.exit(1)
EOF
}

okdisk_ctl() {
  env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" LANG=C \
    "$CLI" --state "$OKDISK_FX/state" "$@"
}

okdisk_setup() { # FX FOLDER...
  OKDISK_FX=$1
  shift
  local dead=http://127.0.0.1:9
  if [ "$OKDISK_SERVER" = go ]; then
    git -C "$OKDISK_REPO" rev-parse --git-dir >/dev/null 2>&1 || die "no OKDisk repository at $OKDISK_REPO"
    OKDISK_SHA=$(git -C "$OKDISK_REPO" rev-parse --verify --quiet "$OKDISK_REV^{commit}") || die "no OKDisk revision $OKDISK_REV"
    git -C "$OKDISK_REPO" archive --format=tar "$OKDISK_SHA" -- pilot/fixture.sh linux/core.mk linux/core \
      linux/include linux/dav linux/pool linux/cmd/okdisk-dav linux/go.mod | tar -x -C "$T/src" || die "git archive okdisk"
    (cd "$T/src" && env HOME="$T/home" TMPDIR="$T/tmp" make -s -f linux/core.mk core BUILD="$T/out" >"$T/out/core.log" 2>&1) ||
      die "okdiskctl build: $(tail -5 "$T/out/core.log")"
    CLI=$T/out/okdiskctl
    local cks
    cks=$(cksum <"$T/out/libokdisk.a" | cut -d' ' -f1)
    env HOME="$T/home" TMPDIR="$T/tmp" LC_ALL=C \
      GOPROXY=off GOTOOLCHAIN=local GOFLAGS=-mod=mod GOENV=off GOWORK=off GOTELEMETRY=off GOSUMDB=off \
      GOCACHE="$T/gocache" GOPATH="$T/gopath" GOTMPDIR="$T/tmp" \
      http_proxy=$dead https_proxy=$dead HTTP_PROXY=$dead HTTPS_PROXY=$dead ALL_PROXY=$dead all_proxy=$dead \
      CGO_ENABLED=1 CGO_CPPFLAGS="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$T/src/linux/core -I$T/src/linux/include -DOKD_CORE_CKSUM=$cks" \
      CGO_LDFLAGS="$T/out/libokdisk.a -lsqlite3" "$GO" build -C "$T/src/linux" -o "$T/out/okdisk-dav" ./cmd/okdisk-dav \
      >"$T/out/go.log" 2>&1 || die "okdisk-dav build: $(tail -5 "$T/out/go.log")"
    env HOME="$T/home" TMPDIR="$T/tmp" sh "$T/src/pilot/fixture.sh" "$OKDISK_FX" "$CLI" >/dev/null || die "fixture"
    local sid d
    sid=$(okdisk_ctl status | tr '{' '\n' | sed -n "s/.*\"id\":\"\([0-9a-f]\{32\}\)\",\"name\":\"$OKDISK_SHARE\".*/\1/p" | head -1)
    [ -n "$sid" ] || die "fixture share id"
    for d in "$@"; do okdisk_ctl folder-create "$sid" "okphotos/$d" >/dev/null || die "folder-create $d"; done
    OKDISK_LABEL=$OKDISK_SHA
    say "OKDisk $OKDISK_SHA: okdiskctl + okdisk-dav built"
  else
    CLI=$OKDISK_C_CLI
    "$OKDISK_C_BIN" --help >"$T/okdisk.usage" 2>&1 || true
    local flag
    for flag in --state --service-dir --cli --admin-port; do
      grep -q -- "$flag" "$T/okdisk.usage" || die "$OKDISK_C_BIN usage lacks $flag: $(head -c 300 "$T/okdisk.usage")"
    done
    "$CLI" >"$T/okdisk.ctl.usage" 2>&1 || true
    grep -q 'okdiskctl --state STATE COMMAND' "$T/okdisk.ctl.usage" || die "okdiskctl usage: $(head -c 200 "$T/okdisk.ctl.usage")"
    mkdir -m 700 "$OKDISK_FX" "$OKDISK_FX/stores" "$OKDISK_FX/stores/alpha" "$OKDISK_FX/stores/beta" || die "okdisk fx dirs"
    okdisk_ctl register "$OKDISK_FX/stores/alpha" >/dev/null || die "okdiskctl register alpha"
    okdisk_ctl register "$OKDISK_FX/stores/beta" >/dev/null || die "okdiskctl register beta"
    local out sid d
    out=$(okdisk_ctl mkdir "$OKDISK_SHARE" 1) || die "okdiskctl mkdir $OKDISK_SHARE"
    sid=$(printf '%s\n' "$out" | jq -r '.id // empty')
    [ -n "$sid" ] || die "okdiskctl mkdir $OKDISK_SHARE: no id in $out"
    for d in "$@"; do okdisk_ctl folder-create "$sid" "okphotos/$d" >/dev/null || die "folder-create $d"; done
    OKDISK_LABEL=c
    say "OKDisk C daemon: $OKDISK_C_BIN (state=$OKDISK_FX/state)"
  fi
}

okdisk_start() {
  local dead=http://127.0.0.1:9
  : >"$T/dav.out"
  : >"$T/dav.err"
  if [ "$OKDISK_SERVER" = go ]; then
    env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" LANG=C \
      http_proxy=$dead https_proxy=$dead HTTP_PROXY=$dead HTTPS_PROXY=$dead ALL_PROXY=$dead all_proxy=$dead \
      "$T/out/okdisk-dav" --state "$OKDISK_FX/state" --ctl "$CLI" \
      --host 127.0.0.1 --port "${PORT:-0}" --writable >"$T/dav.out" 2>"$T/dav.err" </dev/null &
    DAVPID=$!
    local p=
    for _ in $(seq 200); do
      p=$(sed -n 's/^DAV listening on 127\.0\.0\.1:\([1-9][0-9]*\)$/\1/p' "$T/dav.err" | head -1)
      [ -n "$p" ] && break
      kill -0 "$DAVPID" 2>/dev/null || die "okdisk-dav exited: $(cat "$T/dav.err")"
      sleep 0.05
    done
    [ -n "$p" ] || die "okdisk-dav: no listening line: $(cat "$T/dav.err")"
    if [ -n "$PORT" ] && [ "$p" != "$PORT" ]; then die "okdisk-dav bound $p, want $PORT"; fi
    PORT=$p
  else
    local ap=0
    [ -n "$PORT" ] && { ap=$(okdisk_free_port "$PORT") || die "free admin port"; }
    env -i PATH=/usr/bin:/bin HOME="$T/home" TMPDIR="$T/tmp" LANG=C \
      http_proxy=$dead https_proxy=$dead HTTP_PROXY=$dead HTTPS_PROXY=$dead ALL_PROXY=$dead all_proxy=$dead \
      "$OKDISK_C_BIN" --state "$OKDISK_FX/state" --service-dir "$OKDISK_FX/service" \
      --cli "$CLI" --admin-port "$ap" >"$T/dav.out" 2>"$T/dav.err" </dev/null &
    DAVPID=$!
    OKDISK_ADMIN_URL=
    for _ in $(seq 200); do
      OKDISK_ADMIN_URL=$(sed -n '1s|^okdisk-native: admin site \(http://127\.0\.0\.1:[1-9][0-9]*\)/$|\1|p' "$T/dav.out")
      [ -n "$OKDISK_ADMIN_URL" ] && break
      kill -0 "$DAVPID" 2>/dev/null || die "okdisk-native exited: $(cat "$T/dav.err")"
      sleep 0.05
    done
    [ -n "$OKDISK_ADMIN_URL" ] || die "okdisk-native: no admin URL: $(cat "$T/dav.err")"
    local code st
    if [ ! -f "$OKDISK_FX/service/service.json" ]; then
      [ -n "$PORT" ] || { PORT=$(okdisk_free_port) || die "free share port"; }
      code=$(curl -s --noproxy '*' -m 20 -o "$T/okdisk.share.json" -w '%{http_code}' -X PUT \
        -H 'X-OKDisk-Admin: 1' -H 'Content-Type: application/json' \
        --data-binary "{\"enabled\":true,\"host\":\"127.0.0.1\",\"port\":$PORT,\"writable\":true}" \
        "$OKDISK_ADMIN_URL/api/share") || code=000
      st=$(jq -r '[.status.running, .status.writable, .status.port, .config.enabled, .config.writable] | map(tostring) | join(" ")' "$T/okdisk.share.json" 2>/dev/null)
      [ "$code/$st" = "200/true true $PORT true true" ] || die "okdisk-native PUT /api/share: $code $(head -c 300 "$T/okdisk.share.json")"
      [ -f "$OKDISK_FX/service/service.json" ] && [ "$(stat -c %a "$OKDISK_FX/service/service.json")" = 600 ] ||
        die "okdisk-native did not persist service.json (mode 600)"
      pass
    else
      code=$(curl -s --noproxy '*' -m 20 -o "$T/okdisk.share.json" -w '%{http_code}' \
        -H 'X-OKDisk-Admin: 1' "$OKDISK_ADMIN_URL/api/share") || code=000
      st=$(jq -r '[.status.running, .status.writable, .status.port, .config.enabled, .config.writable] | map(tostring) | join(" ")' "$T/okdisk.share.json" 2>/dev/null)
      [ "$code/$st" = "200/true true $PORT true true" ] || die "okdisk-native reload /api/share: $code $(head -c 300 "$T/okdisk.share.json")"
      pass
    fi
  fi
}

okdisk_stop() {
  [ -n "${DAVPID:-}" ] || return 0
  local rc=0
  kill -TERM "$DAVPID" 2>/dev/null || true
  wait "$DAVPID" || rc=$?
  DAVPID=
  eq "okdisk ($OKDISK_SERVER): stop exit status" "$rc" 0
  if grep -qiE 'panic|data race|AddressSanitizer|UndefinedBehaviorSanitizer' "$T/dav.err" 2>/dev/null; then
    fail "okdisk ($OKDISK_SERVER) stderr: $(head -c 400 "$T/dav.err")"
  fi
}
