#!/bin/sh
# Run the go tool on the okphotos/tools/corpus/... packages from the repo root.
#
# When the root go.mod (module okphotos) exists this is plain `go "$@"`.
# Before it exists (WP-S0 ran beside WP-00) the packages are built in GOPATH
# mode through a throwaway GOPATH whose src/okphotos links to the repo root, so
# the import paths are the same either way. Standard library only.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
GO=${GO:-go}
if ! command -v "$GO" >/dev/null 2>&1 && [ -x "$HOME/.local/go/bin/go" ]; then
	GO=$HOME/.local/go/bin/go
fi
if [ -f "$root/go.mod" ]; then
	exec "$GO" "$@"
fi
gp=$(mktemp -d "${TMPDIR:-/tmp}/okcorpus-gopath.XXXXXX")
trap 'rm -rf "$gp"' EXIT INT TERM
mkdir -p "$gp/src"
ln -s "$root" "$gp/src/okphotos"
# GOPATH mode does not follow the symlink for "..." patterns: expand
# okphotos/tools/corpus/... to the package list here.
pkgs=$(find tools/corpus -name '*.go' ! -path '*/.build/*' -exec dirname {} \; | sort -u | sed 's|^|okphotos/|')
n=$#
for a in "$@"; do
	if [ "$a" = "okphotos/tools/corpus/..." ]; then
		for p in $pkgs; do set -- "$@" "$p"; done
	else
		set -- "$@" "$a"
	fi
done
shift "$n"
cd "$gp/src/okphotos"
GO111MODULE=off GOPATH="$gp" GOFLAGS= "$GO" "$@"
