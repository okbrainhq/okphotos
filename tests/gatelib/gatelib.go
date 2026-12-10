// Package gatelib holds the checkers that the cross-package gate scenarios (tests/gate, `make
// storage-gate`) and the real-mount suite (tests/roots, `make test-roots`) share with each
// other, beside the ones of internal/storage/storagetest: I6 read straight from the backup
// directory, the import-source check, and a restore round trip on a new install. WP-E1.
//
// It is test support: it reads scratch directories the tests created themselves, with package
// os, on purpose (a checker must not depend on the code it checks). Production code reaches a
// root only through internal/fsx.
package gatelib

import (
	"bytes"
	"compress/gzip"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"

	"okphotos/internal/backup"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

// CheckI6 reads a backup directory: when catalog/latest.json exists it must name a snapshot
// that is there and complete (size and SHA-256 of the manifest) and a whole gzip stream. It
// returns the manifest (nil when there is none) and one line per violation.
func CheckI6(root string) (*backup.Manifest, []string) {
	b, err := os.ReadFile(filepath.Join(root, filepath.FromSlash(backup.ManifestRel)))
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, []string{"I6: " + err.Error()}
	}
	var m backup.Manifest
	if err := json.Unmarshal(b, &m); err != nil {
		return nil, []string{fmt.Sprintf("I6: the manifest does not parse: %v", err)}
	}
	data, err := os.ReadFile(filepath.Join(root, backup.CatalogDir, m.Snapshot))
	if err != nil {
		return &m, []string{fmt.Sprintf("I6: the manifest names %s, which cannot be read: %v", m.Snapshot, err)}
	}
	sum := sha256.Sum256(data)
	if int64(len(data)) != m.Size || hex.EncodeToString(sum[:]) != m.SHA256 {
		return &m, []string{fmt.Sprintf("I6: %s has %d bytes and hash %.12x, the manifest says %d and %.12s",
			m.Snapshot, len(data), sum, m.Size, m.SHA256)}
	}
	zr, err := gzip.NewReader(bytes.NewReader(data))
	if err == nil {
		_, err = io.Copy(io.Discard, zr)
	}
	if err != nil {
		return &m, []string{fmt.Sprintf("I6: %s is not a whole gzip stream: %v", m.Snapshot, err)}
	}
	return &m, nil
}

// SourceFile is what the source check compares of one entry of an import source.
type SourceFile struct {
	Size  int64
	Mtime int64
	Mode  fs.FileMode
	SHA   string
}

// SnapshotTree lists every entry under dir with size, mtime, mode and (for files) SHA-256.
func SnapshotTree(dir string) (map[string]SourceFile, error) {
	out := map[string]SourceFile{}
	err := filepath.WalkDir(dir, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		info, err := d.Info()
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(dir, p)
		f := SourceFile{Mtime: info.ModTime().UnixNano(), Mode: info.Mode()}
		if info.Mode().IsRegular() {
			b, err := os.ReadFile(p)
			if err != nil {
				return err
			}
			s := sha256.Sum256(b)
			f.Size, f.SHA = int64(len(b)), hex.EncodeToString(s[:])
		}
		out[rel] = f
		return nil
	})
	return out, err
}

// CheckSource is the last invariant of PLAN 6.12: the app never writes, deletes or formats
// anything in an import source. The tree must equal the snapshot taken before.
func CheckSource(dir string, before map[string]SourceFile) []string {
	after, err := SnapshotTree(dir)
	if err != nil {
		return []string{"source: " + err.Error()}
	}
	var bad []string
	for rel, b := range before {
		a, ok := after[rel]
		switch {
		case !ok:
			bad = append(bad, fmt.Sprintf("source: %s was removed", rel))
		case a != b:
			bad = append(bad, fmt.Sprintf("source: %s changed: %+v → %+v", rel, b, a))
		}
	}
	for rel := range after {
		if _, ok := before[rel]; !ok {
			bad = append(bad, fmt.Sprintf("source: %s appeared", rel))
		}
	}
	return bad
}

type handover struct{ c *catalog.Catalog }

func (h *handover) Detach(context.Context) (*catalog.Catalog, error) { return nil, nil }
func (h *handover) Attach(c *catalog.Catalog)                        { h.c = c }

// RestoreAndCompare restores the newest backup of the backup directory root onto a new
// install (STATE under scratch, which must not exist yet) from the root alone, and compares
// every asset of live with the restored catalog: hash, name, folder, tier, stored path, flag
// and rating. want is the manifest the restore must take (nil: whatever restore picks).
func RestoreAndCompare(ctx context.Context, root, libraryID string, live *catalog.Catalog, ids []int64, want *backup.Manifest, scratch string) []string {
	var rp fsx.RootPath
	if err := rp.UnmarshalText([]byte(root)); err != nil {
		return []string{"restore: " + err.Error()}
	}
	vol, err := backup.OpenRoot(rp, "")
	if err != nil {
		return []string{"restore: " + err.Error()}
	}
	svc, err := backup.New(backup.Options{StateDir: scratch, Logf: func(string, ...any) {}})
	if err != nil {
		return []string{"restore: " + err.Error()}
	}
	defer svc.Close()
	h := &handover{}
	res, err := svc.Restore(ctx, backup.RestoreRequest{Root: vol}, h, nil)
	if err != nil {
		return []string{"restore: " + err.Error()}
	}
	defer h.c.Close()
	var bad []string
	if res.LibraryID != libraryID || (want != nil && res.Snapshot.Name != want.Snapshot) {
		bad = append(bad, fmt.Sprintf("restore: took %s of library %s, want %v of %s", res.Snapshot.Name, res.LibraryID, want, libraryID))
	}
	if res.Assets != int64(len(ids)) {
		bad = append(bad, fmt.Sprintf("restore: %d assets restored, the catalog has %d", res.Assets, len(ids)))
	}
	for _, id := range ids {
		r, err := h.c.Asset(ctx, id)
		if err != nil {
			bad = append(bad, fmt.Sprintf("restore: asset %d: %v", id, err))
			continue
		}
		a, err := live.Asset(ctx, id)
		if err != nil {
			bad = append(bad, fmt.Sprintf("restore: live asset %d: %v", id, err))
			continue
		}
		if r.SHA() != a.SHA() || r.Name != a.Name || r.FolderID != a.FolderID || r.Tier != a.Tier ||
			r.StoredPath != a.StoredPath || r.Flag != a.Flag || r.Rating != a.Rating {
			bad = append(bad, fmt.Sprintf("restore: asset %d differs: restored %s %s:%s flag %s rating %d, live %s %s:%s flag %s rating %d",
				id, r.Name, r.Tier, r.StoredPath, r.Flag, r.Rating, a.Name, a.Tier, a.StoredPath, a.Flag, a.Rating))
		}
	}
	return bad
}
