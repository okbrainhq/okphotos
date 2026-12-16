#!/bin/sh
# Seed a fresh, disposable OKPhotos pilot root (pilot/README.md, "Fixture").
#
#   sh pilot/fixture/seed.sh OKPHOTOCTL MIGRATIONS_DIR ROOT [COUNT]
#
# ROOT must not exist. It is built under ROOT.partial.<pid> and renamed into place at the end,
# so a ROOT that exists is always complete. COUNT (default and minimum 12) is the number of
# assets: the 12 fixed cases below, then generated JPEG assets for larger grids.
#
#   ROOT/OKCORE-PILOT-ROOT            marker; okphotos-grid refuses a root without it
#   ROOT/state/catalog/okphotos.db    the production schema (every migration, applied the way
#                                     internal/catalog.Migrate does, with the same sha256 rows)
#   ROOT/state/inbox/i_00001/<sha>.*  originals of the assets still in the inbox
#   ROOT/cache/thumbs/ab/cd/<sha>-<rev>.jpg   thumbnails (STORAGE.md 4)
#   ROOT/fixture.tsv                  what the tests expect per asset (not read by the server)
#
# Every image is rendered by the C core (okphotoctl export of its synthetic chart). Nothing here
# reads photos, sample drives or a user's state. The output is deterministic for one okphotoctl.
# A thumbnail URL and ETag (/img/thumb/<sha>/<rev>) are immutable, so every asset identity binds
# the SHA-256 of its thumbnail: a JPEG or TIFF original carries it (a JPEG COM segment, a TIFF
# trailer; the sha stays the SHA-256 of the original's bytes) and a placeholder RAW's identity
# string includes it. An okphotoctl that renders any thumbnail differently changes its sha.
# Files are made read-only (directories stay writable, so `rm -rf` and `make clean` work).
# Needs: okphotoctl, sqlite3 (CLI), sha256sum, POSIX sh tools. No network.
set -eu

die() { echo "seed: $*" >&2; exit 1; }
[ $# -ge 3 ] && [ $# -le 4 ] || die "usage: seed.sh OKPHOTOCTL MIGRATIONS_DIR ROOT [COUNT]"
CTL=$1 MIG=$2 ROOT=${3%/} COUNT=${4:-12}
case $COUNT in ''|*[!0-9]*) die "COUNT must be a number";; esac
[ "$COUNT" -ge 12 ] && [ "$COUNT" -le 100000 ] || die "COUNT must be 12..100000"
[ -x "$CTL" ] || die "$CTL is not executable (build it with: make core)"
command -v sqlite3 >/dev/null || die "sqlite3 (CLI) not found"
command -v sha256sum >/dev/null || die "sha256sum not found"
[ -n "$ROOT" ] || die "empty ROOT"
{ [ -e "$ROOT" ] || [ -L "$ROOT" ]; } && die "$ROOT already exists (a pilot root is always fresh)"

W="$ROOT.partial.$$"
trap 'rm -rf "$W"' EXIT
trap 'exit 130' INT TERM HUP
mkdir -p "$W/state/catalog" "$W/state/inbox/i_00001" "$W/cache/thumbs" "$W/scratch"
for k in previews embedded originals proxies tmp; do mkdir "$W/cache/$k"; done
DB="$W/state/catalog/okphotos.db"
SQL="$W/scratch/seed.sql"
NOW=2026-12-01T09:00:00Z          # catalog.FormatTime form; fixed, so seeding is reproducible
LIBRARY_ID=0c0de00000000000000000000000f17e

sha_of() { sha256sum "$1" | cut -c1-64; }
sq() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/''/g")"; }   # SQL string literal
nul() { if [ -n "$1" ]; then sq "$1"; else printf NULL; fi; }

# render SPEC PARAMS OUT [QUALITY] [MAX]: one image of the synthetic chart through the core.
render() {
  spec=$1 params=$2 out=$3 q=${4:-90} max=${5:-}
  set -- export "synthetic:$spec" --out "$out" --quality "$q" --metadata none --no-icc --params "$params"
  [ -n "$max" ] && set -- "$@" --max-width "$max" --max-height "$max"
  "$CTL" "$@" >/dev/null || die "okphotoctl export $spec failed"
}

# Thumbnails: the production edge (384 px) and quality (85; ingest/thumb.go). The chart is much
# flatter than a photograph, so the "detail" case uses quality 97 to get a thumbnail over 16 KiB
# (real 384 px q85 photo thumbnails are commonly 20-40 KiB).
# thumb SPEC PARAMS [QUALITY]: renders $W/scratch/thumb.jpg and sets TSHA to its SHA-256.
thumb() {
  render "$1" "$2" "$W/scratch/thumb.jpg" "${3:-85}" 384
  TSHA=$(sha_of "$W/scratch/thumb.jpg")
}
# place SHA REV: moves that thumbnail into the cache as <sha>-<rev>.jpg.
place() {
  d="$W/cache/thumbs/$(printf %s "$1" | cut -c1-2)/$(printf %s "$1" | cut -c3-4)"
  mkdir -p "$d"
  mv "$W/scratch/thumb.jpg" "$d/$1-$2.jpg"
}
# bind_thumb FILE: records TSHA in a JPEG original as a COM segment right after SOI (2 + 94 bytes).
bind_thumb() {
  { head -c 2 "$1" && printf '\377\376\000\140okcore-pilot thumbnail sha256 %s' "$TSHA" && tail -c +3 "$1"; } \
    > "$1.bound" || die "binding $1 failed"
  mv "$1.bound" "$1"
}

# ---- schema: exactly what catalog.Migrate does --------------------------------------------
{
  echo "PRAGMA foreign_keys = OFF; PRAGMA legacy_alter_table = ON;"
  echo "BEGIN IMMEDIATE;"
  echo "CREATE TABLE IF NOT EXISTS schema_migrations (
			version    INTEGER PRIMARY KEY,
			name       TEXT NOT NULL,
			sha256     TEXT NOT NULL,
			applied_at TEXT NOT NULL
		);"
  n=0
  for f in "$MIG"/[0-9][0-9][0-9][0-9]_*.sql; do
    [ -f "$f" ] || die "no migrations in $MIG"
    n=$((n + 1)) base=${f##*/}
    [ "$(printf %s "$base" | cut -c1-4 | sed 's/^0*//')" = "$n" ] || die "migration $base out of sequence"
    echo ".read $(sq "$f")"
    echo "INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES($n, $(sq "$base"), '$(sha_of "$f")', '$NOW');"
    echo "PRAGMA user_version = $n;"
  done
  echo "INSERT INTO settings(key, value) VALUES('library_id', '$LIBRARY_ID');"
  echo "INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at) VALUES
    (1, NULL, '2026', '2026', '2026', '2026', '$NOW'),
    (2, 1, '2026-11 Pilot', '2026-11 pilot', '2026/2026-11 Pilot', '2026/2026-11 pilot', '$NOW');"
} > "$SQL"

TSV="$W/fixture.tsv"
printf 'id\tsha\trev\tkind\tlisted\tstatus\tthumb\n' > "$TSV"
ID=0

# asset KIND NAME SHA SIZE W H CAPTURED DEVREASON RATING FLAG LABEL REV EDIT TIER TRASHED STATUS THUMBREV
#   TIER: inbox (original in STATE/inbox) or working (stored on a root that is not configured)
#   STATUS/THUMBREV: what GET /img/thumb/<sha>/<rev> answers and which cache file it serves
asset() {
  ID=$((ID + 1))
  kind=$1 name=$2 sha=$3 size=$4 w=$5 h=$6 cap=$7 reason=$8 rating=$9; shift 9
  flag=$1 label=$2 rev=$3 edit=$4 tier=$5 trashed=$6 status=$7 trev=$8
  fold=$(printf %s "$name" | tr 'A-Z' 'a-z')
  path="2026/2026-11 Pilot/$name"
  want=working; [ "$flag" = pick ] && want=picked
  if [ "$tier" = inbox ]; then t='' sp='' local=inbox; else t=$tier sp=$path local=none; fi
  edited_at=''; [ -n "$edit" ] && edited_at=$NOW
  cat >> "$SQL" <<EOF
INSERT INTO assets(id, sha256, size, kind, folder_id, name, name_fold, captured_at, imported_at,
  make, model, lens, iso, shutter, aperture, focal, width, height, orientation, develop_reason,
  rating, flag, label, source_path, import_id, edit_rev, edit_json, edit_updated_at, meta_rev,
  tier, stored_path, sidecar_rev_stored, local_state, want_tier, want_path, trashed_at)
VALUES($ID, X'$sha', $size, '$kind', 2, $(sq "$name"), $(sq "$fold"), '$cap', '$NOW',
  'OKPHOTOS', 'Synthetic Chart', 'Pilot 35mm', 200, 0.004, 2.8, 35, $w, $h, 1, $(nul "$reason"),
  $rating, '$flag', '$label', '', 'i_00001', $rev, $(nul "$edit"), $(nul "$edited_at"), $rev,
  '$t', $(sq "$sp"), $rev, '$local', '$want', $(sq "$path"), $(nul "$trashed"));
EOF
  listed=1; [ -n "$trashed" ] && listed=0
  tf=-; [ -n "$trev" ] && tf="thumbs/$(printf %s "$sha" | cut -c1-2)/$(printf %s "$sha" | cut -c3-4)/$sha-$trev.jpg"
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$ID" "$sha" "$rev" "$kind" "$listed" "$status" "$tf" >> "$TSV"
}

# jpeg NAME SPEC PARAMS CAPTURED RATING FLAG LABEL [THUMBQ] [TRASHED] [NOTHUMB]: a JPEG original
# in the inbox and its rev-0 thumbnail.
jpeg() {
  name=$1 spec=$2 params=$3 cap=$4 rating=$5 flag=$6 label=$7 tq=${8:-85} trashed=${9:-} nothumb=${10:-}
  o="$W/scratch/original.jpg"
  render "$spec" "$params" "$o" 90
  if [ -z "$nothumb" ]; then thumb "$spec" "$params" "$tq"; bind_thumb "$o"; fi
  sha=$(sha_of "$o")
  [ -e "$W/state/inbox/i_00001/$sha.jpg" ] && die "duplicate original for $name"
  mv "$o" "$W/state/inbox/i_00001/$sha.jpg"
  size=$(wc -c < "$W/state/inbox/i_00001/$sha.jpg" | tr -d ' ')
  w=${spec%x*} h=${spec#*x}
  if [ -n "$nothumb" ]; then st=503 trv=''; else place "$sha" 0; st=200 trv=0; fi
  asset jpeg "$name" "$sha" "$size" "$w" "$h" "$cap" jpeg "$rating" "$flag" "$label" 0 '' inbox "$trashed" "$st" "$trv"
}

# raw NAME REV PARAMS CACHEDREV: a RAW stored on the working root (not configured here, so the
# original is unreachable, as with an offline disk). The catalog identity is the SHA-256 of a
# placeholder string naming the asset and its thumbnail's SHA-256; only that thumbnail exists,
# rendered with the stored edit.
raw() {
  name=$1 rev=$2 params=$3 crev=$4
  edit=$("$CTL" params check "$params") || die "params check failed"
  thumb 6000x4000 "$params"
  sha=$(printf 'okcore-pilot placeholder RAW %s thumbnail %s\n' "$name" "$TSHA" | sha256sum | cut -c1-64)
  place "$sha" "$crev"
  if [ "$crev" = "$rev" ]; then st=200; else st=503; fi   # an older rev only: stale, see README
  trv=$crev; [ "$st" = 503 ] && trv=''
  asset raw "$name" "$sha" 48123904 6000 4000 2026-11-03T16:40:00 '' 4 none blue "$rev" "$edit" working '' "$st" "$trv"
}

jpeg DSCF0001.JPG 1800x1200 '{"v":1}' 2026-11-02T08:15:00 3 none none
jpeg DSCF0002.JPG 1200x1800 '{"v":1,"exposure":0.3,"vibrance":30}' 2026-11-02T08:16:30 4 pick green
jpeg DSCF0003.JPG 1600x1600 '{"v":1,"wb":{"mode":"custom","temp":3400,"tint":8}}' 2026-11-02T09:02:11 0 none yellow
jpeg DSCF0004.JPG 2400x1000 '{"v":1,"wb":{"mode":"custom","temp":9000,"tint":-10},"contrast":30}' '' 2 none none
jpeg DSCF0005.JPG 1800x1200 '{"v":1,"texture":100,"clarity":100,"saturation":30}' 2026-11-02T10:30:00 5 pick purple 97
raw L1000006.DNG 2 '{"v":1,"rotate":90,"exposure":0.4,"look":"neutral","wb":{"mode":"custom","temp":4300,"tint":5}}' 2
raw L1000007.DNG 3 '{"v":1,"exposure":-0.7,"saturation":-60}' 2
jpeg DSCF0008.JPG 1800x1200 '{"v":1,"exposure":-0.4}' 2026-11-04T07:00:00 0 none none 85 '' nothumb

# A video: no rendition by kind (404 no_preview). Its "original" is a small placeholder file.
p="$W/scratch/video.mov"
printf 'okcore-pilot placeholder video, not a real movie\n' > "$p"
vsha=$(sha_of "$p"); mv "$p" "$W/state/inbox/i_00001/$vsha.mov"
asset video MVI_0009.MOV "$vsha" "$(wc -c < "$W/state/inbox/i_00001/$vsha.mov" | tr -d ' ')" 1920 1080 \
  2026-11-04T07:05:00 video 0 none none 0 '' inbox '' 404 ''

# A TIFF scan (kind other, develop reason tiff): it has thumbnails (API.md 5).
o="$W/scratch/scan.tif"
"$CTL" export synthetic:600x400 --format tiff8 --out "$o" --metadata none --params '{"v":1,"look":"neutral"}' >/dev/null ||
  die "okphotoctl export tiff failed"
thumb 600x400 '{"v":1,"look":"neutral"}'
printf '\nokcore-pilot thumbnail sha256 %s\n' "$TSHA" >> "$o"   # after the last IFD and strip
tsha=$(sha_of "$o"); mv "$o" "$W/state/inbox/i_00001/$tsha.tif"
place "$tsha" 0
asset other SCAN0010.TIF "$tsha" "$(wc -c < "$W/state/inbox/i_00001/$tsha.tif" | tr -d ' ')" 600 400 \
  2026-11-05T12:00:00 tiff 1 none none 0 '' inbox '' 200 0

jpeg DSCF0011.JPG 1800x1200 '{"v":1,"exposure":0.8}' 2026-11-05T13:00:00 0 none none 85 "$NOW"
jpeg DSCF0012.JPG 1800x1200 '{"v":1,"exposure":-1,"contrast":-40}' 2026-11-05T13:01:00 0 reject red

# Generated assets for larger grids: every size is unique, so every original (and sha) is.
i=13
while [ "$i" -le "$COUNT" ]; do
  case $((i % 4)) in
    0) spec="$((900 + i))x$((600 + i))" ;;
    1) spec="$((600 + i))x$((900 + i))" ;;
    2) spec="$((800 + i))x$((800 + i))" ;;
    *) spec="$((1200 + i))x$((500 + i))" ;;
  esac
  ev=$(( (i * 37) % 300 - 150 )) temp=$(( 2800 + (i * 389) % 7000 )) sat=$(( (i * 53) % 120 - 60 ))
  evs=$(printf '%d.%02d' $((ev / 100)) $(( (ev < 0 ? -ev : ev) % 100 )))
  [ "$ev" -lt 0 ] && [ "$ev" -gt -100 ] && evs="-$evs"
  params="{\"v\":1,\"exposure\":$evs,\"saturation\":$sat,\"wb\":{\"mode\":\"custom\",\"temp\":$temp,\"tint\":0}}"
  day=$(( 6 + (i / 200) % 20 ))
  cap=$(printf '2026-11-%02dT%02d:%02d:%02d' "$day" $(( (i / 60) % 24 )) $(( i % 60 )) $(( (i * 7) % 60 )))
  jpeg "$(printf 'IMG_%05d.JPG' "$i")" "$spec" "$params" "$cap" $((i % 6)) none none
  i=$((i + 1))
done

{ echo "COMMIT;"; echo "PRAGMA legacy_alter_table = OFF; PRAGMA foreign_keys = ON;"; } >> "$SQL"
sqlite3 -bail -batch "$DB" < "$SQL" >/dev/null || die "sqlite3 failed"
[ -z "$(sqlite3 -batch "$DB" 'PRAGMA foreign_key_check;')" ] || die "foreign key check failed"
[ "$(sqlite3 -batch "$DB" 'PRAGMA integrity_check;')" = ok ] || die "integrity check failed"
[ "$(sqlite3 -batch "$DB" 'PRAGMA journal_mode;')" = delete ] || die "unexpected journal mode"

rm -rf "$W/scratch"
printf 'okphotos-okcore-pilot-root v1\nA disposable fixture made by pilot/fixture/seed.sh. Not a library.\n' \
  > "$W/OKCORE-PILOT-ROOT"
find "$W" -type f -exec chmod a-w {} +
{ [ -e "$ROOT" ] || [ -L "$ROOT" ]; } && die "$ROOT appeared while seeding; not overwritten"
mv "$W" "$ROOT"
trap - EXIT
echo "seed: $ROOT ($COUNT assets)"
