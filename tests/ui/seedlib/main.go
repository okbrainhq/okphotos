// Command seedlib writes a small synthetic library into a daemon STATE directory, for the browser
// passes that need assets on the real daemon before the import endpoints (WP-C4) exist:
//
//	go run ./tests/ui/seedlib -state DIR [-assets 40] [-seed 1]
//
// It creates STATE/catalog/okphotos.db with a library id (what the first PUT /api/storage/roots
// leaves behind) and fills it with catalogtest.Generate: invented folders, names and metadata, no
// real photo. The daemon then opens it at start (C2), and Develop and export render every asset
// as the synthetic chart (develop.SyntheticSource) until real bases exist (WP-A4). Run it before
// the daemon starts; it refuses a STATE that already has a catalog. Used by tests/ui/export.smoke.mjs.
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
	assets := flag.Int("assets", 40, "number of synthetic assets")
	seed := flag.Uint64("seed", 1, "generator seed")
	flag.Parse()
	if err := run(*state, *assets, *seed); err != nil {
		fmt.Fprintln(os.Stderr, "seedlib:", err)
		os.Exit(1)
	}
}

func run(state string, assets int, seed uint64) error {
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
	if cerr := c.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return err
	}
	fmt.Printf("seedlib: %d assets in %d folders in %s\n", info.Assets, info.Folders, path)
	return nil
}
