package backup

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strings"
	"time"

	"okphotos/internal/fsx"
)

// Layout on the backup root (STORAGE.md 3 and 10).
const (
	// CatalogDir holds the snapshots and the manifest.
	CatalogDir = "catalog"
	// ManifestName is the manifest's file name in CatalogDir; ManifestRel its rel: the commit
	// of a backup.
	ManifestName = "latest.json"
	ManifestRel  = CatalogDir + "/" + ManifestName
	// ManifestFormat and ManifestVersion are the manifest's format and version members.
	ManifestFormat  = "okphotos-backup"
	ManifestVersion = 1
	// StampLayout is the snapshot stamp: the UTC time of the snapshot, YYYYMMDDTHHMMSSZ.
	StampLayout = "20060102T150405Z"

	snapshotPrefix  = "okphotos-"
	snapshotSuffix  = ".db.gz"
	maxManifestSize = 64 << 10
)

// SnapshotName returns the file name of a snapshot taken at t: okphotos-<stamp>.db.gz.
func SnapshotName(t time.Time) string {
	return snapshotPrefix + t.UTC().Format(StampLayout) + snapshotSuffix
}

// ParseSnapshotName returns the time of a snapshot file name. Only names that SnapshotName
// produces are accepted (no directory part, exact stamp).
func ParseSnapshotName(name string) (time.Time, bool) {
	if !strings.HasPrefix(name, snapshotPrefix) || !strings.HasSuffix(name, snapshotSuffix) {
		return time.Time{}, false
	}
	stamp := name[len(snapshotPrefix) : len(name)-len(snapshotSuffix)]
	t, err := time.Parse(StampLayout, stamp)
	if err != nil || t.Format(StampLayout) != stamp {
		return time.Time{}, false
	}
	return t, true
}

// snapshotRel is the rel of a snapshot on the backup root.
func snapshotRel(name string) string { return CatalogDir + "/" + name }

// Manifest is catalog/latest.json (STORAGE.md 10). SHA256 and Size are those of the .db.gz
// file as stored; Snapshot is a file name in the same directory.
type Manifest struct {
	Format        string    `json:"format"`
	Version       int       `json:"version"`
	LibraryID     string    `json:"library_id"`
	Snapshot      string    `json:"snapshot"`
	SHA256        string    `json:"sha256"`
	Size          int64     `json:"size"`
	SchemaVersion int       `json:"schema_version"`
	AssetCount    int64     `json:"asset_count"`
	CreatedAt     time.Time `json:"created_at"`
}

// errBadManifest: latest.json exists but is not a manifest this program can use.
var errBadManifest = errors.New("backup: catalog/latest.json is not a valid manifest")

func (m *Manifest) check() error {
	switch {
	case m.Format != ManifestFormat:
		return fmt.Errorf("%w: format %q", errBadManifest, m.Format)
	case m.Version != ManifestVersion:
		return fmt.Errorf("%w: version %d", errBadManifest, m.Version)
	case !fsx.ValidLibraryID(m.LibraryID):
		return fmt.Errorf("%w: library_id %q", errBadManifest, m.LibraryID)
	case m.Size <= 0:
		return fmt.Errorf("%w: size %d", errBadManifest, m.Size)
	case m.SchemaVersion <= 0 || m.AssetCount < 0:
		return fmt.Errorf("%w: schema_version %d, asset_count %d", errBadManifest, m.SchemaVersion, m.AssetCount)
	}
	if _, ok := ParseSnapshotName(m.Snapshot); !ok {
		return fmt.Errorf("%w: snapshot %q", errBadManifest, m.Snapshot)
	}
	if _, err := parseSHA(m.SHA256); err != nil {
		return fmt.Errorf("%w: sha256: %v", errBadManifest, err)
	}
	return nil
}

func (m *Manifest) encode() []byte {
	b, _ := json.MarshalIndent(m, "", "  ")
	return append(b, '\n')
}

func parseSHA(s string) ([32]byte, error) {
	var out [32]byte
	if len(s) != 64 || strings.ToLower(s) != s {
		return out, errors.New("not 64 lowercase hex characters")
	}
	if _, err := hex.Decode(out[:], []byte(s)); err != nil {
		return out, err
	}
	return out, nil
}

// limitedBuffer fails a write that would exceed max bytes.
type limitedBuffer struct {
	bytes.Buffer
	max int
}

var errTooLarge = errors.New("backup: file too large for a manifest")

func (b *limitedBuffer) Write(p []byte) (int, error) {
	if b.Len()+len(p) > b.max {
		return 0, errTooLarge
	}
	return b.Buffer.Write(p)
}

// readManifest fetches and parses the manifest. It returns (nil, nil, nil) when there is no
// manifest, (nil, raw, error wrapping errBadManifest) when it does not parse or check, and the
// fsx error when the root could not be read.
func readManifest(vol fsx.Root) (*Manifest, []byte, error) {
	buf := &limitedBuffer{max: maxManifestSize}
	_, _, err := vol.Fetch(ManifestRel, buf)
	switch {
	case errors.Is(err, fsx.ErrNotExist):
		return nil, nil, nil
	case errors.Is(err, errTooLarge):
		return nil, nil, fmt.Errorf("%w: larger than %d bytes", errBadManifest, maxManifestSize)
	case err != nil:
		return nil, nil, err
	}
	raw := buf.Bytes()
	var m Manifest
	dec := json.NewDecoder(bytes.NewReader(raw))
	if err := dec.Decode(&m); err != nil {
		return nil, raw, fmt.Errorf("%w: %v", errBadManifest, err)
	}
	if err := m.check(); err != nil {
		return nil, raw, err
	}
	return &m, raw, nil
}

// hashBytes returns the SHA-256 of b.
func hashBytes(b []byte) [32]byte { return sha256.Sum256(b) }

// discard is an io.Writer that drops everything (a Fetch that only hashes).
var discard io.Writer = io.Discard
