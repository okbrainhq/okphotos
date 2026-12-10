package reconcile

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// NotRecovered is what a catalog rebuild cannot bring back, because only the catalog holds it
// (the roots hold the originals and, beside each original with non-default metadata, its
// sidecar as of the last apply: STORAGE.md 9).
var NotRecovered = []string{
	"collections and collection membership (sidecars do not carry them)",
	"saved filters and develop presets",
	"edit history: only the current edit of each photo comes back, as the one entry of its history",
	"marks, keywords and edits changed after the last apply (sidecars are written when a plan is applied)",
	"the marks and edit of a photo whose sidecar is missing, unreadable, of a newer format, or for other bytes: it comes back with no stars, no label, no edit, flagged pick when it is in the picked root and unflagged otherwise",
	"photos in the trash (the roots' trash directories are not read): they are not in the rebuilt catalog, and Empty trash still removes their files",
	"photos imported but not yet stored on the working root (they are only in STATE/inbox, without their names): import them again from their source",
	"where each photo was imported from (source_path, import_id) and the import history",
	"asset ids: the rebuilt catalog numbers the photos anew, so links to /api/assets/{id} change",
	"storage operations, batches, backup records and verify runs",
	"the settings stored in the catalog (root paths and config come from config.json instead)",
	"which of two copies of the same photo in both tiers was the catalog's: the copy in the tier its flag asks for is kept, the other is reported for verify",
}

// RebuildConfig configures a catalog rebuild.
type RebuildConfig struct {
	// Candidate is the path of the catalog to build. It must not exist.
	Candidate string
	// Working and Picked are the tier roots (both must be online).
	Working fsx.Volume
	Picked  fsx.Volume
	// Cache receives each original once (one read per file) and the renditions.
	Cache *cache.Cache
	// Describe is internal/ingest's first decode (see DescribeFunc). Nil: no metadata.
	Describe DescribeFunc
	// Settings are written into the candidate's settings table (library_id, root paths and
	// config as STORAGE.md 7.1 lists them; the daemon passes what config.json has).
	Settings map[string]string
	// Now replaces the clock (tests). Logf is the log (nil: discard).
	Now  func() time.Time
	Logf func(format string, args ...any)
}

// RebuildFile names a file in a rebuild report.
type RebuildFile struct {
	Root    string `json:"root"`
	Path    string `json:"path"`
	Reason  string `json:"reason,omitempty"`
	AssetID *int64 `json:"asset_id,omitempty"`
}

// RebuildReport is what a rebuild found and built: the candidate's content for review before
// it is installed (InstallCandidate), and what it could not recover.
type RebuildReport struct {
	Candidate    string         `json:"candidate"`
	LibraryID    string         `json:"library_id"`
	Assets       int            `json:"assets"`
	ByTier       map[string]int `json:"by_tier"`
	Folders      int            `json:"folders"`
	Stacks       int            `json:"stacks"`
	Edited       int            `json:"edited"`
	SidecarsUsed int            `json:"sidecars_used"`
	// NoSidecar lists photos catalogued without a usable sidecar (default marks; pick in the
	// picked root) and why.
	NoSidecar []RebuildFile `json:"no_sidecar"`
	// Damaged lists truncated photos (catalogued, never promoted) and empty files (not).
	Damaged []RebuildFile `json:"damaged"`
	// Duplicates lists further copies of a photo already catalogued from another place: left
	// on the root, reported by the next verify (both_tiers, or unknown).
	Duplicates []RebuildFile `json:"duplicates"`
	// Renamed lists photos whose name clashed (case-insensitively) with another photo of the
	// same folder in the other tier: catalogued under a -2 name, which the next apply gives the
	// file (a move).
	Renamed []RebuildFile `json:"renamed"`
	// Failed lists files that could not be catalogued.
	Failed []RebuildFile `json:"failed"`
	// NotRecovered is NotRecovered.
	NotRecovered []string `json:"not_recovered"`
}

// Rebuild builds a candidate catalog from the two tier roots and the sidecars on them, without
// writing anything to a root (STORAGE.md 11, PLAN 6.10): every original under a tier root is
// read once into the cache and hashed, described by internal/ingest's first decode, and
// catalogued where it is, with the marks, keywords and edit of its sidecar as stored (R5: a
// starred photo that was unpicked on purpose stays unpicked; want_tier follows the stored flag,
// R4), its folder, and RAW+JPEG stacks. The candidate is a complete catalog file at
// cfg.Candidate; InstallCandidate makes it the catalog once the owner has reviewed the report.
// The library's next plan then shows only what the roots do not reflect (sidecars to write for
// photos that had none, held demotions of damaged photos found in the picked root, renames of
// clashing names), and the next verify reports any duplicate copies.
//
// A root that is not online is refused before anything is read (*RootOfflineError); a root
// that goes offline during the rebuild stops it (the candidate is left for the owner to remove
// or rebuild; nothing else changed). t may be nil.
func Rebuild(ctx context.Context, cfg RebuildConfig, t Progress) (*RebuildReport, error) {
	if cfg.Candidate == "" || cfg.Cache == nil || cfg.Working == nil || cfg.Picked == nil {
		return nil, errors.New("reconcile: rebuild needs Candidate, Cache, Working and Picked")
	}
	if cfg.Now == nil {
		cfg.Now = time.Now
	}
	if cfg.Logf == nil {
		cfg.Logf = func(string, ...any) {}
	}
	p := progressOr(t)
	p.SetUnit(jobs.UnitFiles)
	roots := map[string]fsx.Volume{RoleWorking: cfg.Working, RolePicked: cfg.Picked}
	for _, role := range tierRoles {
		v := roots[role]
		if err := v.Online(); err != nil {
			return nil, &RootOfflineError{Root: role, Status: string(v.State().Status)}
		}
	}
	if _, err := os.Lstat(cfg.Candidate); err == nil {
		return nil, fmt.Errorf("reconcile: the candidate %s exists already", cfg.Candidate)
	}
	cat, err := catalog.Open(cfg.Candidate, &catalog.Options{Now: cfg.Now})
	if err != nil {
		return nil, err
	}
	defer cat.Close()
	settings := map[string]string{}
	for k, v := range cfg.Settings {
		settings[k] = v
	}
	if settings["library_id"] == "" {
		settings["library_id"] = cfg.Working.LibraryID()
	}
	if err := cat.SetSettings(ctx, settings); err != nil {
		return nil, err
	}
	rep := &RebuildReport{Candidate: cfg.Candidate, LibraryID: settings["library_id"], ByTier: map[string]int{},
		NoSidecar: []RebuildFile{}, Damaged: []RebuildFile{}, Duplicates: []RebuildFile{}, Renamed: []RebuildFile{},
		Failed: []RebuildFile{}, NotRecovered: NotRecovered}
	cl := &cataloguer{cat: cat, cache: cfg.Cache, roots: roots, describe: cfg.Describe, now: cfg.Now, logf: cfg.Logf, pub: events.Discard}

	// 1. List both roots.
	type file struct {
		role, rel string
		size      int64
	}
	var files []file
	for _, role := range tierRoles {
		err := roots[role].Walk("", func(rel string, size int64, _ time.Time) error {
			if err := ctx.Err(); err != nil {
				return err
			}
			if !fsx.IsPartName(rel) && !ignoredRel(rel) && !isSidecar(rel) {
				files = append(files, file{role, rel, size})
			}
			return nil
		})
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			return nil, rootErr(role, err)
		}
	}
	total := int64(len(files))

	// 2. Read every original once (hash, local copy) with its sidecar.
	type found struct {
		f  *fetched
		sr sidecarRead
		n  catalog.NewAsset // described while the local copy is certainly there
	}
	bySHA := map[[32]byte][]*found{}
	var order [][32]byte
	for i, f := range files {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		p.Progress(int64(i), total*2, f.role+":"+f.rel)
		if dir, _ := splitRel(f.rel); dir == "" {
			rep.Failed = append(rep.Failed, RebuildFile{Root: f.role, Path: f.rel, Reason: "at the top of the root; photos live in folders"})
			continue
		}
		fe, err := cl.fetch(ctx, f.role, f.rel)
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			if fsx.Classify(err) == fsx.ClassOffline {
				return nil, rootErr(f.role, err)
			}
			rep.Failed = append(rep.Failed, RebuildFile{Root: f.role, Path: f.rel, Reason: err.Error()})
			continue
		}
		if fe.size == 0 {
			fe.release()
			rep.Damaged = append(rep.Damaged, RebuildFile{Root: f.role, Path: f.rel, Reason: "empty: not catalogued"})
			continue
		}
		sr, err := readSidecar(roots[f.role], f.rel, fe.sha)
		if err != nil {
			fe.release()
			if fsx.Classify(err) == fsx.ClassOffline {
				return nil, rootErr(f.role, err)
			}
			rep.Failed = append(rep.Failed, RebuildFile{Root: f.role, Path: f.rel, Reason: "reading its sidecar: " + err.Error()})
			continue
		}
		_, name := splitRel(f.rel)
		n, err := cl.describeFile(ctx, fe, name)
		fe.release() // the cache keeps its copy (or evicts it under its cap); a temp copy goes
		fe.local = ""
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			rep.Failed = append(rep.Failed, RebuildFile{Root: f.role, Path: f.rel, Reason: "describing it: " + err.Error()})
			continue
		}
		if _, ok := bySHA[fe.sha]; !ok {
			order = append(order, fe.sha)
		}
		bySHA[fe.sha] = append(bySHA[fe.sha], &found{fe, sr, n})
	}

	// 3. One asset per hash: the copy in the tier its (sidecar's) flag asks for, else the one
	// with a sidecar, else the first. Names that clash in a folder get the next free suffix.
	taken := map[string]bool{} // fold(folder/name)
	for i, sha := range order {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		list := bySHA[sha]
		best := 0
		score := func(x *found) int {
			s := 0
			if x.sr.sc != nil {
				s += 2
				want := RoleWorking
				if x.sr.sc.Marks.Flag == "pick" {
					want = RolePicked
				}
				if x.f.role == want {
					s += 4
				}
			} else if x.f.role == RolePicked {
				s++
			}
			return s
		}
		for j := range list {
			if score(list[j]) > score(list[best]) {
				best = j
			}
		}
		x := list[best]
		for j, y := range list {
			if j != best {
				rep.Duplicates = append(rep.Duplicates, RebuildFile{Root: y.f.role, Path: y.f.rel,
					Reason: "same bytes as " + x.f.role + ":" + x.f.rel})
			}
		}
		p.Progress(total+int64(i), total*2, x.f.role+":"+x.f.rel)
		dir, name := splitRel(x.f.rel)
		final := name
		for k := 2; taken[catalog.Fold(dir+"/"+final)]; k++ {
			ext := path.Ext(name)
			final = strings.TrimSuffix(name, ext) + fmt.Sprintf("-%d", k) + ext
		}
		taken[catalog.Fold(dir+"/"+final)] = true
		out, err := cl.insertDescribed(ctx, x.f, x.n, final, x.sr)
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			rep.Failed = append(rep.Failed, RebuildFile{Root: x.f.role, Path: x.f.rel, Reason: err.Error()})
			continue
		}
		if out.status != statusAdded {
			rep.Failed = append(rep.Failed, RebuildFile{Root: x.f.role, Path: x.f.rel, Reason: out.status + " " + out.message})
			continue
		}
		id := out.assetID
		rep.Assets++
		rep.ByTier[x.f.role]++
		if final != name {
			rep.Renamed = append(rep.Renamed, RebuildFile{Root: x.f.role, Path: x.f.rel, Reason: "catalogued as " + final, AssetID: &id})
		}
		if x.sr.sc != nil {
			rep.SidecarsUsed++
			if x.sr.sc.Edit != nil && string(*x.sr.sc.Edit) != "null" {
				rep.Edited++
			}
		} else {
			why := "no sidecar"
			if x.sr.present {
				why = "the sidecar is " + x.sr.problem
			}
			rep.NoSidecar = append(rep.NoSidecar, RebuildFile{Root: x.f.role, Path: x.f.rel, Reason: why, AssetID: &id})
		}
		if out.damaged {
			rep.Damaged = append(rep.Damaged, RebuildFile{Root: x.f.role, Path: x.f.rel, Reason: "truncated: catalogued, never promoted", AssetID: &id})
		}
	}
	if n, err := countRows(ctx, cat, "SELECT count(*) FROM folders"); err == nil {
		rep.Folders = int(n)
	}
	if n, err := countRows(ctx, cat, "SELECT count(DISTINCT stack_id) FROM assets WHERE stack_id IS NOT NULL"); err == nil {
		rep.Stacks = int(n)
	}
	sort.Slice(rep.Duplicates, func(i, j int) bool { return rep.Duplicates[i].Path < rep.Duplicates[j].Path })
	p.Progress(total*2, total*2, "")
	p.Infof("rebuild: %d photos (%d working, %d picked), %d with their sidecar, %d without; %d duplicates, %d failed",
		rep.Assets, rep.ByTier[RoleWorking], rep.ByTier[RolePicked], rep.SidecarsUsed, len(rep.NoSidecar), len(rep.Duplicates), len(rep.Failed))
	return rep, nil
}

func countRows(ctx context.Context, cat *catalog.Catalog, q string) (int64, error) {
	var n int64
	err := cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		n, err = conn.QueryInt64(q)
		return err
	})
	return n, err
}

// InstallCandidate makes a rebuilt candidate the catalog at catalogPath (STATE/catalog/
// okphotos.db). The daemon must have closed the catalog. A catalog that is there is kept beside
// it as okphotos.db.replaced-<stamp> (returned; "" when there was none). Running it again after
// a crash in between finishes the swap.
func InstallCandidate(catalogPath, candidate string, now time.Time) (string, error) {
	if _, err := os.Stat(candidate); err != nil {
		if _, cerr := os.Stat(catalogPath); cerr == nil && errors.Is(err, os.ErrNotExist) {
			return "", nil // installed by an earlier run
		}
		return "", err
	}
	replaced := ""
	if _, err := os.Stat(catalogPath); err == nil {
		replaced = catalogPath + ".replaced-" + now.UTC().Format("20060102T150405Z")
		for {
			if _, err := os.Lstat(replaced); errors.Is(err, os.ErrNotExist) {
				break
			}
			replaced += "x"
		}
		if err := moveDB(catalogPath, replaced); err != nil {
			return "", err
		}
	}
	if err := os.MkdirAll(filepath.Dir(catalogPath), 0o700); err != nil {
		return replaced, err
	}
	if err := moveDB(candidate, catalogPath); err != nil {
		return replaced, err
	}
	return replaced, syncDir(filepath.Dir(catalogPath))
}

// moveDB renames a SQLite database with its -wal and -shm files.
func moveDB(from, to string) error {
	for _, suf := range []string{"-wal", "-shm"} {
		if err := os.Rename(from+suf, to+suf); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	return os.Rename(from, to)
}

func syncDir(dir string) error {
	f, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer f.Close()
	return f.Sync()
}
