package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"os/signal"
	"sync"
	"syscall"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/ingest"
	"okphotos/internal/reconcile"
	"okphotos/internal/server/config"
	"okphotos/internal/server/libraryapi"
	"okphotos/internal/server/storageapi"
)

// exitRefused: rebuild-catalog found a catalog and was not told to replace it.
const exitRefused = 4

// runRebuildCatalog is `okphotosd rebuild-catalog`: the catalog rebuild of PLAN 6.10 with the
// daemon stopped, for a library whose catalog is lost (docs/API.md 8.8 is the same through
// HTTP). It takes STATE's lock (a running daemon makes it exit 3), reads every original and
// sidecar of the working and picked roots once (nothing on a root is written), builds the
// candidate in STATE/catalog/rebuild/, prints the report (--json: as JSON on stdout) and then
// installs it as STATE/catalog/okphotos.db. With --dry-run the candidate is removed instead. An
// existing catalog is never replaced without --replace (exit 4, before anything is read); with
// it the previous catalog is kept beside the new one as okphotos.db.replaced-<time>. The roots
// default to config.json's; the paths used are written to config.json on install. SIGINT or
// SIGTERM stops the rebuild and removes the candidate; a SIGKILL leaves an unfinished candidate
// that is never installed and that the next rebuild removes.
func runRebuildCatalog(args []string, stdout, stderr io.Writer, sigs <-chan os.Signal) int {
	fs := flag.NewFlagSet("okphotosd rebuild-catalog", flag.ContinueOnError)
	fs.SetOutput(stderr)
	state := fs.String("state", "", "state directory (default "+config.DefaultStateDir()+")")
	cacheFlag := fs.String("cache", "", "cache directory (default "+config.DefaultCacheDir()+")")
	working := fs.String("working", "", "working root (default: config.json's)")
	picked := fs.String("picked", "", "picked root (default: config.json's)")
	dryRun := fs.Bool("dry-run", false, "build and report, then remove the candidate; change nothing")
	replace := fs.Bool("replace", false, "replace an existing catalog (it is kept beside the new one)")
	asJSON := fs.Bool("json", false, "print the report as JSON on stdout")
	if err := fs.Parse(args); err != nil {
		return exitUsage
	}
	fail := func(code int, format string, a ...any) int {
		fmt.Fprintf(stderr, "okphotosd rebuild-catalog: "+format+"\n", a...)
		return code
	}
	if fs.NArg() > 0 {
		return fail(exitUsage, "unexpected argument %q", fs.Arg(0))
	}
	if *state == "" {
		*state = config.DefaultStateDir()
	}
	if *cacheFlag == "" {
		*cacheFlag = config.DefaultCacheDir()
	}
	startUmask()
	stateDir, err := config.PrepareDir(*state)
	if err != nil {
		return fail(exitFail, "state directory: %v", err)
	}
	cacheDir, err := config.PrepareDir(*cacheFlag)
	if err != nil {
		return fail(exitFail, "cache directory: %v", err)
	}
	if err := config.ValidateDirs(stateDir, cacheDir); err != nil {
		return fail(exitFail, "%v", err)
	}
	lock, err := config.Lock(stateDir)
	if errors.Is(err, config.ErrLocked) {
		return fail(exitLocked, "%v (stop the daemon, or use POST /api/storage/rebuild)", err)
	}
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	defer lock.Release()
	settings, err := config.Open(stateDir, cacheDir)
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	// A restore that a crash interrupted is finished (or undone) first, as the daemon would at
	// its next start: it must not later overwrite the rebuilt catalog.
	if did, err := backup.Recover(stateDir, settings, nil); err != nil {
		return fail(exitFail, "restore recovery: %v", err)
	} else if did != "" {
		fmt.Fprintln(stderr, "okphotosd rebuild-catalog:", did)
	}
	f := settings.Get()
	paths := map[fsx.Role]string{fsx.RoleWorking: *working, fsx.RolePicked: *picked}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		if paths[role] == "" {
			paths[role] = f.Roots.Get(string(role))
		}
		if paths[role] == "" {
			return fail(exitUsage, "no %s root in config.json: give --%s DIR", role, role)
		}
	}
	catPath := libraryapi.CatalogPath(stateDir)
	_, statErr := os.Stat(catPath)
	exists := statErr == nil
	if exists && !*dryRun && !*replace {
		return fail(exitRefused, "a catalog exists at %s: add --replace to replace it (it is kept beside the new one), or --dry-run", catPath)
	}
	vols, libID, herr := storageapi.OpenTierRoots(openVolume, paths, "", stateDir, cacheDir)
	if herr != nil {
		return fail(exitFail, "%s: %s", herr.Code, herr.Message)
	}
	tempDir := config.DefaultTempDir(cacheDir)
	if env := os.Getenv(config.EnvTempDir); env != "" {
		if prepared, perr := config.PrepareDir(env); perr == nil && config.CheckTempDir(prepared) == nil {
			tempDir = prepared
		}
	} else if f.TempDir != nil && config.CheckTempDir(*f.TempDir) == nil {
		tempDir = *f.TempDir
	}
	getTemp := func() string { return tempDir }
	caps := f.Settings.Cache
	ssd, err := cache.Open(cache.Config{Dir: cacheDir, TempDir: getTemp, Caps: map[cache.Kind]int64{
		cache.Originals: caps.OriginalsCapBytes, cache.Previews: caps.PreviewsCapBytes,
		cache.Embedded: caps.EmbeddedCapBytes, cache.Proxies: caps.ProxiesCapBytes,
	}})
	if err != nil {
		return fail(exitFail, "cache: %v", err)
	}
	ctl := findCtl()
	if ctl == "" {
		fmt.Fprintln(stderr, "okphotosd rebuild-catalog: okphotoctl not found (set OKPHOTOS_CTL): RAW and TIFF files get no metadata or preview")
	}
	desc, err := ingest.NewDescriber(ingest.Config{Cache: ssd, StateDir: stateDir, Ctl: ctl, Render: renderer(ctl, getTemp), TempDir: getTemp})
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	catSettings, err := storageapi.CatalogSettings(f, paths[fsx.RoleWorking], paths[fsx.RolePicked])
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	catSettings["library_id"] = libID
	if err := storageapi.ResetRebuildDir(stateDir); err != nil {
		return fail(exitFail, "%v", err)
	}
	cleanup := func() { os.RemoveAll(storageapi.RebuildDir(stateDir)) }

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if sigs == nil {
		ch := make(chan os.Signal, 2)
		signal.Notify(ch, syscall.SIGINT, syscall.SIGTERM)
		defer signal.Stop(ch)
		sigs = ch
	}
	go func() {
		select {
		case <-sigs:
			cancel()
		case <-ctx.Done():
		}
	}()
	logger := log.New(stderr, "okphotosd rebuild-catalog: ", log.LstdFlags)
	env := storageapi.RebuildEnv{Working: vols[fsx.RoleWorking], Picked: vols[fsx.RolePicked], Cache: ssd,
		Candidate: storageapi.RebuildCandidate(stateDir), Settings: catSettings,
		Describe: func(ctx context.Context, p, name string, sha [32]byte, size int64) (catalog.NewAsset, error) {
			d, err := desc.Describe(ctx, p, name, sha, size, nil)
			return d.Asset, err
		}}
	fmt.Fprintf(stderr, "okphotosd rebuild-catalog: library %s, working %s, picked %s\n", libID, paths[fsx.RoleWorking], paths[fsx.RolePicked])
	rep, err := reconcile.Rebuild(ctx, rebuildConfig(env, logger.Printf), &cliProgress{w: stderr})
	if err != nil {
		cleanup()
		if ctx.Err() != nil {
			return fail(exitFail, "interrupted; nothing was changed")
		}
		return fail(exitFail, "%v; nothing was changed", err)
	}
	meta := storageapi.RebuildMeta{LibraryID: libID, Working: paths[fsx.RoleWorking], Picked: paths[fsx.RolePicked], BuiltAt: time.Now().UTC()}
	if *asJSON {
		out, err := storageapi.RebuildResult(rep, meta)
		if err != nil {
			cleanup()
			return fail(exitFail, "%v", err)
		}
		delete(out, "rebuild_id")
		out["installed"] = !*dryRun
		enc := json.NewEncoder(stdout)
		enc.SetIndent("", "  ")
		enc.Encode(out)
	} else {
		printRebuildReport(stdout, rep)
	}
	if *dryRun {
		cleanup()
		fmt.Fprintln(stderr, "okphotosd rebuild-catalog: dry run: the candidate was removed; nothing was changed")
		return exitOK
	}
	replaced, err := reconcile.InstallCandidate(catPath, env.Candidate, time.Now())
	if err != nil {
		return fail(exitFail, "installing the candidate: %v (run the rebuild again)", err)
	}
	cleanup()
	if _, err := settings.Update(func(f *config.File) error {
		f.Roots.Set("working", paths[fsx.RoleWorking])
		f.Roots.Set("picked", paths[fsx.RolePicked])
		return nil
	}); err != nil {
		fmt.Fprintf(stderr, "okphotosd rebuild-catalog: writing the root paths into config.json: %v\n", err)
	}
	if replaced != "" {
		fmt.Fprintf(stderr, "okphotosd rebuild-catalog: the previous catalog is kept as %s\n", replaced)
	}
	fmt.Fprintf(stderr, "okphotosd rebuild-catalog: installed %s (%d photos); start the daemon, then review the plan and run a verify\n", catPath, rep.Assets)
	return exitOK
}

// cliProgress prints the rebuild's progress to stderr, at most every two seconds.
type cliProgress struct {
	mu   sync.Mutex
	w    io.Writer
	last time.Time
}

func (p *cliProgress) SetUnit(string) {}
func (p *cliProgress) Progress(done, total int64, _ string) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if time.Since(p.last) < 2*time.Second && done < total {
		return
	}
	p.last = time.Now()
	fmt.Fprintf(p.w, "okphotosd rebuild-catalog: %d / %d steps (each original is read, then catalogued)\n", done, total)
}
func (p *cliProgress) Infof(format string, a ...any) {
	fmt.Fprintf(p.w, "okphotosd rebuild-catalog: "+format+"\n", a...)
}
func (p *cliProgress) Warnf(format string, a ...any) {
	fmt.Fprintf(p.w, "okphotosd rebuild-catalog: warning: "+format+"\n", a...)
}

// printRebuildReport writes the report for a person.
func printRebuildReport(w io.Writer, r *reconcile.RebuildReport) {
	fmt.Fprintf(w, "Rebuilt catalog of library %s\n", r.LibraryID)
	fmt.Fprintf(w, "  photos %d (working %d, picked %d), folders %d, stacks %d, edited %d, from sidecars %d\n",
		r.Assets, r.ByTier["working"], r.ByTier["picked"], r.Folders, r.Stacks, r.Edited, r.SidecarsUsed)
	list := func(title string, fs []reconcile.RebuildFile) {
		if len(fs) == 0 {
			return
		}
		fmt.Fprintf(w, "  %s (%d):\n", title, len(fs))
		for _, f := range fs {
			fmt.Fprintf(w, "    %s:%s  %s\n", f.Root, f.Path, f.Reason)
		}
	}
	list("without a usable sidecar (no marks or edit)", r.NoSidecar)
	list("damaged", r.Damaged)
	list("duplicate copies, left on the root for verify", r.Duplicates)
	list("renamed", r.Renamed)
	list("not catalogued", r.Failed)
	fmt.Fprintln(w, "A rebuild cannot recover:")
	for _, s := range r.NotRecovered {
		fmt.Fprintf(w, "  - %s\n", s)
	}
}
