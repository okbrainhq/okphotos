// Command seedlib writes a small synthetic library into a daemon STATE directory, for the browser
// passes that need assets on the real daemon before the import endpoints (WP-C4) exist:
//
//	go run ./tests/ui/seedlib -state DIR [-cache DIR] [-assets 40] [-seed 1]
//
// It creates STATE/catalog/okphotos.db with a library id (what the first PUT /api/storage/roots
// leaves behind) and fills it with catalogtest.Generate: invented folders, names and metadata, no
// real photo. The daemon then opens it at start (C2). Before real bases exist (WP-A4), Develop and
// export render every asset as the synthetic chart (develop.SyntheticSource); once the core
// reports decode and base they read the asset's original, so with -cache (the daemon's CACHE)
// every developable RAW asset also gets a synthetic DNG original in the SSD cache (dng.go). Run
// it before the daemon starts; it refuses a STATE that already has a catalog. Used by
// tests/ui/export.smoke.mjs.
//
//	go run ./tests/ui/seedlib -source DIR [-files 12] [-seed 1]
//
// writes an import source instead (tests/ui/journey.smoke.mjs): DIR/DCIM/100OKTST/ with -files
// synthetic DNGs (the developable chart of dng.go, each one different), one small JPEG, one
// empty DNG and one truncated DNG (the two damaged kinds of the import report). DIR must not
// exist yet or be empty. Nothing is derived from a real photo.
package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	"image"
	"image/color"
	"image/jpeg"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
	"okphotos/internal/server/libraryapi"
)

func main() {
	state := flag.String("state", "", "daemon STATE directory (created if missing)")
	cacheDir := flag.String("cache", "", "daemon CACHE directory: also write the originals of the developable assets")
	assets := flag.Int("assets", 40, "number of synthetic assets")
	seed := flag.Uint64("seed", 1, "generator seed")
	source := flag.String("source", "", "write an import source directory instead of a library")
	files := flag.Int("files", 12, "with -source: number of developable DNGs")
	flag.Parse()
	var err error
	if *source != "" {
		err = writeSource(*source, *files, int(*seed))
	} else {
		err = run(*state, *cacheDir, *assets, *seed)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "seedlib:", err)
		os.Exit(1)
	}
}

func run(state, cacheDir string, assets int, seed uint64) error {
	if state == "" || !filepath.IsAbs(state) {
		return fmt.Errorf("-state must be an absolute directory")
	}
	if assets < 1 || assets > 100000 {
		return fmt.Errorf("-assets must be 1 to 100000")
	}
	path := libraryapi.CatalogPath(state)
	if _, err := os.Stat(path); err == nil {
		return fmt.Errorf("%s exists: seed an empty STATE", path)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return err
	}
	c, err := catalog.Open(path, nil)
	if err != nil {
		return err
	}
	ctx := context.Background()
	id := make([]byte, 16)
	if _, err := rand.Read(id); err != nil {
		c.Close()
		return err
	}
	if err := c.SetSetting(ctx, catalog.SettingLibraryID, hex.EncodeToString(id)); err != nil {
		c.Close()
		return err
	}
	info, err := catalogtest.Generate(ctx, c, catalogtest.Options{Assets: assets, Seed: seed})
	originals := 0
	if err == nil && cacheDir != "" {
		originals, err = seedOriginals(ctx, c, cacheDir)
	}
	if cerr := c.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return err
	}
	fmt.Printf("seedlib: %d assets in %d folders in %s", info.Assets, info.Folders, path)
	if cacheDir != "" {
		fmt.Printf(", %d originals in %s", originals, cacheDir)
	}
	fmt.Println()
	return nil
}

// writeSource writes the import source of -source (see the package comment).
func writeSource(dir string, files, seed int) error {
	if !filepath.IsAbs(dir) {
		return fmt.Errorf("-source must be an absolute directory")
	}
	if files < 1 || files > 500 {
		return fmt.Errorf("-files must be 1 to 500")
	}
	if ents, err := os.ReadDir(dir); err == nil && len(ents) > 0 {
		return fmt.Errorf("%s is not empty", dir)
	}
	sub := filepath.Join(dir, "DCIM", "100OKTST")
	if err := os.MkdirAll(sub, 0o755); err != nil {
		return err
	}
	var dng []byte
	for i := 1; i <= files; i++ {
		dng = chartDNG(seed*1000 + i)
		if err := os.WriteFile(filepath.Join(sub, fmt.Sprintf("OKT_%04d.DNG", i)), dng, 0o644); err != nil {
			return err
		}
	}
	// Damaged: an empty file and one cut in the middle of its pixel data.
	if err := os.WriteFile(filepath.Join(sub, fmt.Sprintf("OKT_%04d.DNG", files+1)), nil, 0o644); err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(sub, fmt.Sprintf("OKT_%04d.DNG", files+2)), dng[:len(dng)/2], 0o644); err != nil {
		return err
	}
	// A JPEG (not developable): imported, shown, skipped by Develop.
	img := image.NewRGBA(image.Rect(0, 0, 480, 320))
	for y := 0; y < 320; y++ {
		for x := 0; x < 480; x++ {
			img.Set(x, y, color.RGBA{uint8(x * 255 / 479), uint8(y * 255 / 319), uint8((seed * 40) % 256), 255})
		}
	}
	f, err := os.Create(filepath.Join(sub, fmt.Sprintf("OKT_%04d.JPG", files+3)))
	if err != nil {
		return err
	}
	if err := jpeg.Encode(f, img, &jpeg.Options{Quality: 85}); err != nil {
		f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	fmt.Printf("seedlib: source %s: %d DNG, 2 damaged, 1 JPEG\n", sub, files)
	return nil
}
