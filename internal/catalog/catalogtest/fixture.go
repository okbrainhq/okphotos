// Package catalogtest builds deterministic synthetic catalogs for tests and benchmarks (WP-B1;
// reused by C2 and D2). Every name and every piece of metadata is invented: no real photo,
// folder or file name appears.
package catalogtest

import (
	"context"
	"crypto/sha256"
	"encoding/binary"
	"fmt"
	"math/rand/v2"
	"path/filepath"
	"testing"
	"time"

	"okphotos/internal/catalog"
)

// Options for Generate. The zero value makes the standard 100,000-asset library with seed 1.
type Options struct {
	Assets int    // number of assets (default 100,000)
	Seed   uint64 // the same seed and count always give the same catalog
}

// Info summarises what Generate wrote, for assertions.
type Info struct {
	Assets      int
	Folders     int
	Keywords    []int64
	Collections []int64
	Stacks      int // RAW+JPEG pairs
	Models      []string
	Lenses      []string
}

// Synthetic camera bodies and lenses. Each body has its own lens set; "" is "no lens data".
var bodies = []struct {
	make, model string
	lenses      []string
	kindRaw     string // extension of its RAW files
	prefix      string
	isos        []int
	focal       []float64
	aperture    []float64
}{
	{"OKCAM WORKS", "OKCAM Q1", []string{"FIXED 28/1.7"}, "DNG", "Q1", []int{100, 200, 400, 800, 1600, 3200, 6400}, []float64{28}, []float64{1.7, 2.8, 4, 5.6, 8}},
	{"NORDLICHT", "NL-7C2", []string{"NL 35/1.8", "NL 85/1.8", "NL 24-70/4", ""}, "ARW", "NL7", []int{100, 125, 200, 400, 640, 800, 1600, 3200, 6400, 12800}, []float64{24, 35, 50, 70, 85}, []float64{1.8, 2, 2.8, 4, 5.6, 8, 11}},
	{"NORDLICHT", "NL-7M4", []string{"NL 20/2.8", "NL 50/1.4", "NL 70-200/4", ""}, "ARW", "NM4", []int{100, 200, 400, 800, 1600, 3200}, []float64{20, 50, 70, 105, 135, 200}, []float64{1.4, 2.8, 4, 5.6, 8}},
	{"NORDLICHT", "NL-RX7", []string{"ZOOM 24-200 F2.8-4.5"}, "ARW", "RX", []int{125, 200, 400, 800, 1600, 3200, 6400}, []float64{9, 12.5, 24.4, 56.7, 72}, []float64{2.8, 3.5, 4, 4.5}},
	{"PHONECO", "PocketPhone 12", []string{"back camera 4.2mm f/1.6"}, "", "PP", []int{32, 50, 64, 100, 250, 800}, []float64{4.2}, []float64{1.6}},
}

var places = []string{"Harbour", "Market", "Ridge", "Old Town", "Lakeside", "Station", "Gardens", "Coast",
	"Forest Walk", "Bridge", "Festival", "Rooftops", "Valley", "Island", "Museum", "Night Streets"}

var keywordNames = []string{"street", "portrait", "landscape", "night", "family", "food", "architecture",
	"rain", "snow", "sunset", "boats", "birds", "market", "trains", "bridges", "reflections", "people",
	"color", "monochrome", "detail", "wide", "tele", "macro", "travel", "home", "friends", "festival",
	"water", "mountains", "city", "village", "temple", "garden", "flowers", "dogs", "cats", "cars",
	"signs", "windows", "doors", "light", "shadow", "fog", "beach", "forest", "desert", "river", "lake", "sky", "stars"}

// Generate fills an empty catalog with a deterministic synthetic library.
//
// Distribution (approximate, per asset): 10 years of folders "YYYY/YYYY-MM Place[/dayN]" with
// 50-600 assets each; 75 % RAW, 22 % JPEG (about a third of RAWs have a JPEG twin stacked under
// them), 1.5 % video, 1.5 % other; 1 % no capture time; ratings 70 % none then 1-5 stars;
// flags 14 % pick, 4 % reject; labels 6 %; 0.2 % damaged; 6 % edited; 0.4 % trashed; tiers
// 2 % inbox, ~85 % working, the rest picked; some desired-state differences (planned promotes,
// demotes, moves, sidecar writes) and live ops; 50 keywords on ~20 % of the assets; 10
// collections.
func Generate(ctx context.Context, c *catalog.Catalog, opt Options) (Info, error) {
	if opt.Assets <= 0 {
		opt.Assets = 100_000
	}
	if opt.Seed == 0 {
		opt.Seed = 1
	}
	rng := rand.New(rand.NewPCG(opt.Seed, opt.Seed^0x9e3779b97f4a7c15))
	info := Info{Assets: opt.Assets}
	seen := map[string]bool{}
	for _, b := range bodies {
		if !seen[b.model] {
			seen[b.model] = true
			info.Models = append(info.Models, b.model)
		}
		for _, l := range b.lenses {
			if !seen["lens:"+l] {
				seen["lens:"+l] = true
				info.Lenses = append(info.Lenses, l)
			}
		}
	}
	base := time.Date(2026, 12, 10, 8, 0, 0, 0, time.UTC)
	err := c.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		n := 0
		seq := 0
		year := 2016
		month := 1
		for n < opt.Assets {
			// one event folder
			place := places[rng.IntN(len(places))]
			path := fmt.Sprintf("%d/%d-%02d %s %d", year, year, month, place, seq%97)
			seq++
			days := 1
			if rng.IntN(3) == 0 {
				days = 2 + rng.IntN(3)
			}
			body := bodies[rng.IntN(len(bodies))]
			shotStart := time.Date(year, time.Month(month), 1+rng.IntN(25), 7+rng.IntN(5), rng.IntN(60), 0, 0, time.UTC)
			for d := 1; d <= days && n < opt.Assets; d++ {
				fpath := path
				if days > 1 {
					fpath = fmt.Sprintf("%s/day%d", path, d)
				}
				folder, err := tx.EnsureFolderPath(fpath)
				if err != nil {
					return err
				}
				info.Folders++
				count := 50 + rng.IntN(550)
				t := shotStart.Add(time.Duration(d-1) * 24 * time.Hour)
				importedAt := base.Add(-time.Duration(opt.Assets-n) * 7 * time.Second)
				for i := 0; i < count && n < opt.Assets; i++ {
					t = t.Add(time.Duration(5+rng.IntN(120)) * time.Second)
					num := 1000 + seq*700 + i
					kind := "raw"
					ext := body.kindRaw
					switch r := rng.IntN(1000); {
					case ext == "" || r < 220:
						kind, ext = "jpeg", "JPG"
					case r < 235:
						kind, ext = "video", "MP4"
					case r < 250:
						kind, ext = "other", "TIF"
					}
					name := fmt.Sprintf("%s_%05d.%s", body.prefix, num%100000, ext)
					id, err := insert(tx, rng, &info, folder, name, kind, body.make, body.model, pick(rng, body.lenses),
						pickInt(rng, body.isos), pickF(rng, body.focal), pickF(rng, body.aperture), t, importedAt, n)
					if err != nil {
						return err
					}
					n++
					// A third of the RAW files get a JPEG twin stacked under them.
					if kind == "raw" && n < opt.Assets && rng.IntN(3) == 0 {
						twin := fmt.Sprintf("%s_%05d.JPG", body.prefix, num%100000)
						jid, err := insert(tx, rng, &info, folder, twin, "jpeg", body.make, body.model, "", 0, 0, 0, t, importedAt, n)
						if err != nil {
							return err
						}
						n++
						if err := tx.SetStack(id, jid); err != nil {
							return err
						}
						// keep the pair's marks together, as SetMarks with_stack does
						if err := conn.Exec(`UPDATE assets SET rating = s.rating, flag = s.flag, label = s.label,
							want_tier = CASE WHEN s.flag = 'pick' AND assets.damaged = 0 THEN 'picked' ELSE 'working' END
							FROM (SELECT rating, flag, label FROM assets WHERE id = ?) s WHERE assets.id = ?`, id, jid); err != nil {
							return err
						}
						info.Stacks++
					}
				}
			}
			month++
			if month > 12 {
				month = 1
				year++
				if year > 2026 {
					year = 2016
				}
			}
		}
		// keywords and collections
		for _, k := range keywordNames {
			if err := conn.Exec("INSERT INTO keywords(name, name_fold, created_at) VALUES(?,?,?)", k, catalog.Fold(k), catalog.FormatTime(base)); err != nil {
				return err
			}
			info.Keywords = append(info.Keywords, conn.LastInsertRowID())
		}
		for i := 0; i < 10; i++ {
			name := fmt.Sprintf("Collection %02d", i+1)
			if err := conn.Exec("INSERT INTO collections(name, name_fold, created_at, updated_at) VALUES(?,?,?,?)", name, catalog.Fold(name), catalog.FormatTime(base), catalog.FormatTime(base)); err != nil {
				return err
			}
			info.Collections = append(info.Collections, conn.LastInsertRowID())
		}
		maxID, err := conn.QueryInt64("SELECT max(id) FROM assets")
		if err != nil {
			return err
		}
		for id := int64(1); id <= maxID; id++ {
			if rng.IntN(5) == 0 {
				for k := 0; k < 1+rng.IntN(3); k++ {
					// skewed: low keyword ids are much more common
					kw := info.Keywords[int(float64(len(info.Keywords))*rng.Float64()*rng.Float64())]
					if err := conn.Exec("INSERT OR IGNORE INTO asset_keywords(keyword_id, asset_id) VALUES(?,?)", kw, id); err != nil {
						return err
					}
				}
			}
			if rng.IntN(25) == 0 {
				col := info.Collections[rng.IntN(len(info.Collections))]
				if err := conn.Exec("INSERT OR IGNORE INTO collection_assets(collection_id, asset_id, added_at) VALUES(?,?,?)", col, id, catalog.FormatTime(base)); err != nil {
					return err
				}
			}
		}
		// live and finished storage operations
		batchAt := catalog.FormatTime(base)
		if err := conn.Exec("INSERT INTO batches(plan_id, kinds, created_at, applied_at) VALUES('p_fixture', '[\"promote\"]', ?, ?)", batchAt, batchAt); err != nil {
			return err
		}
		batch := conn.LastInsertRowID()
		states := []string{"queued", "running", "retrying", "blocked", "done", "done", "done", "failed", "skipped"}
		for i := 0; i < 600; i++ {
			id := 1 + rng.Int64N(maxID)
			st := states[rng.IntN(len(states))]
			if err := conn.Exec(`INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, created_at, updated_at)
				SELECT ?, 'sidecar_put', id, NULL, NULL, CASE WHEN tier = '' THEN 'working' ELSE tier END, want_path || '.okp', 'build', ?, ?, ? FROM assets WHERE id = ?`,
				batch, st, batchAt, batchAt, id); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return info, err
	}
	return info, c.Analyze(ctx)
}

func pick(rng *rand.Rand, l []string) string     { return l[rng.IntN(len(l))] }
func pickInt(rng *rand.Rand, l []int) int        { return l[rng.IntN(len(l))] }
func pickF(rng *rand.Rand, l []float64) float64  { return l[rng.IntN(len(l))] }
func chance(rng *rand.Rand, perMille int) bool   { return rng.IntN(1000) < perMille }
func weighted(rng *rand.Rand, weights []int) int { return weightedIdx(rng, weights) }

func weightedIdx(rng *rand.Rand, weights []int) int {
	total := 0
	for _, w := range weights {
		total += w
	}
	r := rng.IntN(total)
	for i, w := range weights {
		if r < w {
			return i
		}
		r -= w
	}
	return len(weights) - 1
}

func insert(tx *catalog.Tx, rng *rand.Rand, info *Info, folder catalog.Folder, name, kind, mk, model, lens string,
	iso int, focal, aperture float64, t, importedAt time.Time, n int) (int64, error) {
	var sum [8]byte
	binary.BigEndian.PutUint64(sum[:], uint64(n)+1)
	sha := sha256.Sum256(append([]byte("okphotos-fixture-"), sum[:]...))
	a := catalog.NewAsset{
		SHA256:      sha,
		Size:        int64(8_000_000 + rng.IntN(80_000_000)),
		Kind:        kind,
		FolderID:    folder.ID,
		Name:        name,
		ImportedAt:  importedAt,
		Make:        mk,
		Model:       model,
		Lens:        lens,
		ISO:         iso,
		Focal:       focal,
		Aperture:    aperture,
		Shutter:     1 / float64(30+rng.IntN(2000)),
		Width:       6000,
		Height:      4000,
		Orientation: []int{1, 1, 1, 1, 6, 8}[rng.IntN(6)],
		SourcePath:  "/media/card/DCIM/" + name,
		ImportID:    fmt.Sprintf("i_%05d", n/2000+1),
	}
	if !chance(rng, 10) {
		a.CapturedAt = t.Format(catalog.CapturedLayout)
		a.CapturedOffset = "+01:00"
	}
	if kind == "video" || kind == "other" {
		a.ISO, a.Focal, a.Aperture = 0, 0, 0
		a.DevelopReason = kind
	}
	if kind == "jpeg" {
		a.DevelopReason = "jpeg"
	}
	if kind == "raw" {
		a.EmbeddedWidth, a.EmbeddedHeight = 1616, 1080
	}
	a.Damaged = chance(rng, 2)
	if a.Damaged {
		a.DevelopReason = "damaged"
	}
	a.Rating = weighted(rng, []int{700, 60, 70, 90, 55, 25})
	switch r := rng.IntN(1000); {
	case a.Rating > 0 && r < 900:
		a.Flag = "pick"
	case r < 60:
		a.Flag = "pick"
	case r < 100:
		a.Flag = "reject"
	default:
		a.Flag = "none"
	}
	if chance(rng, 60) {
		a.Label = catalog.Labels[1+rng.IntN(5)]
	}
	if chance(rng, 60) {
		a.EditJSON = []byte(fmt.Sprintf(`{"v":1,"exposure":%.2f}`, rng.Float64()*2-1))
		a.EditRev = int64(1 + rng.IntN(5))
	}
	a.MetaRev = int64(rng.IntN(4))
	if a.Rating > 0 || a.Flag != "none" || a.Label != "" {
		a.MetaRev += 2
	}
	a.SidecarRevStored = a.MetaRev
	want := "working"
	if a.Flag == "pick" && !a.Damaged {
		want = "picked"
	}
	switch r := rng.IntN(1000); {
	case r < 20:
		// still in the inbox: tier '' (store pending)
	case r < 40:
		a.Tier = "working" // planned promote or nothing
	default:
		a.Tier = want
		if r < 50 {
			a.SidecarRevStored = 0 // sidecar write planned
		}
	}
	if a.Tier != "" {
		a.StoredPath = folder.Path + "/" + name
		if chance(rng, 5) {
			a.StoredPath = "old/" + name // planned move
		}
		a.StoredVerifiedAt = importedAt.Add(time.Minute)
		a.LocalState = []string{"cached", "none", "none"}[rng.IntN(3)]
	}
	id, err := tx.InsertAsset(a)
	if err != nil {
		return 0, err
	}
	if chance(rng, 4) {
		if err := tx.Conn().Exec("UPDATE assets SET trashed_at = ? WHERE id = ?", catalog.FormatTime(importedAt.Add(time.Hour)), id); err != nil {
			return 0, err
		}
	}
	return id, nil
}

// New creates a catalog in tb.TempDir() and fills it with Generate.
func New(tb testing.TB, opt Options) (*catalog.Catalog, Info) {
	tb.Helper()
	c, err := catalog.Open(filepath.Join(tb.TempDir(), "catalog", "okphotos.db"), nil)
	if err != nil {
		tb.Fatal(err)
	}
	tb.Cleanup(func() { c.Close() })
	info, err := Generate(context.Background(), c, opt)
	if err != nil {
		tb.Fatal(err)
	}
	return c, info
}
