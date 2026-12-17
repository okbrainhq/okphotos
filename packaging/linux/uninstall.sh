#!/bin/sh
# uninstall.sh - remove what install.sh installed (WP-E4).
#
#   uninstall.sh [--prefix DIR] [--dry-run] [--no-systemd] [--purge]
#
#   --prefix DIR   the prefix given to install.sh (default: the one this copy was installed
#                  into, else ~/.local)
#   --dry-run      print what would be done, change nothing
#   --no-systemd   do not stop/disable okphotos.service or reload the user manager
#   --purge        ALSO delete the daemon's STATE (catalog, settings, inbox) and CACHE
#                  directories. Refused while a daemon holds STATE. Files still in the inbox
#                  (imported but not yet stored on the working root) would be lost: the
#                  command lists them first and asks unless --yes is given.
#   --yes          do not ask (with --purge)
#
# Removes exactly the files listed in PREFIX/share/okphotos/installed and then those of the
# listed directories that are empty. Without --purge it never touches STATE, CACHE or the
# library; with --purge it still never touches the library on the storage roots.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
prefix=""
dry=0
systemd=1
purge=0
yes=0
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) [ $# -ge 2 ] || { echo "uninstall.sh: --prefix needs a directory" >&2; exit 2; }; prefix=$2; shift 2 ;;
    --prefix=*) prefix=${1#--prefix=}; shift ;;
    --dry-run) dry=1; shift ;;
    --no-systemd) systemd=0; shift ;;
    --purge) purge=1; shift ;;
    --yes) yes=1; shift ;;
    -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
    *) echo "uninstall.sh: unknown argument $1 (see --help)" >&2; exit 2 ;;
  esac
done
if [ -z "$prefix" ]; then
  if [ -f "$here/installed" ]; then
    prefix=$(sed -n 's/^prefix //p' "$here/installed" | head -n 1)
  else
    prefix="$HOME/.local"
  fi
fi
prefix=${prefix%/}
manifest="$prefix/share/okphotos/installed"
if [ ! -f "$manifest" ]; then
  echo "uninstall.sh: no OKPhotos install manifest at $manifest (wrong --prefix?)" >&2
  exit 1
fi
if [ "$(sed -n 's/^prefix //p' "$manifest" | head -n 1)" != "$prefix" ]; then
  echo "uninstall.sh: $manifest belongs to another prefix" >&2
  exit 1
fi

run() {
  if [ "$dry" = 1 ]; then echo "would: $*"; else "$@"; fi
}

# The service first, so the binaries are not removed under a running daemon (graceful stop).
if [ "$systemd" = 1 ] && [ "$prefix" = "$HOME/.local" ] && command -v systemctl >/dev/null 2>&1 &&
   systemctl --user cat okphotos.service >/dev/null 2>&1; then
  run systemctl --user disable --now okphotos.service || echo "uninstall.sh: could not stop okphotos.service" >&2
fi

state_dirs() {
  # The same rules as the unit and the daemon: okphotos.env, else the XDG defaults.
  st=""; ca=""
  envfile="${XDG_CONFIG_HOME:-$HOME/.config}/okphotos/okphotos.env"
  if [ -r "$envfile" ]; then
    st=$(sed -n 's/^OKPHOTOS_STATE=//p' "$envfile" | tail -n 1 | tr -d '"')
    ca=$(sed -n 's/^OKPHOTOS_CACHE=//p' "$envfile" | tail -n 1 | tr -d '"')
  fi
  [ -n "$st" ] || st="${XDG_DATA_HOME:-$HOME/.local/share}/okphotos"
  [ -n "$ca" ] || ca="${XDG_CACHE_HOME:-$HOME/.cache}/okphotos"
}

if [ "$purge" = 1 ]; then
  state_dirs
  if [ -f "$st/lock" ] && command -v flock >/dev/null 2>&1 && ! flock -n "$st/lock" true; then
    echo "uninstall.sh: an okphotos-native daemon is running on $st; stop it first (nothing was removed)" >&2
    exit 1
  fi
  inbox="$st/inbox"
  if [ -d "$inbox" ] && [ -n "$(find "$inbox" -type f 2>/dev/null | head -n 1)" ]; then
    echo "uninstall.sh: $inbox still holds imported files that are not on the working root yet:"
    find "$inbox" -type f | head -n 20
    if [ "$yes" != 1 ]; then
      printf 'Delete them with STATE? Type "delete" to go on: '
      read -r answer || answer=""
      [ "$answer" = delete ] || { echo "uninstall.sh: nothing was removed" >&2; exit 1; }
    fi
  fi
fi

# Files, then the directories install.sh created, deepest first, only when empty. The manifest
# is read once: it is one of the files removed.
list=$(cat "$manifest")
printf '%s\n' "$list" | grep '^file ' | sed 's/^file //' | while IFS= read -r f; do
  case "$f" in "$prefix"/*) ;; *) echo "uninstall.sh: skipping $f (outside $prefix)" >&2; continue ;; esac
  if [ -e "$f" ] || [ -L "$f" ]; then run rm -f "$f"; fi
done
if [ "$dry" = 1 ]; then
  printf '%s\n' "$list" | grep '^dir ' | sed 's/^dir //' | awk '{ print length($0) "\t" $0 }' | sort -rn | cut -f2- |
    while IFS= read -r d; do echo "would: rmdir $d (if empty)"; done
else
  printf '%s\n' "$list" | grep '^dir ' | sed 's/^dir //' | awk '{ print length($0) "\t" $0 }' | sort -rn | cut -f2- |
    while IFS= read -r d; do
      case "$d" in "$prefix"/*) ;; *) continue ;; esac
      [ -d "$d" ] && rmdir "$d" 2>/dev/null || true
    done
fi

if [ "$systemd" = 1 ] && [ "$prefix" = "$HOME/.local" ] && command -v systemctl >/dev/null 2>&1; then
  run systemctl --user daemon-reload || true
fi

if [ "$purge" = 1 ]; then
  for d in "$st" "$ca"; do
    if [ -d "$d" ]; then run rm -rf "$d"; fi
  done
  echo "Purged STATE $st and CACHE $ca. The library on the storage roots was not touched."
else
  state_dirs
  echo "Kept STATE $st and CACHE $ca (uninstall.sh --purge removes them; the library on the storage roots is never touched)."
fi
if [ "$dry" = 1 ]; then
  echo "dry run: nothing was changed"
  exit 0
fi
echo "Uninstalled OKPhotos from $prefix"
