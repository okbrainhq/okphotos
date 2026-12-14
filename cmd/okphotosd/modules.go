package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sync"
	"syscall"

	"okphotos/internal/backup"
	"okphotos/internal/cache"
	"okphotos/internal/develop"
	"okphotos/internal/fsx"
	"okphotos/internal/imaging"
	"okphotos/internal/ingest"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/server/storageapi"
)

// Test hooks: a test daemon (main_test.go re-executes the test binary) opens its roots with
// fault injection from the environment (fsx.OpenFromEnv) and may wrap the import hand-off.
var (
	openVolume  func(fsx.Config) (fsx.Volume, error)
	storageOpts func(*storageapi.Options)
	developOpts func(*develop.Options)
)

// registerModules installs the handlers of the API work packages on the server, replacing the
// 501 placeholders of docs/API.md section 12, in this order (shutdown runs their hooks in the
// reverse order: Develop's sessions, then the storage side, then the catalog):
//
//  1. the SSD cache (shared by every package that reads or fills it);
//  2. backup.Recover: a restore that a crash interrupted is completed or undone, before the
//     catalog is opened (B6);
//  3. C2: the catalog (STATE/catalog/okphotos.db, opened and migrated when it exists) and the
//     library endpoints;
//  4. C4: the storage side (roots, engine with its recovery, import with the resume of
//     interrupted imports and rendered previews (renderer), backup with its scheduler, B7's reconciler per library session with
//     its nightly deep verify, the quick verify of a restore whose reconcile did not complete)
//     and the storage, import, backup and settings endpoints; the plan source and the status
//     hook of C2;
//  5. C3: Develop, with the originals from the SSD cache (fetched from their root through C4)
//     once the core builds real bases, the synthetic chart before.
func registerModules(srv *server.Server) error {
	caps := srv.Settings().Get().Settings.Cache
	ssd, err := cache.Open(cache.Config{Dir: srv.CacheDir(), TempDir: srv.TempDir, Caps: map[cache.Kind]int64{
		cache.Originals: caps.OriginalsCapBytes, cache.Previews: caps.PreviewsCapBytes,
		cache.Embedded: caps.EmbeddedCapBytes, cache.Proxies: caps.ProxiesCapBytes,
	}})
	if err != nil {
		return err
	}

	did, err := backup.Recover(srv.StateDir(), srv.Settings(), nil)
	if err != nil {
		return fmt.Errorf("restore recovery: %w", err)
	}
	if did != "" {
		srv.Logger().Printf("%s", did)
	}

	lib, err := libraryapi.OpenLibrary(srv.StateDir(), nil)
	if err != nil {
		return err
	}
	library := libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd})

	ctl := findCtl()
	if ctl == "" {
		srv.Logger().Printf("okphotoctl not found (set OKPHOTOS_CTL): imported RAW and TIFF files get no metadata or preview")
	}
	opt := storageapi.Options{Library: lib, API: library, Cache: ssd, Ctl: ctl, OpenVolume: openVolume,
		Render: renderer(ctl, srv.TempDir), Reconcile: newReconcileSeam(srv)}
	if storageOpts != nil {
		storageOpts(&opt)
	}
	st, err := storageapi.Register(srv, opt)
	if err != nil {
		return err
	}

	user := os.FileMode(startUmask()) & os.ModePerm
	dopt := develop.Options{
		Catalog:      lib.Use,
		EditsChanged: library.PlanChanged,
		OnEditsSaved: func(ids []int64) { st.SchedulePreviews(ids...) },
		Source:       developSource(ssd, st),
		Proxies:      developProxies(ssd),
		// Exports are the user's files outside the library: the permissions of their umask.
		ExportFileMode: 0o666 &^ user,
		ExportDirMode:  0o777 &^ user,
	}
	if developOpts != nil {
		developOpts(&dopt)
	}
	dev := develop.Register(srv, dopt)
	if realBases() {
		st.SetRenditionFallback(develop.Renditions{Module: dev, Cache: ssd})
	}
	library.SetRenditions(st.Renditions())
	srv.OnShutdown(st.ClosePreviews)
	return nil
}

// startUmask sets the daemon's umask to 077 (the state, cache and library stay private to the
// user) and returns the umask the process was started with, which export destinations get. It
// sets it once per process: run may be called more than once in tests.
var startUmask = sync.OnceValue(func() int { return syscall.Umask(0o077) })

// developSource decides from what the core reports (the capability list of GET /api/status):
// with real RAW decoding and base building (WP-A2, WP-A4) Develop opens the asset's original from
// the SSD cache, fetched from its tier root on a miss (503 root_offline when that root is not
// online); before that, every asset develops as the synthetic chart.
func developSource(ssd *cache.Cache, st *storageapi.Service) develop.Source {
	if realBases() {
		return develop.CacheSource{Cache: ssd, Fetch: st.FetchOriginal, Inbox: st.InboxOriginal, Online: st.OriginalOnline}
	}
	return develop.SyntheticSource{}
}

// developProxies is the cache Develop keeps proxies in (CACHE/proxies, WP-E3): only with real
// bases, since a proxy is a base of a RAW file.
func developProxies(ssd *cache.Cache) *cache.Cache {
	if realBases() {
		return ssd
	}
	return nil
}

// renderer is the rendered-preview hook of import, add in place and the catalog rebuild
// (ingest.Config.Render, PLAN row B5): okphotoctl render in a child process, once the core
// decodes RAW files and builds bases (WP-A4). A RAW whose embedded JPEG is smaller than the
// preview (the RX100 VII embeds 1616 x 1080) then gets a 2048 px preview made from the raw data.
func renderer(ctl string, tempDir func() string) ingest.RenderFunc {
	if ctl == "" || !realBases() {
		return nil
	}
	return ingest.CtlRenderWithTempDir(ctl, 0, tempDir)
}

// realBases reports whether the core decodes RAW files and builds bases from them.
func realBases() bool {
	return imaging.HasCapability(imaging.CapDecode) && imaging.HasCapability(imaging.CapBase)
}

// findCtl locates okphotoctl, which runs the first decode of each imported RAW and TIFF file in
// a child process: $OKPHOTOS_CTL, then beside the daemon's executable, then $PATH. Without it,
// those files import without metadata and preview (logged).
func findCtl() string {
	if p := os.Getenv("OKPHOTOS_CTL"); p != "" {
		return p
	}
	if exe, err := os.Executable(); err == nil {
		p := filepath.Join(filepath.Dir(exe), "okphotoctl")
		if st, err := os.Stat(p); err == nil && st.Mode().IsRegular() {
			return p
		}
	}
	if p, err := exec.LookPath("okphotoctl"); err == nil {
		return p
	}
	return ""
}
