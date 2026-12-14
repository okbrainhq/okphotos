package ingest

import (
	"context"
	"errors"
	"os"

	"okphotos/internal/catalog"
)

// Description is what the first decode of an original tells the catalog (Describe).
type Description struct {
	// Asset has the identity (SHA256, Size, Name), the kind, the metadata, DevelopReason and
	// Damaged filled in exactly as an import fills them. The caller sets the folder, the storage
	// state and the marks.
	Asset catalog.NewAsset
	// Damaged is "" or DamagedTruncated (a zero-length file is the caller's to refuse: it is
	// never catalogued, STORAGE.md 8.6).
	Damaged string
	// Problem is a decode problem code (decode_crash, decode_timeout, no_preview, …) or "".
	Problem, ProblemMessage string
}

// Describe runs, for a local copy of an original that is not imported (a file found on a tier
// root and read once into the cache: add in place, the adopt repair and the catalog rebuild of
// WP-B7), what an import runs for an inbox file before it inserts the asset: the out-of-process
// first decode, damaged-file (truncation) detection, the renditions in the cache (thumbnail and
// preview at rev 0, the embedded JPEG) and the catalog fields. localPath must hold the bytes
// whose SHA-256 is sha (the caller verified it); name is the file name the asset will have, and
// decides the format. Nothing is written to the catalog and the file is not changed. p may be
// nil.
func (in *Ingester) Describe(ctx context.Context, localPath, name string, sha [32]byte, size int64, p Progress) (Description, error) {
	if size == 0 {
		return Description{}, errors.New("ingest: describe: a zero-length file is never catalogued")
	}
	if p == nil {
		p = nopProgress{}
	}
	tmp, err := os.MkdirTemp(in.tempDir(in.cfg.StateDir), ".describe-")
	if err != nil {
		return Description{}, err
	}
	defer os.RemoveAll(tmp)
	r := &runner{in: in, p: p, tmp: tmp}
	f := &fileRow{rel: name, size: size, format: FormatOf(name), sha: sha, hasSHA: true, destName: name}
	meta, hasEmbedded, problem, problemMsg, err := r.describe(ctx, f, localPath)
	if err != nil {
		return Description{}, err
	}
	n, damaged := r.newAsset(f, meta, hasEmbedded, problem)
	n.Name = name
	return Description{Asset: n, Damaged: damaged, Problem: problem, ProblemMessage: problemMsg}, nil
}
