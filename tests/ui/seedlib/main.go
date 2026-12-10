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
package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
	"okphotos/internal/server/libraryapi"
)

func main() {
	state := flag.String("state", "", "daemon STATE directory (created if missing)")
	cacheDir := flag.String("cache", "", "daemon CACHE directory: also write the originals of the developable assets")
	assets := flag.Int("assets", 40, "number of synthetic assets")
	seed := flag.Uint64("seed", 1, "generator seed")
	flag.Parse()
	if err := run(*state, *cacheDir, *assets, *seed); err != nil {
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
