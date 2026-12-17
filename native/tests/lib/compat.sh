# native/tests/lib/compat.sh - POSIX helpers shared by native/tests/*.sh on Linux and macOS.
# Kept outside native/tests/*.sh so NATIVE_TESTS wildcard does not execute it as a test.

_OKP_DARWIN=0
[ "$(uname -s)" = Darwin ] && _OKP_DARWIN=1

_OKP_HAS_FLOCK=0
command -v flock >/dev/null 2>&1 && _OKP_HAS_FLOCK=1

if [ "$_OKP_DARWIN" = 1 ]; then
  wc() {
    _w=$(command wc "$@") || return $?
    printf '%s\n' "$_w" | sed 's/^[[:space:]]*//'
  }
fi

st_mode() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f %Lp "$@"; else stat -c %a "$@"; fi
}

st_size() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f %z "$@"; else stat -c %s "$@"; fi
}

st_nlink() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f %l "$@"; else stat -c %h "$@"; fi
}

st_ino() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f %i "$@"; else stat -c %i "$@"; fi
}

st_mtime() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f %m "$@"; else stat -c %Y "$@"; fi
}

st_dev() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f %d "$@"; else stat -c %d "$@"; fi
}

st_ism() {
  if [ "$_OKP_DARWIN" = 1 ]; then stat -f '%i %z %m' "$@"; else stat -c '%i %s %Y' "$@"; fi
}

st_type_mode() {
  if [ "$_OKP_DARWIN" = 1 ]; then
    for _p in "$@"; do
      if [ -d "$_p" ]; then _t="directory"
      elif [ -L "$_p" ]; then _t="symbolic link"
      elif [ -f "$_p" ]; then _t="regular file"
      else _t="other"
      fi
      printf '%s %s\n' "$_t" "$(stat -f %Lp "$_p")"
    done
  else
    stat -c '%F %a' "$@"
  fi
}

# Portable in-place sed (no GNU-only \n in replacement; use sed_i for simple edits).
sed_i() {
  if [ "$_OKP_DARWIN" = 1 ]; then
    _expr=$1; shift
    sed -i '' -e "$_expr" "$@"
  else
    _expr=$1; shift
    sed -i -e "$_expr" "$@"
  fi
}

# Portable flock wrapper: uses system flock when present, else python3 fcntl.flock.
flock_run() {
  if [ "$_OKP_HAS_FLOCK" = 1 ]; then
    command flock "$@"
    return $?
  fi
  _nb=0
  if [ "$1" = "-n" ]; then _nb=1; shift; fi
  _lockf=$1; shift
  python3 -I -c '
import fcntl, os, subprocess, sys
nb = int(sys.argv[1])
path = sys.argv[2]
cmd = sys.argv[3:]
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
flags = fcntl.LOCK_EX | (fcntl.LOCK_NB if nb else 0)
try:
    fcntl.flock(fd, flags)
except BlockingIOError:
    sys.exit(1)
rc = subprocess.call(cmd)
sys.exit(rc)
' "$_nb" "$_lockf" "$@"
}

if [ "$_OKP_HAS_FLOCK" = 0 ]; then
  flock() { flock_run "$@"; }
fi

# Portable comma-separated integer sequence (BSD seq -s, adds a trailing comma).
seq_csv() {
  seq "$1" "$2" | paste -sd, -
}

# Portable UTC mtime setter: touch_utc 'YYYY-MM-DD[ HH:MM:SS]' FILE...
touch_utc() {
  _ts=$1; shift
  if [ "$_OKP_DARWIN" = 1 ]; then
    _fmt=$(python3 -I -c '
import datetime, sys
s = sys.argv[1]
fmt = "%Y-%m-%d %H:%M:%S" if " " in s else "%Y-%m-%d"
dt = datetime.datetime.strptime(s, fmt)
print(dt.strftime("%Y%m%d%H%M.%S"))
' "$_ts")
    TZ=UTC touch -t "$_fmt" "$@"
  else
    TZ=UTC touch -d "$_ts" "$@"
  fi
}

# Portable UTC formatting of a Unix epoch timestamp: date_epoch_fmt EPOCH '+%Y...'
date_epoch_fmt() {
  if [ "$_OKP_DARWIN" = 1 ]; then
    date -u -r "$1" "$2"
  else
    date -u -d "@$1" "$2"
  fi
}

# Portable ISO-8601 UTC timestamp to Unix epoch seconds.
iso_to_epoch() {
  if [ "$_OKP_DARWIN" = 1 ]; then
    python3 -I -c '
import datetime, sys
s = sys.argv[1].rstrip("Z")
dt = datetime.datetime.fromisoformat(s).replace(tzinfo=datetime.timezone.utc)
print(int(dt.timestamp()))
' "$1"
  else
    date -u -d "$1" +%s
  fi
}

# Portable monotonic/wall milliseconds since epoch.
now_ms() {
  if [ "$_OKP_DARWIN" = 1 ]; then
    python3 -I -c 'import time; print(int(time.time() * 1000))'
  else
    echo "$(($(date +%s%N) / 1000000))"
  fi
}

# On macOS, /usr/bin/sqlite3 inherits Apple libsqlite3's default SQLITE_FCNTL_PERSIST_WAL=1,
# leaving -wal/-shm files behind after the CLI exits. When a test uses the sqlite3 CLI to build
# a cleanly closed WAL database fixture, clear PERSIST_WAL and close it via libsqlite3 so SQLite
# checkpoints and removes its own sidecars, matching Linux sqlite3 CLI behavior.
sqlite3_clean_wal() {
  [ "$_OKP_DARWIN" = 1 ] || return 0
  python3 -I -c '
import ctypes, sys
lib = ctypes.CDLL("/usr/lib/libsqlite3.dylib")
SQLITE_OPEN_READWRITE = 2
SQLITE_FCNTL_PERSIST_WAL = 10
db = ctypes.c_void_p()
if lib.sqlite3_open_v2(sys.argv[1].encode(), ctypes.byref(db), SQLITE_OPEN_READWRITE, None) == 0:
    zero = ctypes.c_int(0)
    lib.sqlite3_file_control(db, None, SQLITE_FCNTL_PERSIST_WAL, ctypes.byref(zero))
    lib.sqlite3_exec(db, b"PRAGMA wal_checkpoint(TRUNCATE);", None, None, None)
    lib.sqlite3_close(db)
' "$1"
}

# Portable directory tree manifest:
#   tree_manifest DIR [mode]
#     mode=plain  : path type octal_mode size + file sha256s (go_first.sh)
#     mode=nolock : same, omitting size/hash of ./state/lock (go_migrate.sh, state.sh)
#     mode=mtime  : path type octal_mode size mtime_ns + file sha256s (state_import.sh)
tree_manifest() {
  python3 -I -c '
import hashlib, os, stat, sys
root = sys.argv[1]
mode = sys.argv[2] if len(sys.argv) > 2 else "plain"
if not os.path.exists(root):
    sys.exit(0)
meta = []
hashes = []
def ftype(m):
    if stat.S_ISDIR(m): return "d"
    if stat.S_ISREG(m): return "f"
    if stat.S_ISLNK(m): return "l"
    return "o"
for dirpath, dirnames, filenames in os.walk(root):
    dirnames.sort()
    filenames.sort()
    rel_dir = os.path.relpath(dirpath, root)
    entries = [""] if rel_dir == "." else []
    entries += sorted(dirnames + filenames)
    for name in entries:
        if name == "":
            full = dirpath
            rel = "."
        else:
            full = os.path.join(dirpath, name)
            rel = "./" + (name if rel_dir == "." else rel_dir + "/" + name)
        st = os.lstat(full)
        perm = f"{stat.S_IMODE(st.st_mode):o}"
        t = ftype(st.st_mode)
        if mode == "nolock" and rel == "./state/lock":
            meta.append(f"{rel} {t} {perm}")
        elif mode == "mtime":
            meta.append(f"{rel} {t} {perm} {st.st_size} {st.st_mtime_ns}")
        else:
            meta.append(f"{rel} {t} {perm} {st.st_size}")
        if t == "f" and not (mode == "nolock" and rel == "./state/lock"):
            h = hashlib.sha256()
            with open(full, "rb") as fh:
                while True:
                    b = fh.read(65536)
                    if not b: break
                    h.update(b)
            hashes.append(f"{h.hexdigest()}  {rel}")
meta.sort()
hashes.sort()
for line in meta: print(line)
for line in hashes: print(line)
' "$1" "${2:-plain}"
}

# Portable fd 0 target check (storage.sh)
fd0_target() {
  if [ "$_OKP_DARWIN" = 1 ]; then
    lsof -a -p "$1" -d 0 -Fn 2>/dev/null | sed -n 's/^n//p' | head -n 1
  else
    readlink "/proc/$1/fd/0"
  fi
}
