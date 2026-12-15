package ingest

import (
	"bytes"
	"context"
	"errors"
	"image/jpeg"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"testing"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
)

// populate writes the standard mixed source tree and returns the expected outcome per rel.
//
//	card/100TEST/P001.DNG + P001.JPG   RAW+JPEG pair (one stack)
//	card/100TEST/P002.DNG              orientation 6 (portrait thumbnail)
//	card/100TEST/EMPTY.DNG             zero length: reported, not imported
//	card/100TEST/TRUNC.DNG             truncated: imported, damaged
//	card/100TEST/TRUNC-2.DNG           intact twin of TRUNC.DNG (a different file)
//	card/100TEST/COPY1.JPG, COPY2.JPG  same bytes: the second is a duplicate
//	card/100TEST/CLASH.JPG             a different file already has this name in the library
//	card/100TEST/LIBDUP.JPG            same bytes as an asset already in the library
//	card/100TEST/clip.MOV, notes.txt   stored without preview
//	card/100TEST/._P001.JPG, .DS_Store ignored
//	card/101TEST/Q001.JPG              second folder
func populate(t *testing.T, e *env) (libdup []byte) {
	dng := func(seed int, o uint16) []byte { b, _ := makeDNG(t, dngOpts{seed: seed, orientation: o}); return b }
	e.write("card/100TEST/P001.DNG", dng(1, 1))
	e.write("card/100TEST/P001.JPG", jpegWithExif(t, 120, 80, 1, 1, "OKCAM", "2026:03:04 05:06:07"))
	e.write("card/100TEST/P002.DNG", dng(2, 6))
	e.write("card/100TEST/EMPTY.DNG", nil)
	tr, rawStart := makeDNG(t, dngOpts{seed: 3})
	e.write("card/100TEST/TRUNC.DNG", tr[:rawStart+20])
	e.write("card/100TEST/TRUNC-2.DNG", tr)
	cp := jpegWithExif(t, 64, 48, 4, 1, "OKCAM", "2026:03:04 05:06:08")
	e.write("card/100TEST/COPY1.JPG", cp)
	e.write("card/100TEST/COPY2.JPG", cp)
	e.write("card/100TEST/CLASH.JPG", jpegWithExif(t, 64, 48, 5, 1, "OKCAM", "2026:03:04 05:06:09"))
	libdup = jpegWithExif(t, 64, 48, 6, 1, "OKCAM", "2026:03:04 05:06:10")
	e.write("card/100TEST/LIBDUP.JPG", libdup)
	e.write("card/100TEST/clip.MOV", []byte("not really a movie"))
	e.write("card/100TEST/notes.txt", []byte("hello"))
	e.write("card/100TEST/._P001.JPG", []byte("AppleDouble"))
	e.write("card/100TEST/.DS_Store", []byte("x"))
	e.write("card/101TEST/Q001.JPG", jpegWithExif(t, 50, 70, 7, 8, "OKCAM", "2026:03:04 05:06:11"))
	return libdup
}

// seedLibrary puts two assets in the destination folders: CLASH.JPG (other content) and the
// bytes of LIBDUP.JPG under another name in another folder.
func seedLibrary(t *testing.T, e *env, libdup []byte) {
	ctx := context.Background()
	err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
		f, err := tx.EnsureFolderPath("Trip/card/100TEST")
		if err != nil {
			return err
		}
		o, err := tx.EnsureFolderPath("Elsewhere")
		if err != nil {
			return err
		}
		if _, err := tx.InsertAsset(catalog.NewAsset{SHA256: [32]byte{1}, Size: 10, Kind: "jpeg", FolderID: f.ID, Name: "clash.jpg"}); err != nil {
			return err
		}
		_, err = tx.InsertAsset(catalog.NewAsset{SHA256: sha256Of(libdup), Size: int64(len(libdup)), Kind: "jpeg", FolderID: o.ID, Name: "old.jpg"})
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
}

func TestScanStatuses(t *testing.T) {
	for _, mode := range []HashMode{HashAlways, HashNever} {
		t.Run(map[HashMode]string{HashAlways: "hash", HashNever: "nohash"}[mode], func(t *testing.T) {
			ctlPath(t)
			e := newEnv(t)
			seedLibrary(t, e, populate(t, e))
			s := e.scan("Trip", mode)
			sn := s.Snapshot()
			if sn.State != ScanDone || sn.Ignored != 2 {
				t.Fatalf("state %s ignored %d", sn.State, sn.Ignored)
			}
			got := map[string]Item{}
			for _, it := range sn.Items {
				got[it.Rel] = it
			}
			want := map[string]struct {
				st      Status
				damaged string
				dest    string
				imp     bool
			}{
				"card/100TEST/P001.DNG":    {StatusNew, "", "P001.DNG", true},
				"card/100TEST/P001.JPG":    {StatusNew, "", "P001.JPG", true},
				"card/100TEST/P002.DNG":    {StatusNew, "", "P002.DNG", true},
				"card/100TEST/EMPTY.DNG":   {StatusDamaged, DamagedEmpty, "EMPTY.DNG", false},
				"card/100TEST/TRUNC.DNG":   {StatusDamaged, DamagedTruncated, "TRUNC.DNG", true},
				"card/100TEST/TRUNC-2.DNG": {StatusNew, "", "TRUNC-2.DNG", true},
				"card/100TEST/COPY1.JPG":   {StatusNew, "", "COPY1.JPG", true},
				"card/100TEST/COPY2.JPG":   {StatusDuplicate, "", "COPY2.JPG", false},
				"card/100TEST/CLASH.JPG":   {StatusCollision, "", "CLASH-2.JPG", true},
				"card/100TEST/LIBDUP.JPG":  {StatusDuplicate, "", "LIBDUP.JPG", false},
				"card/100TEST/clip.MOV":    {StatusNew, "", "clip.MOV", true},
				"card/100TEST/notes.txt":   {StatusNew, "", "notes.txt", true},
				"card/101TEST/Q001.JPG":    {StatusNew, "", "Q001.JPG", true},
			}
			if mode == HashNever {
				// without hashing, same-bytes duplicates are found while copying
				w := want["card/100TEST/COPY2.JPG"]
				w.st, w.imp = StatusNew, true
				want["card/100TEST/COPY2.JPG"] = w
				w = want["card/100TEST/LIBDUP.JPG"]
				w.st, w.imp = StatusNew, true
				want["card/100TEST/LIBDUP.JPG"] = w
			}
			if len(got) != len(want) {
				t.Fatalf("%d items, want %d: %v", len(got), len(want), keys(got))
			}
			for rel, w := range want {
				it := got[rel]
				if it.Status != w.st || it.Damaged != w.damaged || it.DestName != w.dest || it.Import != w.imp {
					t.Errorf("%s: status %s damaged %q dest %q import %v; want %+v", rel, it.Status, it.Damaged, it.DestName, it.Import, w)
				}
				if !strings.HasPrefix(it.DestFolder, "Trip/card/10") {
					t.Errorf("%s: dest folder %q", rel, it.DestFolder)
				}
			}
			if p, j := got["card/100TEST/P001.DNG"], got["card/100TEST/P001.JPG"]; p.Stack != j.Index || j.Stack != p.Index {
				t.Errorf("pair not linked: %d %d", p.Stack, j.Stack)
			}
			if mode == HashAlways && got["card/100TEST/LIBDUP.JPG"].DuplicateOf == 0 {
				t.Error("LIBDUP has no duplicate_of")
			}
			sum := sn.Summary()
			if sum.Counts.Total != 13 || len(sum.Folders) != 2 || sum.Folders[0].Rel != "card/100TEST" {
				t.Errorf("summary %+v", sum)
			}
			if th, err := e.in.ScanThumbnail(context.Background(), s, got["card/100TEST/P002.DNG"].Index); err != nil {
				t.Errorf("scan thumbnail: %v", err)
			} else if c, err := jpeg.DecodeConfig(bytes.NewReader(th)); err != nil || c.Width != 64 || c.Height != 96 {
				t.Errorf("scan thumbnail of an orientation-6 96x64 preview: %+v %v", c, err)
			}
			if _, err := e.in.ScanThumbnail(context.Background(), s, got["card/100TEST/notes.txt"].Index); !errors.Is(err, ErrNoPreview) {
				t.Errorf("thumbnail of a text file: %v", err)
			}
		})
	}
}

// A deleted original can still be in the inbox, awaiting a trash move, or already
// in Trash. Only live originals should block a new import, with or without hashing.
func TestReimportAfterTrash(t *testing.T) {
	ctx := context.Background()
	for name, mode := range map[string]HashMode{"hashed": HashAlways, "quick": HashNever} {
		t.Run(name, func(t *testing.T) {
			e := newEnv(t)
			photo := jpegWithExif(t, 64, 48, 1, 1, "OKCAM", "2026:03:04 05:06:10")
			e.write("a.jpg", photo)
			e.write("b.jpg", jpegWithExif(t, 64, 48, 1, 2, "OKCAM", "2026:03:04 05:06:11"))
			if r := e.importAll(e.scan("Trip", mode)); r.Imported != 2 {
				t.Fatalf("first import: %+v", r)
			}
			old, err := e.cat.AssetByFileSHA(ctx, sha256Of(photo))
			if err != nil {
				t.Fatal(err)
			}
			// Record a duplicate history row too, not just the first import's asset_id.
			if r := e.importAll(e.scan("Trip", mode)); r.Duplicates != 2 {
				t.Fatalf("repeat before trash: %+v", r)
			}
			if _, err := e.cat.SetTrashed(ctx, []int64{old.ID}, true, false); err != nil {
				t.Fatal(err)
			}
			if it := e.scan("Other", mode).Items()[0]; !it.Import || it.Status != StatusNew || it.DuplicateOf != 0 {
				t.Errorf("scan into another folder: %+v", it)
			}
			scan := e.scan("Trip", mode)
			items := scan.Items()
			if !items[0].Import || items[0].Status != StatusCollision || items[0].DestName != "a-2.jpg" || items[0].DuplicateOf != 0 ||
				items[1].Import || items[1].Status != StatusDuplicate || items[1].DuplicateOf == 0 {
				t.Errorf("scan into original folder: %+v", items)
			}
			r := e.importAll(scan)
			if r.Imported != 1 || r.Duplicates != 1 || len(r.Failed) != 0 {
				t.Fatalf("re-import: %+v", r)
			}
			fresh, err := e.cat.AssetByFileSHA(ctx, old.FileSHA256())
			if err != nil || fresh.TrashedAt != "" || fresh.ID == old.ID || fresh.SHA256 == old.SHA256 ||
				fresh.ImportID != r.ImportID || fresh.Name != "a-2.jpg" || fresh.FileSHA256() != old.FileSHA256() {
				t.Fatalf("re-imported asset: %+v, %v", fresh, err)
			}
			if !e.cache.Contains(cache.Thumbs, cache.Key{SHA: fresh.SHA()}) {
				t.Error("missing re-imported thumbnail")
			}
			if a, err := e.cat.AssetBySHA(ctx, old.SHA256); err != nil || a.ID != old.ID || a.TrashedAt == "" {
				t.Fatalf("trash entry changed: %+v, %v", a, err)
			}
			for _, m := range []HashMode{HashAlways, HashNever} {
				if it := e.scan("Trip", m).Items()[0]; it.Status != StatusDuplicate || it.DuplicateOf != fresh.ID {
					t.Errorf("rescan after re-import: %+v", it)
				}
			}
		})
	}
}

func keys[V any](m map[string]V) []string {
	var out []string
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

func TestImportEndToEnd(t *testing.T) {
	ctlPath(t)
	e := newEnv(t)
	seedLibrary(t, e, populate(t, e))
	before := snapshotTree(t, e.src)
	s := e.scan("Trip", HashNever) // duplicates are then found while copying
	res := e.importAll(s)
	ctx := context.Background()

	if res.Imported != 10 || res.Duplicates != 2 || res.Excluded != 0 || len(res.Failed) != 0 {
		t.Fatalf("result %+v", res)
	}
	if len(res.Damaged) != 2 || res.Damaged[0].Rel != "card/100TEST/EMPTY.DNG" || res.Damaged[0].AssetID != nil ||
		res.Damaged[1].Rel != "card/100TEST/TRUNC.DNG" || res.Damaged[1].AssetID == nil {
		t.Fatalf("damaged %+v", res.Damaged)
	}
	if len(res.Collisions) != 1 || res.Collisions[0].DestName != "CLASH-2.JPG" {
		t.Fatalf("collisions %+v", res.Collisions)
	}
	if res.DestFolderID == nil {
		t.Fatal("no dest_folder_id")
	}

	byName := map[string]catalog.Asset{}
	for _, a := range e.assets() {
		if a.ImportID == res.ImportID {
			byName[a.Name] = a
		}
	}
	if len(byName) != 10 {
		t.Fatalf("%d imported assets: %v", len(byName), keys(byName))
	}
	p1, j1 := byName["P001.DNG"], byName["P001.JPG"]
	if p1.Kind != "raw" || j1.Kind != "jpeg" || p1.StackID == 0 || p1.StackID != j1.StackID || !p1.StackTop || j1.StackTop {
		t.Errorf("stack: raw %+v jpeg %+v", p1, j1)
	}
	if p1.Model != "LEICA Q2" || p1.CapturedAt != "2026-01-02T03:04:05" || p1.CapturedOffset != "+09:00" || p1.ISO != 400 ||
		p1.Width != 64 || p1.Height != 48 || p1.EmbeddedWidth != 96 || p1.DevelopReason != "" || p1.Damaged {
		t.Errorf("raw metadata %+v", p1)
	}
	if j1.Model != "OKCAM" || j1.CapturedAt != "2026-03-04T05:06:07" || j1.Width != 120 || j1.DevelopReason != "jpeg" {
		t.Errorf("jpeg metadata %+v", j1)
	}
	tr := byName["TRUNC.DNG"]
	if !tr.Damaged || tr.DevelopReason != "damaged" || tr.WantTier != "working" {
		t.Errorf("truncated %+v", tr)
	}
	if tw := byName["TRUNC-2.DNG"]; tw.Damaged || tw.ID == 0 {
		t.Errorf("intact twin %+v", tw)
	}
	if v := byName["clip.MOV"]; v.Kind != "video" || v.DevelopReason != "video" || v.EmbeddedWidth != 0 {
		t.Errorf("video %+v", v)
	}
	if o := byName["notes.txt"]; o.Kind != "other" || o.DevelopReason != "other" {
		t.Errorf("other %+v", o)
	}
	for _, a := range byName {
		if a.Tier != "" || a.LocalState != "inbox" || a.SourcePath == "" || !strings.HasPrefix(a.SourcePath, e.src) {
			t.Errorf("%s: tier %q local %q source %q", a.Name, a.Tier, a.LocalState, a.SourcePath)
		}
		if p, ok := e.storer.calls[a.ID]; !ok || p != e.in.InboxPath(res.ImportID, a.SHA256, a.Name) {
			t.Errorf("%s: not handed off (%q)", a.Name, p)
		} else if b, err := os.ReadFile(p); err != nil || sha256Of(b) != a.SHA256 || int64(len(b)) != a.Size {
			t.Errorf("%s: inbox copy wrong: %v", a.Name, err)
		}
		d := e.assetDetail(a.ID)
		if !strings.HasPrefix(d.Folder, "Trip/card/10") {
			t.Errorf("%s in folder %q", a.Name, d.Folder)
		}
		// The key GET /img/thumb/{sha}/{rev} reads (libraryapi.getRendition): the asset's edit_rev.
		hasThumb := e.cache.Contains(cache.Thumbs, cache.Key{SHA: a.SHA(), Rev: a.EditRev}) &&
			e.cache.Contains(cache.Previews, cache.Key{SHA: a.SHA(), Rev: a.EditRev})
		wantThumb := a.Kind == "raw" || a.Kind == "jpeg"
		if hasThumb != wantThumb {
			t.Errorf("%s: thumbnail %v, want %v", a.Name, hasThumb, wantThumb)
		}
		if e.cache.Contains(cache.Embedded, cache.Key{SHA: a.SHA()}) != (a.Kind == "raw") {
			t.Errorf("%s: embedded entry", a.Name)
		}
	}
	// upright renditions: P002 has orientation 6, so its 96x64 preview is shown 64x96 with the
	// red corner of the stored top-left at the top-right.
	checkUpright := func(name string, w, h int, redX, redY float64) {
		a := byName[name]
		hd, err := e.cache.Get(cache.Previews, cache.Key{SHA: a.SHA()})
		if err != nil {
			t.Fatalf("%s: %v", name, err)
		}
		defer hd.Release()
		f, _ := hd.Open()
		defer f.Close()
		img, err := jpeg.Decode(f)
		if err != nil {
			t.Fatal(err)
		}
		if img.Bounds().Dx() != w || img.Bounds().Dy() != h {
			t.Errorf("%s preview %v, want %dx%d", name, img.Bounds(), w, h)
		}
		r, g, b, _ := img.At(int(redX*float64(w)), int(redY*float64(h))).RGBA()
		if r>>8 < 200 || g>>8 > 60 || b>>8 > 80 {
			t.Errorf("%s: no red marker at (%.2f,%.2f): %d %d %d", name, redX, redY, r>>8, g>>8, b>>8)
		}
	}
	checkUpright("P001.DNG", 96, 64, 0.1, 0.1)
	checkUpright("P002.DNG", 64, 96, 0.9, 0.1) // 6: rotate 90 clockwise
	checkUpright("Q001.JPG", 70, 50, 0.1, 0.9) // 8: rotate 90 counter-clockwise

	// the source tree is byte-for-byte and mtime-for-mtime unchanged
	if d := before.diff(snapshotTree(t, e.src)); len(d) > 0 {
		t.Fatalf("source changed:\n%s", strings.Join(d, "\n"))
	}
	// no leftovers: tmp is gone, every inbox file belongs to an asset
	if fileExists(filepath.Join(e.state, "inbox", res.ImportID, "tmp")) {
		t.Error("tmp left behind")
	}
	if n := len(e.inboxFiles(res.ImportID)); n != 10 {
		t.Errorf("%d inbox files, want 10", n)
	}

	// a second import of the same directory adds nothing, with or without hashing
	for _, mode := range []HashMode{HashNever, HashAlways} {
		s2 := e.scan("Trip", mode)
		sum := s2.Snapshot().Summary()
		if sum.Counts.New != 0 || sum.Counts.Collision != 0 || sum.Bytes.ToImport != 0 {
			t.Errorf("rescan (mode %d): %+v", mode, sum.Counts)
		}
		res2 := e.importAll(s2)
		if res2.Imported != 0 || len(res2.Failed) != 0 {
			t.Errorf("second import: %+v", res2)
		}
	}
	if n := len(e.assets()); n != 12 {
		t.Errorf("%d assets after re-import, want 12", n)
	}
	if ids, err := e.in.Pending(ctx); err != nil || len(ids) != 0 {
		t.Errorf("pending imports %v %v", ids, err)
	}
	if d := before.diff(snapshotTree(t, e.src)); len(d) > 0 {
		t.Fatalf("source changed:\n%s", strings.Join(d, "\n"))
	}
}

func TestExcludeAndCollisionChain(t *testing.T) {
	e := newEnv(t)
	for _, n := range []string{"a/x.bin", "a/ X.BIN", "a/x-2.bin", "b/y.bin", "b/sub/z.bin"} {
		e.write(n, []byte("content of "+n))
	}
	s := e.scan("D", HashAlways)
	names := map[string]string{}
	for _, it := range s.Items() {
		names[it.Rel] = it.DestName
	}
	// The leading space keeps both files distinct on case-insensitive volumes.
	// After cleaning, X.BIN sorts first and keeps its name, x-2.bin too, and x.bin
	// clashes (case-folded) with X.BIN, finds x-2.bin taken and gets x-3.bin.
	if names["a/ X.BIN"] != "X.BIN" || names["a/x.bin"] != "x-3.bin" || names["a/x-2.bin"] != "x-2.bin" {
		t.Errorf("names %v", names)
	}
	if _, err := e.in.Prepare(context.Background(), s, []string{"nope"}); err == nil {
		t.Error("unknown exclude accepted")
	}
	res := e.importAll(s, "b/", "a/x-2.bin")
	if res.Imported != 2 || res.Excluded != 3 {
		t.Fatalf("result %+v", res)
	}
	// with x-2.bin excluded the names are decided again: x.bin now gets x-2.bin
	got := map[string]bool{}
	for _, a := range e.assets() {
		got[a.Name] = true
	}
	if !got["X.BIN"] || !got["x-2.bin"] || len(got) != 2 {
		t.Errorf("assets %v", got)
	}
	if len(res.Collisions) != 1 || res.Collisions[0].Rel != "a/x.bin" || res.Collisions[0].DestName != "x-2.bin" {
		t.Errorf("collisions %+v", res.Collisions)
	}
}

func TestDestFolderRequiredForTopLevelFiles(t *testing.T) {
	e := newEnv(t)
	e.write("top.bin", []byte("x"))
	s := e.scan("", HashAlways)
	var pe *catalog.ParamError
	if _, err := e.in.Prepare(context.Background(), s, nil); !errors.As(err, &pe) || pe.Param != "dest_folder" {
		t.Fatalf("Prepare: %v", err)
	}
	e.write("sub/a.bin", []byte("y"))
	s = e.scan("", HashAlways)
	if _, err := e.in.Prepare(context.Background(), s, []string{"top.bin"}); err != nil {
		t.Fatalf("subfolder import to the top level: %v", err)
	}
}

func TestCheckSource(t *testing.T) {
	e := newEnv(t)
	if _, err := e.in.CheckSource("relative/path"); !errors.Is(err, ErrNotAbsolute) {
		t.Error(err)
	}
	if _, err := e.in.CheckSource(filepath.Join(e.root, "missing")); !errors.Is(err, os.ErrNotExist) {
		t.Error(err)
	}
	os.WriteFile(filepath.Join(e.root, "file"), nil, 0o644)
	if _, err := e.in.CheckSource(filepath.Join(e.root, "file")); !errors.Is(err, ErrNotDir) {
		t.Error(err)
	}
	if _, err := e.in.CheckSource(filepath.Join(e.state, "catalog")); !errors.Is(err, ErrSourceInLocal) {
		t.Error(err)
	}
	if _, err := e.in.CheckSource(e.cdir); !errors.Is(err, ErrSourceInLocal) {
		t.Error(err)
	}
	if r, err := e.in.CheckSource(e.src); err != nil || r != nil {
		t.Error(r, err)
	}
}
