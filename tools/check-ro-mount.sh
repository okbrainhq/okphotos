#!/bin/sh
# check-ro-mount.sh PATH
#
# Exits 0 only when PATH is an existing directory on a filesystem that is mounted READ-ONLY.
# Used before anything reads the owner's sample drive (PLAN.md 10.1 rule 2): if the drive shows
# up read-write, stop and ask the owner. This script only reads the mount table; it never
# touches the directory itself beyond resolving its name.
#
# Exit status: 0 read-only, 1 not read-only (or cannot tell), 2 usage or missing path.
set -eu

if [ "$#" -ne 1 ] || [ -z "$1" ]; then
    echo "usage: check-ro-mount.sh PATH" >&2
    exit 2
fi
target=$1
if [ ! -d "$target" ]; then
    echo "check-ro-mount: $target is not a directory (is the drive attached and mounted?)" >&2
    exit 2
fi
real=$(cd "$target" && pwd -P)

mountpoint=""
options=""
case "$(uname -s)" in
Linux)
    if command -v findmnt >/dev/null 2>&1; then
        mountpoint=$(findmnt -n -o TARGET --target "$real" 2>/dev/null | head -n 1)
        options=$(findmnt -n -o OPTIONS --target "$real" 2>/dev/null | head -n 1)
    else
        # /proc/self/mountinfo: field 5 is the mount point (octal escapes), field 6 the per-mount
        # options. The longest mount point that is a prefix of the path wins.
        line=$(awk -v path="$real" '
            function unescape(s,    out, i, c) {
                out = ""
                for (i = 1; i <= length(s); i++) {
                    c = substr(s, i, 1)
                    if (c == "\\" && substr(s, i + 1, 3) ~ /^[0-7][0-7][0-7]$/) {
                        out = out sprintf("%c", (substr(s, i + 1, 1) * 64) + (substr(s, i + 2, 1) * 8) + substr(s, i + 3, 1))
                        i += 3
                    } else out = out c
                }
                return out
            }
            {
                mp = unescape($5)
                prefix = (mp == "/") ? "/" : mp "/"
                if ((path == mp || index(path "/", prefix) == 1) && length(mp) >= best) {
                    best = length(mp); found = mp "\t" $6
                }
            }
            END { print found }' /proc/self/mountinfo)
        mountpoint=$(printf '%s' "$line" | cut -f 1)
        options=$(printf '%s' "$line" | cut -f 2)
    fi
    ;;
Darwin)
    mountpoint=$(df -P "$real" | awk 'NR == 2 { for (i = 6; i <= NF; i++) printf "%s%s", (i > 6 ? " " : ""), $i }')
    # mount prints: /dev/disk4s1 on /Volumes/Name (exfat, local, nodev, nosuid, read-only)
    options=$(mount | awk -v mp="$mountpoint" 'index($0, " on " mp " (") { sub(/^.*\(/, ""); sub(/\)$/, ""); gsub(/, /, ","); print; exit }')
    options=$(printf '%s' "$options" | sed 's/read-only/ro/')
    ;;
*)
    echo "check-ro-mount: unsupported OS $(uname -s)" >&2
    exit 1
    ;;
esac

if [ -z "$mountpoint" ] || [ -z "$options" ]; then
    echo "check-ro-mount: cannot find the mount that holds $real; refusing" >&2
    exit 1
fi
case ",$options," in
*,ro,*)
    echo "check-ro-mount: $real is on $mountpoint, mounted read-only"
    exit 0
    ;;
esac
echo "check-ro-mount: REFUSED: $real is on $mountpoint, which is NOT mounted read-only (options: $options)." >&2
echo "check-ro-mount: do not remount it yourself; ask the owner (PLAN.md 10.1)." >&2
exit 1
