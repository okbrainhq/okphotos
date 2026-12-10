#!/bin/sh
# packaging/version.sh - print the OKPhotos version for this checkout, from git (WP-E4).
#
#   v1.2.3 tag on HEAD         -> 1.2.3
#   3 commits after v1.2.3     -> 1.2.3-3-gabcdef123456
#   no v* tag yet              -> 0.1.0-dev-gabcdef123456
#   uncommitted changes        -> ...-dirty
#   not a git checkout         -> 0.1.0-dev (the default compiled into internal/server)
#
# Stamped into okphotosd (-X okphotos/internal/server.Version) by the root Makefile, shown by
# `okphotosd --version` and GET /api/status "version", and used in the tarball and bundle names.
set -u
cd "$(dirname "$0")/.." || exit 1
base=0.1.0-dev
if ! git rev-parse --git-dir >/dev/null 2>&1; then
  echo "$base"
  exit 0
fi
if v=$(git describe --tags --match 'v[0-9]*' --abbrev=12 --dirty 2>/dev/null); then
  echo "${v#v}"
  exit 0
fi
v="$base-g$(git rev-parse --short=12 HEAD)"
if [ -n "$(git status --porcelain --untracked-files=no 2>/dev/null)" ]; then
  v="$v-dirty"
fi
echo "$v"
