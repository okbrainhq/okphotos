package storagetest

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"

	"okphotos/internal/cache"
	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
)

// The checkers return one line per violation; an empty result means the invariant holds. They
// read the catalog through Lib.Cat and the roots straight from the scratch directories.

// AssetRow is what the checkers read of an asset.
type AssetRow struct {
	ID               int64
	SHA              string // 64 hex
	Size             int64
	Name             string
	ImportID         string
	Tier             string
	StoredPath       string
	WantTier         string
	WantPath         string
	Trashed          bool
	MetaRev          int64
	SidecarRevStored int64
	MetaDefault      bool
	LocalState       string
	LiveOps          int64
}

// OpRow is what the checkers read of an operation.
type OpRow struct {
	ID       int64
	Batch    int64
	Kind     string
	Asset    int64
	SrcRoot  string
	Src      string
	DstRoot  string
	Dst      string
	Step     string
	State    string
	Attempts int
}

// Live reports whether the operation is not in a terminal state.
func (o OpRow) Live() bool {
	return o.State == storage.StateQueued || o.State == storage.StateRunning || o.State == storage.StateRetrying || o.State == storage.StateBlocked
}

// Assets reads every asset.
func (l *Lib) Assets(ctx context.Context) ([]AssetRow, error) {
	var out []AssetRow
	err := l.query(ctx, `SELECT a.id, hex(a.sha256), a.size, a.name, ifnull(a.import_id, ''), a.tier, a.stored_path,
		a.want_tier, a.want_path, a.trashed_at IS NOT NULL, a.meta_rev, a.sidecar_rev_stored,
		a.rating = 0 AND a.flag = 'none' AND a.label = 'none' AND a.edit_json IS NULL
		  AND NOT EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = a.id),
		a.local_state, a.live_ops FROM assets a ORDER BY a.id`, func(r *sqlite.Rows) {
		out = append(out, AssetRow{ID: r.Int64(0), SHA: strings.ToLower(r.Text(1)), Size: r.Int64(2), Name: r.Text(3),
			ImportID: r.Text(4), Tier: r.Text(5), StoredPath: r.Text(6), WantTier: r.Text(7), WantPath: r.Text(8),
			Trashed: r.Int64(9) != 0, MetaRev: r.Int64(10), SidecarRevStored: r.Int64(11), MetaDefault: r.Int64(12) != 0,
			LocalState: r.Text(13), LiveOps: r.Int64(14)})
	})
	return out, err
}

// Ops reads every operation, oldest first.
func (l *Lib) Ops(ctx context.Context) ([]OpRow, error) {
	var out []OpRow
	err := l.query(ctx, `SELECT id, ifnull(batch_id, 0), kind, ifnull(asset_id, 0), ifnull(src_root, ''), ifnull(src, ''),
		ifnull(dst_root, ''), ifnull(dst, ''), step, state, attempts FROM ops ORDER BY id`, func(r *sqlite.Rows) {
		out = append(out, OpRow{ID: r.Int64(0), Batch: r.Int64(1), Kind: r.Text(2), Asset: r.Int64(3), SrcRoot: r.Text(4),
			Src: r.Text(5), DstRoot: r.Text(6), Dst: r.Text(7), Step: r.Text(8), State: r.Text(9), Attempts: r.Int(10)})
	})
	return out, err
}

// HashFile returns the SHA-256 of a local file as hex, and its size.
func HashFile(path string) (string, int64, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", 0, err
	}
	defer f.Close()
	h := sha256.New()
	n, err := io.Copy(h, f)
	if err != nil {
		return "", 0, err
	}
	return hex.EncodeToString(h.Sum(nil)), n, nil
}

// abs is the scratch file of a rel on a tier root.
func (l Layout) abs(role, rel string) string {
	return filepath.Join(l.RootDir(role), filepath.FromSlash(rel))
}

// FileInfo is one file of a Snapshot.
type FileInfo struct {
	Size    int64
	Inode   uint64
	MtimeNS int64
}

// Snapshot lists every regular file under a root of the layout: rel (forward slashes) → info.
// The marker is included, so "the root gained no file" compares whole snapshots.
func (l Layout) Snapshot(role string) (map[string]FileInfo, error) {
	out := map[string]FileInfo{}
	root := l.RootDir(role)
	err := filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			if os.IsNotExist(err) {
				return nil // removed while walking
			}
			return err
		}
		if d.IsDir() {
			return nil
		}
		info, err := d.Info()
		if err != nil {
			if os.IsNotExist(err) {
				return nil
			}
			return err
		}
		rel, _ := filepath.Rel(root, p)
		fi := FileInfo{Size: info.Size(), MtimeNS: info.ModTime().UnixNano()}
		if st, ok := info.Sys().(*syscall.Stat_t); ok {
			fi.Inode = uint64(st.Ino)
		}
		out[filepath.ToSlash(rel)] = fi
		return nil
	})
	return out, err
}

// Gained lists the files of after that are not in before (sorted).
func Gained(before, after map[string]FileInfo) []string {
	var out []string
	for rel := range after {
		if _, ok := before[rel]; !ok {
			out = append(out, rel)
		}
	}
	sort.Strings(out)
	return out
}

// verifiedCopy looks for the hash-verified copy of an asset where the catalog says it is: in
// the inbox while it is not stored, otherwise on its tier root at stored_path. One window is
// part of the contract (STORAGE.md 8.4, 8.5): a move or trash renames the file first and
// commits stored_path after, so while such an operation is unfinished the copy may already be
// at the operation's destination on the same root.
func (l *Lib) verifiedCopy(a AssetRow, ops []OpRow) (where string, err error) {
	check := func(path string) error {
		sum, n, err := HashFile(path)
		if err != nil {
			return err
		}
		if sum != a.SHA || n != a.Size {
			return fmt.Errorf("it has %d bytes and hash %.12s, want %d and %.12s", n, sum, a.Size, a.SHA)
		}
		return nil
	}
	if a.Tier == "" {
		return "inbox", check(l.inboxCopy(a))
	}
	where = a.Tier + ":" + a.StoredPath
	err = check(l.abs(a.Tier, a.StoredPath))
	if err == nil {
		return where, nil
	}
	for _, o := range ops {
		if o.Asset == a.ID && o.Live() && (o.Kind == storage.KindMove || o.Kind == storage.KindTrash) &&
			o.DstRoot == a.Tier && o.Src == a.StoredPath {
			if check(l.abs(o.DstRoot, o.Dst)) == nil {
				return o.DstRoot + ":" + o.Dst, nil
			}
		}
	}
	return where, err
}

// inboxCopy is the path of the inbox copy of an asset: `<sha>.<ext>` of its import, with the
// extension of the asset's name or, when the import cleaned the name, whatever extension the
// one file with that hash has (the real import names the inbox file after the source file).
func (l *Lib) inboxCopy(a AssetRow) string {
	p := storage.InboxFile(l.StateDir(), a.ImportID, a.SHA, a.Name)
	if _, err := os.Lstat(p); err != nil {
		if m, _ := filepath.Glob(filepath.Join(filepath.Dir(p), a.SHA+".*")); len(m) == 1 {
			return m[0]
		}
	}
	return p
}

// CheckI1: every asset has at least one hash-verified copy, on the tier root the catalog
// records or, while it is not stored yet, in the inbox.
func (l *Lib) CheckI1(ctx context.Context) []string {
	assets, err := l.Assets(ctx)
	if err != nil {
		return []string{"I1: " + err.Error()}
	}
	ops, err := l.Ops(ctx)
	if err != nil {
		return []string{"I1: " + err.Error()}
	}
	var bad []string
	for _, a := range assets {
		if where, err := l.verifiedCopy(a, ops); err != nil {
			bad = append(bad, fmt.Sprintf("I1: asset %d (%s) has no verified copy at %s: %v", a.ID, a.Name, where, err))
		}
	}
	return bad
}

// CheckI2: a source copy is deleted only after the destination is verified and the catalog
// commit recording it is durable, and only in the release phase of its batch. For every
// promote or demote whose source file is gone: the operation is at `release` or later, the
// catalog records the asset at the destination tier (unless a later operation moved it on),
// that copy hashes to the asset, and no promote or demote of the same batch is still copying.
func (l *Lib) CheckI2(ctx context.Context) []string {
	assets, err := l.Assets(ctx)
	if err != nil {
		return []string{"I2: " + err.Error()}
	}
	ops, err := l.Ops(ctx)
	if err != nil {
		return []string{"I2: " + err.Error()}
	}
	byID := map[int64]AssetRow{}
	for _, a := range assets {
		byID[a.ID] = a
	}
	lastOp := map[int64]int64{} // asset → id of its newest tier operation
	copying := map[int64][]int64{}
	for _, o := range ops {
		if o.Kind != storage.KindPromote && o.Kind != storage.KindDemote {
			continue
		}
		if o.ID > lastOp[o.Asset] {
			lastOp[o.Asset] = o.ID
		}
		if o.Live() && phase1(o.Step) {
			copying[o.Batch] = append(copying[o.Batch], o.ID)
		}
	}
	var bad []string
	for _, o := range ops {
		if (o.Kind != storage.KindPromote && o.Kind != storage.KindDemote) || lastOp[o.Asset] != o.ID {
			continue
		}
		a, ok := byID[o.Asset]
		if !ok {
			continue
		}
		if _, err := os.Stat(l.abs(o.SrcRoot, o.Src)); err == nil {
			continue // the source is still there
		} else if !os.IsNotExist(err) {
			bad = append(bad, fmt.Sprintf("I2: op %d: %v", o.ID, err))
			continue
		}
		if a.Tier == o.SrcRoot && a.StoredPath == o.Src {
			bad = append(bad, fmt.Sprintf("I2: op %d (%s, step %s, %s): the source %s:%s is gone but the catalog still records the asset there", o.ID, o.Kind, o.Step, o.State, o.SrcRoot, o.Src))
			continue
		}
		if o.Step != storage.StepRelease && o.Step != storage.StepDone {
			bad = append(bad, fmt.Sprintf("I2: op %d (%s): the source %s:%s is gone at step %s, before the release phase", o.ID, o.Kind, o.SrcRoot, o.Src, o.Step))
		}
		if len(copying[o.Batch]) > 0 {
			bad = append(bad, fmt.Sprintf("I2: op %d (%s): the source was released while operations %v of batch %d are still copying", o.ID, o.Kind, copying[o.Batch], o.Batch))
		}
		if where, err := l.verifiedCopy(a, ops); err != nil {
			bad = append(bad, fmt.Sprintf("I2: op %d (%s): the source is gone and the copy at %s does not verify (%v)", o.ID, o.Kind, where, err))
		}
	}
	return bad
}

func phase1(step string) bool {
	switch step {
	case storage.StepLocal, storage.StepMkdir, storage.StepPut, storage.StepVerify, storage.StepCommit, storage.StepSidecar:
		return true
	}
	return false
}

// FileRules say how strict CheckFiles is.
type FileRules struct {
	// Final: the state after everything converged. No temp files, no asset in two places, a
	// sidecar exactly where the metadata is not default, with the current revision.
	// Otherwise (a state taken after a kill): temp files of live operations and copies at the
	// source or destination of an unfinished operation are allowed.
	Final bool
	// Before, when set, is a Snapshot per role taken earlier. An original that is at the same
	// path in both must still be the same file (same inode and mtime): originals are never
	// rewritten in place.
	Before map[string]map[string]FileInfo
	// TrashOrphans lets files that belong to no asset sit in the trash directory: Empty trash
	// deletes the catalog rows first and the files second, so a kill in between leaves some.
	TrashOrphans bool
	// AllowBad lets moved-aside bad copies (`….bad-<op>-<n>`) sit in the trash directory:
	// the fault matrix makes them on purpose.
	AllowBad bool
}

// CheckFiles is the on-disk half of I4, and of I3 with Final: every file on a tier root under
// a final name is a complete original of a known asset (its bytes hash to the asset) at a
// place the catalog or an unfinished operation accounts for, or a complete, valid sidecar of
// the original beside it. Nothing else is there, except temp files that a live operation owns.
func (l *Lib) CheckFiles(ctx context.Context, rules FileRules) []string {
	assets, err := l.Assets(ctx)
	if err != nil {
		return []string{"files: " + err.Error()}
	}
	ops, err := l.Ops(ctx)
	if err != nil {
		return []string{"files: " + err.Error()}
	}
	bySHA := map[string]AssetRow{}
	for _, a := range assets {
		bySHA[a.SHA] = a
	}
	liveOp := map[int64]bool{}
	// expected: role + "\x00" + rel → asset id, for every place an original may be.
	expected := map[string]int64{}
	key := func(role, rel string) string { return role + "\x00" + rel }
	for _, a := range assets {
		if a.Tier != "" {
			expected[key(a.Tier, a.StoredPath)] = a.ID
		}
	}
	for _, o := range ops {
		if o.Live() {
			liveOp[o.ID] = true
		}
		if rules.Final || o.Asset == 0 {
			continue
		}
		// Old place, new place, or both: an operation that has not ended in `done` or
		// `skipped` may have its copy at either end.
		if o.State != storage.StateDone && o.State != storage.StateSkipped {
			if o.SrcRoot != "" && o.SrcRoot != storage.RootInbox {
				expected[key(o.SrcRoot, o.Src)] = o.Asset
			}
			if o.DstRoot != "" && o.Kind != storage.KindSidecarPut {
				expected[key(o.DstRoot, o.Dst)] = o.Asset
			}
		}
	}
	var bad []string
	found := map[string]bool{}
	for _, role := range []string{storage.RootWorking, storage.RootPicked} {
		snap, err := l.Snapshot(role)
		if err != nil {
			return []string{"files: " + err.Error()}
		}
		rels := make([]string, 0, len(snap))
		for rel := range snap {
			rels = append(rels, rel)
		}
		sort.Strings(rels)
		for _, rel := range rels {
			at := role + ":" + rel
			if rel == fsx.MarkerRel {
				continue
			}
			if _, op, byOp, ok := fsx.ParsePartName(rel); ok {
				if rules.Final {
					bad = append(bad, fmt.Sprintf("files: temp file left at %s", at))
				} else if !byOp || !liveOp[op] {
					bad = append(bad, fmt.Sprintf("files: temp file %s is owned by no live operation", at))
				}
				continue
			}
			inTrash := fsx.IsTrashPath(rel)
			if inTrash && strings.Contains(filepath.Base(rel), ".bad-") {
				if !rules.AllowBad {
					bad = append(bad, fmt.Sprintf("files: a moved-aside bad copy at %s", at))
				}
				continue
			}
			if strings.HasSuffix(rel, storage.SidecarExt) {
				b, err := os.ReadFile(l.abs(role, rel))
				if err != nil {
					bad = append(bad, fmt.Sprintf("files: %s: %v", at, err))
					continue
				}
				sc, err := storage.ParseSidecar(b)
				if err != nil {
					bad = append(bad, fmt.Sprintf("files: %s is not a complete sidecar: %v", at, err))
					continue
				}
				a, ok := bySHA[sc.SHA256]
				if !ok && inTrash && rules.TrashOrphans && !rules.Final {
					continue
				}
				if !ok {
					bad = append(bad, fmt.Sprintf("files: sidecar %s belongs to no asset", at))
					continue
				}
				orig := strings.TrimSuffix(rel, storage.SidecarExt)
				if rules.Final {
					switch {
					case a.Tier != role || a.StoredPath != orig:
						bad = append(bad, fmt.Sprintf("files: sidecar %s is not beside its original (asset %d is at %s:%s)", at, a.ID, a.Tier, a.StoredPath))
					case a.Trashed:
						// A sidecar in the trash keeps the revision it had.
					case a.MetaDefault:
						bad = append(bad, fmt.Sprintf("files: sidecar %s for asset %d, whose metadata is all default", at, a.ID))
					case sc.MetaRev != a.MetaRev:
						bad = append(bad, fmt.Sprintf("files: sidecar %s has meta_rev %d, the asset %d", at, sc.MetaRev, a.MetaRev))
					}
				}
				found[key(role, rel)] = true
				continue
			}
			sum, n, err := HashFile(l.abs(role, rel))
			if err != nil {
				bad = append(bad, fmt.Sprintf("files: %s: %v", at, err))
				continue
			}
			a, ok := bySHA[sum]
			if !ok && inTrash && rules.TrashOrphans && !rules.Final {
				continue
			}
			if !ok || n != a.Size {
				bad = append(bad, fmt.Sprintf("files: %s (%d bytes, hash %.12s) is not a complete original of any asset (I4)", at, n, sum))
				continue
			}
			if id, ok := expected[key(role, rel)]; !ok || id != a.ID {
				bad = append(bad, fmt.Sprintf("files: a copy of asset %d at %s, where neither the catalog (%s:%s) nor an unfinished operation puts it", a.ID, at, a.Tier, a.StoredPath))
			}
			found[key(role, rel)] = true
			if before := rules.Before[role]; before != nil {
				if old, ok := before[rel]; ok && (old.Inode != snap[rel].Inode || old.MtimeNS != snap[rel].MtimeNS) {
					bad = append(bad, fmt.Sprintf("files: %s was rewritten in place (inode %d → %d) (I4)", at, old.Inode, snap[rel].Inode))
				}
			}
		}
	}
	if rules.Final {
		for _, a := range assets {
			if a.Tier == "" || a.Trashed || a.MetaDefault {
				continue
			}
			if !found[key(a.Tier, storage.SidecarName(a.StoredPath))] {
				bad = append(bad, fmt.Sprintf("files: asset %d has metadata but no sidecar at %s:%s", a.ID, a.Tier, storage.SidecarName(a.StoredPath)))
			}
		}
	}
	return bad
}

// CheckConverged is I3: the actual state equals the desired state and nothing is left to do.
// No operation is live or failed, every batch is closed, every asset is stored where it is
// wanted (or in the trash when it is trashed) with its sidecar up to date, the files on the
// roots are exactly those (CheckFiles, Final), and the inbox holds no copy of a stored asset.
func (l *Lib) CheckConverged(ctx context.Context, before map[string]map[string]FileInfo) []string {
	return l.CheckConvergedRules(ctx, FileRules{Before: before})
}

// CheckConvergedRules is CheckConverged with file rules (Final is implied).
func (l *Lib) CheckConvergedRules(ctx context.Context, rules FileRules) []string {
	rules.Final = true
	var bad []string
	assets, err := l.Assets(ctx)
	if err != nil {
		return []string{"I3: " + err.Error()}
	}
	ops, err := l.Ops(ctx)
	if err != nil {
		return []string{"I3: " + err.Error()}
	}
	for _, o := range ops {
		if o.Live() || o.State == storage.StateFailed {
			bad = append(bad, fmt.Sprintf("I3: op %d (%s, asset %d) is %s at step %s", o.ID, o.Kind, o.Asset, o.State, o.Step))
		}
	}
	_ = l.query(ctx, "SELECT id FROM batches WHERE finished_at IS NULL", func(r *sqlite.Rows) {
		bad = append(bad, fmt.Sprintf("I3: batch %d was never closed", r.Int64(0)))
	})
	for _, a := range assets {
		ca, err := l.Cat.Asset(ctx, a.ID)
		if err != nil {
			bad = append(bad, "I3: "+err.Error())
			continue
		}
		if k := ca.PlanKind(); k != "" {
			bad = append(bad, fmt.Sprintf("I3: asset %d (%s) still needs %s: tier %q at %q, wanted %q at %q, meta_rev %d, sidecar rev %d",
				a.ID, a.Name, k, a.Tier, a.StoredPath, a.WantTier, a.WantPath, a.MetaRev, a.SidecarRevStored))
		}
		if a.LiveOps != 0 {
			bad = append(bad, fmt.Sprintf("I3: asset %d has live_ops = %d", a.ID, a.LiveOps))
		}
		if a.Tier != "" {
			if _, err := os.Stat(l.inboxCopy(a)); err == nil {
				bad = append(bad, fmt.Sprintf("I3: asset %d is stored but its inbox copy is still there", a.ID))
			}
			path, _ := l.Cache.Path(cache.Originals, cache.Key{SHA: a.SHA, Ext: storage.OriginalExt(a.Name)})
			_, err := os.Stat(path)
			if a.LocalState == "cached" && err != nil {
				bad = append(bad, fmt.Sprintf("I3: asset %d has local_state cached but no cache copy", a.ID))
			}
			if a.LocalState == "inbox" {
				bad = append(bad, fmt.Sprintf("I3: asset %d is stored but local_state is still inbox", a.ID))
			}
		}
	}
	if l.Eng != nil {
		if p, err := l.Eng.Plan(ctx); err != nil {
			bad = append(bad, "I3: "+err.Error())
		} else if p.Totals.Count != 0 || p.InFlight.Store != 0 || p.InFlight.Ops != 0 {
			bad = append(bad, fmt.Sprintf("I3: the plan is not empty: %+v, in flight %+v", p.Groups, p.InFlight))
		}
	}
	bad = append(bad, l.CheckFiles(ctx, rules)...)
	return bad
}

// CheckAll runs I1, I2 and the file rules of a state that may be half way (after a kill or a
// fault): the invariants that must hold at every moment.
func (l *Lib) CheckAll(ctx context.Context, rules FileRules) []string {
	bad := l.CheckI1(ctx)
	bad = append(bad, l.CheckI2(ctx)...)
	bad = append(bad, l.CheckFiles(ctx, rules)...)
	return bad
}

// Snapshots takes a Snapshot of both tier roots.
func (l Layout) Snapshots() (map[string]map[string]FileInfo, error) {
	out := map[string]map[string]FileInfo{}
	for _, role := range []string{storage.RootWorking, storage.RootPicked} {
		s, err := l.Snapshot(role)
		if err != nil {
			return nil, err
		}
		out[role] = s
	}
	return out, nil
}
