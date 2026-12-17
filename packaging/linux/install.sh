#!/bin/sh
# install.sh - install OKPhotos for the current user, from an unpacked release tarball (WP-E4).
#
#   ./install.sh [--prefix DIR] [--dry-run] [--no-systemd]
#
#   --prefix DIR   where to install (default ~/.local). Files go to DIR/bin, DIR/share/...;
#                  systemd and the desktop find them only with the default prefix.
#   --dry-run      print what would be done, change nothing
#   --no-systemd   do not run `systemctl --user daemon-reload` (it is skipped anyway with a
#                  prefix other than ~/.local)
#
# No root, nothing outside DIR (and with the default prefix one `daemon-reload`). Never touches
# the library, STATE or CACHE. Idempotent: running it again replaces the same files. Every file
# and every directory it creates is listed in DIR/share/okphotos/installed, which uninstall.sh
# reads, so uninstall removes exactly what install added. Nothing is enabled or started:
# see README for `systemctl --user enable --now okphotos.service`.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
prefix="$HOME/.local"
dry=0
systemd=1
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) [ $# -ge 2 ] || { echo "install.sh: --prefix needs a directory" >&2; exit 2; }; prefix=$2; shift 2 ;;
    --prefix=*) prefix=${1#--prefix=}; shift ;;
    --dry-run) dry=1; shift ;;
    --no-systemd) systemd=0; shift ;;
    -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
    *) echo "install.sh: unknown argument $1 (see --help)" >&2; exit 2 ;;
  esac
done
case "$prefix" in
  /*) ;;
  *) echo "install.sh: --prefix must be an absolute path (got '$prefix')" >&2; exit 2 ;;
esac
case "$prefix" in *[!A-Za-z0-9_./+@:-]*)
  echo "install.sh: --prefix may contain only letters, digits and _ . / + @ : - (got '$prefix')" >&2; exit 2 ;;
esac
prefix=${prefix%/}
[ "$(uname -s)" = Linux ] || { echo "install.sh: this package is for Linux" >&2; exit 2; }
for f in bin/okphotos-native bin/okphotoctl bin/okphotos-open share/systemd/user/okphotos.service \
         share/applications/okphotos.desktop share/icons/hicolor/scalable/apps/okphotos.svg \
         LICENSE.md README; do
  [ -f "$here/$f" ] || { echo "install.sh: $here/$f is missing: run it from the unpacked tarball" >&2; exit 1; }
done

bindir="$prefix/bin"
docdir="$prefix/share/doc/okphotos"
datadir="$prefix/share/okphotos"
manifest="$datadir/installed"

run() {
  if [ "$dry" = 1 ]; then echo "would: $*"; else "$@"; fi
}

# Directories that do not exist yet are recorded (deepest last) so uninstall can remove them
# again when they are empty.
newdirs=""
mkdirs() {
  d=$1
  missing=""
  while [ ! -d "$d" ]; do
    missing="$d
$missing"
    d=$(dirname "$d")
  done
  for m in $missing; do
    case "$newdirs
" in *"
dir $m
"*) continue ;; esac
    run mkdir -m 755 "$m"
    newdirs="$newdirs
dir $m"
  done
}

files=""
put() { # put MODE SOURCE DEST [substitute]
  mkdirs "$(dirname "$3")"
  if [ "${4:-}" = substitute ]; then
    if [ "$dry" = 1 ]; then
      echo "would: write $3 from $2 (@BINDIR@=$bindir)"
    else
      tmp="$3.okphotos-install.$$"
      sed -e "s#@BINDIR@#$bindir#g" -e "s#@DOCDIR@#$docdir#g" "$2" > "$tmp"
      chmod "$1" "$tmp"
      mv -f "$tmp" "$3"
    fi
  else
    if [ "$dry" = 1 ]; then
      echo "would: install -m $1 $2 $3"
    else
      # Through a temporary name and rename: replacing a running okphotos-native is safe.
      tmp="$3.okphotos-install.$$"
      cp "$2" "$tmp" && chmod "$1" "$tmp" && mv -f "$tmp" "$3"
    fi
  fi
  files="$files
file $3"
}

# A previous install's directory records survive a reinstall (the directories exist now).
olddirs=""
if [ -f "$manifest" ]; then
  olddirs=$(grep '^dir ' "$manifest" || true)
fi

put 755 "$here/bin/okphotos-native" "$bindir/okphotos-native"
put 755 "$here/bin/okphotoctl"  "$bindir/okphotoctl"
put 755 "$here/bin/okphotos-open" "$bindir/okphotos-open"
put 644 "$here/share/systemd/user/okphotos.service" "$prefix/share/systemd/user/okphotos.service" substitute
put 644 "$here/share/applications/okphotos.desktop" "$prefix/share/applications/okphotos.desktop" substitute
put 644 "$here/share/icons/hicolor/scalable/apps/okphotos.svg" "$prefix/share/icons/hicolor/scalable/apps/okphotos.svg"
put 644 "$here/README"     "$docdir/README"
put 644 "$here/LICENSE.md" "$docdir/LICENSE.md"
put 755 "$here/uninstall.sh" "$datadir/uninstall.sh"
mkdirs "$datadir"

if [ "$dry" = 1 ]; then
  echo "would: write $manifest"
else
  {
    echo "# OKPhotos install manifest: uninstall.sh removes these (files, then empty directories)."
    echo "prefix $prefix"
    printf '%s\n' "$files" | sed '/^$/d'
    echo "file $manifest"
    printf '%s\n%s\n' "$olddirs" "$newdirs" | sed '/^$/d' | awk '!seen[$0]++'
  } > "$manifest.tmp.$$"
  chmod 644 "$manifest.tmp.$$"
  mv -f "$manifest.tmp.$$" "$manifest"
fi

if [ "$systemd" = 1 ] && [ "$prefix" = "$HOME/.local" ] && command -v systemctl >/dev/null 2>&1; then
  run systemctl --user daemon-reload || echo "install.sh: systemctl --user daemon-reload failed (no user session?); run it later" >&2
fi

if [ "$dry" = 1 ]; then
  echo "dry run: nothing was changed"
  exit 0
fi
echo "Installed OKPhotos $("$bindir/okphotos-native" --version 2>/dev/null | sed -n '1s/^okphotos-native //p') into $prefix"
case ":$PATH:" in *":$bindir:"*) ;; *) echo "  note: $bindir is not on PATH" ;; esac
if [ "$prefix" = "$HOME/.local" ]; then
  echo "  start now and at every login:  systemctl --user enable --now okphotos.service"
  echo "  or open it from the applications menu (OKPhotos), which starts it when needed"
else
  echo "  prefix is not ~/.local: systemd and the desktop will not find the unit and the entry;"
  echo "  run $bindir/okphotos-open, or $bindir/okphotos-native directly"
fi
echo "  uninstall:  $datadir/uninstall.sh"
