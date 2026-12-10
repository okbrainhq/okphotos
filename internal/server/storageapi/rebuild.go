package storageapi

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/ingest"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
)

// The catalog rebuild (PLAN 6.10, STORAGE.md 11, docs/API.md 8.8): WP-B7's reconcile.Rebuild
// builds a candidate catalog from the two tier roots and their sidecars, the owner reviews its
// report, and the candidate is then installed as the catalog. Two endpoints, one job kind
// (catalog_rebuild):
//
//	POST /api/storage/rebuild          {working?, picked?} → the candidate and its report
//	POST /api/storage/rebuild/install  {rebuild_id, replace} → the candidate becomes the catalog
//
// The candidate lives in STATE/catalog/rebuild/ (candidate.db, and rebuild.json once it is
// complete: a candidate without it was interrupted and is never installed). The command line
// (okphotosd rebuild-catalog) does the same with the daemon stopped.

// Rebuilder is WP-B7's catalog rebuild, plugged in through Reconcile.Rebuild.
type Rebuilder interface {
	// Rebuild builds the candidate catalog env.Candidate (which does not exist) and returns
	// the report (reconcile.RebuildReport). It must return soon after ctx is done.
	Rebuild(ctx context.Context, env RebuildEnv, t *jobs.Task) (any, error)
	// Install makes candidate the catalog at catalogPath, which is closed; an existing catalog
	// is kept beside it, under the name returned ("" when there was none).
	Install(catalogPath, candidate string) (replaced string, err error)
}

// RebuildEnv is what a rebuild reads and writes.
type RebuildEnv struct {
	Working, Picked fsx.Volume
	Cache           *cache.Cache
	Candidate       string
	// Settings go into the candidate's settings table (CatalogSettings).
	Settings map[string]string
	// Describe is the import's first decode (an ingest describer): metadata, renditions.
	Describe func(ctx context.Context, localPath, name string, sha [32]byte, size int64) (catalog.NewAsset, error)
}

// RebuildMeta is STATE/catalog/rebuild/rebuild.json: a complete candidate.
type RebuildMeta struct {
	RebuildID string    `json:"rebuild_id"`
	LibraryID string    `json:"library_id"`
	Working   string    `json:"working"`
	Picked    string    `json:"picked"`
	BuiltAt   time.Time `json:"built_at"`
}

// RebuildDir is STATE/catalog/rebuild, where the candidate is built.
func RebuildDir(stateDir string) string { return filepath.Join(stateDir, "catalog", "rebuild") }

// RebuildCandidate is the candidate catalog in RebuildDir.
func RebuildCandidate(stateDir string) string {
	return filepath.Join(RebuildDir(stateDir), "candidate.db")
}

// ReadRebuildMeta reads the record of the complete candidate, or returns an error wrapping
// fs.ErrNotExist when there is none (never built, interrupted, or installed).
func ReadRebuildMeta(stateDir string) (RebuildMeta, error) {
	var m RebuildMeta
	b, err := os.ReadFile(filepath.Join(RebuildDir(stateDir), "rebuild.json"))
	if err != nil {
		return m, err
	}
	if err := json.Unmarshal(b, &m); err != nil {
		return m, fmt.Errorf("rebuild.json: %w", err)
	}
	if _, err := os.Stat(RebuildCandidate(stateDir)); err != nil {
		return m, err
	}
	return m, nil
}

// WriteRebuildMeta records the candidate as complete (written after the candidate is closed;
// the file and the directory are fsynced).
func WriteRebuildMeta(stateDir string, m RebuildMeta) error {
	b, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return err
	}
	dir := RebuildDir(stateDir)
	tmp := filepath.Join(dir, "rebuild.json.tmp")
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	_, err = f.Write(b)
	if serr := f.Sync(); err == nil {
		err = serr
	}
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = os.Rename(tmp, filepath.Join(dir, "rebuild.json"))
	}
	if err != nil {
		os.Remove(tmp)
		return err
	}
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

// ResetRebuildDir removes whatever an earlier rebuild left (a complete candidate that was not
// installed, or one a kill interrupted) and creates the directory empty.
func ResetRebuildDir(stateDir string) error {
	dir := RebuildDir(stateDir)
	if err := os.RemoveAll(dir); err != nil {
		return err
	}
	return os.MkdirAll(dir, 0o700)
}

// CatalogSettings are the settings table rows a catalog carries for config.json (STORAGE.md
// 7.1): the root paths and the settings object, with the tier paths given.
func CatalogSettings(f config.File, working, picked string) (map[string]string, error) {
	raw, err := jsonString(f.Settings)
	if err != nil {
		return nil, err
	}
	return map[string]string{
		catalog.SettingRootWorking: working,
		catalog.SettingRootPicked:  picked,
		catalog.SettingRootBackup:  f.Roots.Get("backup"),
		catalog.SettingConfig:      raw,
	}, nil
}

// OpenTierRoots opens the working and picked roots at the given paths for a rebuild. The
// library is the one their markers name: both must carry a marker of their role and of the same
// library, and of libraryID when it is not "" (an existing library). Errors are the API's:
// 400 root_invalid, 409 marker_missing, 409 root_foreign, 503 root_offline.
func OpenTierRoots(open func(fsx.Config) (fsx.Volume, error), paths map[fsx.Role]string, libraryID string,
	state, cacheDir string) (map[fsx.Role]fsx.Volume, string, *server.HTTPError) {
	if open == nil {
		open = func(c fsx.Config) (fsx.Volume, error) { return fsx.Open(c) }
	}
	rps := map[fsx.Role]fsx.RootPath{}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		p := paths[role]
		if p == "" || !filepath.IsAbs(p) || filepath.Clean(p) != p {
			return nil, "", rootInvalid(role, fsx.ReasonNotAbsolute, "the "+string(role)+" path must be an absolute, clean path")
		}
		rp, err := rootPath(p)
		if err != nil {
			return nil, "", rootInvalid(role, fsx.ReasonNotAbsolute, err.Error())
		}
		if err := fsx.CheckRootDir(rp); err != nil {
			var pe *fsx.RootPathError
			if errors.As(err, &pe) && pe.Reason != fsx.ReasonNotWritable {
				return nil, "", rootInvalid(role, pe.Reason, "the "+string(role)+" path: "+pe.Reason)
			}
		}
		rps[role] = rp
	}
	if err := fsx.CheckRoots(rps, state, cacheDir); err != nil {
		var pe *fsx.RootPathError
		if errors.As(err, &pe) {
			return nil, "", rootInvalid(pe.Role, pe.Reason, err.Error())
		}
		return nil, "", server.NewError(http.StatusBadRequest, "root_invalid", err.Error())
	}
	ids := map[fsx.Role]string{}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		probe, err := open(fsx.Config{Path: rps[role], LibraryID: fsx.NewLibraryID(), Role: role})
		if err != nil {
			return nil, "", rootOffline(string(role))
		}
		err = probe.Online()
		st := probe.State()
		switch m := st.Marker; {
		case errors.Is(err, fsx.ErrStalled):
			return nil, "", rootOffline(string(role))
		case m == nil && errors.Is(err, fsx.ErrMarkerMissing):
			return nil, "", server.NewError(http.StatusConflict, "marker_missing",
				"the "+string(role)+" path has no OKPhotos marker: a rebuild reads a library's roots").With("roles", []string{string(role)})
		case m == nil:
			return nil, "", rootOffline(string(role))
		case m.Role != role || libraryID != "" && m.LibraryID != libraryID:
			return nil, "", server.NewError(http.StatusConflict, "root_foreign",
				"the "+string(role)+" path carries the marker of another role or library").With("roles", []string{string(role)})
		default:
			ids[role] = m.LibraryID
		}
	}
	if ids[fsx.RoleWorking] != ids[fsx.RolePicked] {
		return nil, "", server.NewError(http.StatusConflict, "root_foreign",
			"the working and picked roots belong to different libraries").With("roles", []string{"working", "picked"})
	}
	libID := ids[fsx.RoleWorking]
	vols := map[fsx.Role]fsx.Volume{}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		v, err := open(fsx.Config{Path: rps[role], LibraryID: libID, Role: role})
		if err != nil {
			return nil, "", rootOffline(string(role))
		}
		if err := v.Online(); err != nil {
			return nil, "", rootOffline(string(role))
		}
		vols[role] = v
	}
	return vols, libID, nil
}

// rebuildJobs are the job kinds a rebuild or its install is refused beside (409 job_running).
var rebuildJobs = catalogJobs

func (s *Service) runningCatalogJob(what string) *server.HTTPError {
	for _, k := range rebuildJobs {
		if j, ok := s.jm.Running(k); ok {
			return server.NewError(http.StatusConflict, "job_running",
				"a "+string(k)+" job is running; "+what+" waits until it has ended").With("job_id", j.ID)
		}
	}
	return nil
}

// POST /api/storage/rebuild {working, picked} → 202 {job_id} (job kind catalog_rebuild).
func (s *Service) postRebuild(w http.ResponseWriter, r *http.Request, _ server.Params) {
	rb := s.opt.Reconcile.Rebuild
	if rb == nil {
		server.WriteError(w, notImplementedB7())
		return
	}
	var req struct {
		Working *string `json:"working"`
		Picked  *string `json:"picked"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, true); herr != nil {
		server.WriteError(w, herr)
		return
	}
	f := s.cfg.Get()
	paths := map[fsx.Role]string{fsx.RoleWorking: f.Roots.Get("working"), fsx.RolePicked: f.Roots.Get("picked")}
	if req.Working != nil {
		paths[fsx.RoleWorking] = *req.Working
	}
	if req.Picked != nil {
		paths[fsx.RolePicked] = *req.Picked
	}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		if paths[role] == "" {
			server.WriteError(w, server.BadRequest(string(role), "no "+string(role)+" root is configured: give its path"))
			return
		}
	}
	if herr := s.runningCatalogJob("a rebuild"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	vols, libID, herr := OpenTierRoots(s.opt.OpenVolume, paths, s.lib.ID(), s.state, s.srv.CacheDir())
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	settings, err := CatalogSettings(f, paths[fsx.RoleWorking], paths[fsx.RolePicked])
	if err != nil {
		s.fail(w, r, err)
		return
	}
	job, herr := s.startJob(jobs.KindCatalogRebuild, nil, func(ctx context.Context, t *jobs.Task) (any, error) {
		return s.runRebuild(ctx, t, rb, vols, libID, paths, settings)
	})
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// runRebuild is the body of a rebuild job: a fresh candidate, then its record.
func (s *Service) runRebuild(ctx context.Context, t *jobs.Task, rb Rebuilder, vols map[fsx.Role]fsx.Volume,
	libID string, paths map[fsx.Role]string, settings map[string]string) (any, error) {
	if err := ResetRebuildDir(s.state); err != nil {
		return nil, err
	}
	desc, err := ingest.NewDescriber(ingest.Config{Cache: s.cache, StateDir: s.state, Ctl: s.opt.Ctl, Render: s.opt.Render})
	if err != nil {
		return nil, err
	}
	settings["library_id"] = libID
	env := RebuildEnv{Working: vols[fsx.RoleWorking], Picked: vols[fsx.RolePicked], Cache: s.cache,
		Candidate: RebuildCandidate(s.state), Settings: settings,
		Describe: func(ctx context.Context, p, name string, sha [32]byte, size int64) (catalog.NewAsset, error) {
			d, err := desc.Describe(ctx, p, name, sha, size, nil)
			return d.Asset, err
		}}
	rep, err := rb.Rebuild(ctx, env, t)
	if err != nil {
		os.RemoveAll(RebuildDir(s.state))
		return nil, err
	}
	meta := RebuildMeta{RebuildID: "rb_" + time.Now().UTC().Format("20060102T150405.000Z"), LibraryID: libID,
		Working: paths[fsx.RoleWorking], Picked: paths[fsx.RolePicked], BuiltAt: time.Now().UTC()}
	if err := WriteRebuildMeta(s.state, meta); err != nil {
		os.RemoveAll(RebuildDir(s.state))
		return nil, err
	}
	t.Infof("candidate %s built; install it with POST /api/storage/rebuild/install", meta.RebuildID)
	return RebuildResult(rep, meta)
}

// RebuildResult is the job result of a rebuild: the report's members, rebuild_id, working and
// picked (docs/API.md 8.8).
func RebuildResult(report any, meta RebuildMeta) (map[string]any, error) {
	b, err := json.Marshal(report)
	if err != nil {
		return nil, err
	}
	out := map[string]any{}
	if err := json.Unmarshal(b, &out); err != nil {
		return nil, err
	}
	delete(out, "candidate") // a path under STATE: the id names it
	out["rebuild_id"], out["working"], out["picked"] = meta.RebuildID, meta.Working, meta.Picked
	return out, nil
}

// POST /api/storage/rebuild/install {rebuild_id, replace} → 202 {job_id} (job kind
// catalog_rebuild).
func (s *Service) postRebuildInstall(w http.ResponseWriter, r *http.Request, _ server.Params) {
	rb := s.opt.Reconcile.Rebuild
	if rb == nil {
		server.WriteError(w, notImplementedB7())
		return
	}
	var req struct {
		RebuildID *string `json:"rebuild_id"`
		Replace   *bool   `json:"replace"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.RebuildID == nil || *req.RebuildID == "" {
		server.WriteError(w, server.BadRequest("rebuild_id", "rebuild_id is required"))
		return
	}
	if herr := s.runningCatalogJob("installing a rebuilt catalog"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	meta, err := ReadRebuildMeta(s.state)
	if err != nil || meta.RebuildID != *req.RebuildID {
		server.WriteError(w, server.NewError(http.StatusNotFound, "rebuild_not_found",
			"no complete rebuilt catalog "+*req.RebuildID+" (a newer rebuild replaced it, it was installed, or it did not finish)"))
		return
	}
	if s.lib.ID() != "" && (req.Replace == nil || !*req.Replace) {
		server.WriteError(w, server.NewError(http.StatusConflict, "library_exists",
			"a library exists; install with \"replace\": true to replace its catalog"))
		return
	}
	job, herr := s.startJob(jobs.KindCatalogRebuild, nil, func(ctx context.Context, t *jobs.Task) (any, error) {
		return s.runRebuildInstall(ctx, t, rb, meta)
	})
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// rebuildInstallResult is the job result of an install (docs/API.md 8.8).
type rebuildInstallResult struct {
	RebuildID string  `json:"rebuild_id"`
	LibraryID string  `json:"library_id"`
	Assets    int64   `json:"assets"`
	Replaced  *string `json:"replaced"`
}

// runRebuildInstall swaps the candidate in as a restore swaps a snapshot in: the session
// closes, C2's Library.Replace closes the catalog (catalog endpoints answer 503 unavailable),
// the candidate is renamed over it, the library opens it, config.json gets the two tier paths,
// and a new session opens on the roots.
func (s *Service) runRebuildInstall(ctx context.Context, t *jobs.Task, rb Rebuilder, meta RebuildMeta) (any, error) {
	s.opMu.Lock()
	defer s.opMu.Unlock()
	s.closeSession()
	replaced := ""
	err := s.lib.Replace(ctx, func(path string) error {
		var err error
		replaced, err = rb.Install(path, RebuildCandidate(s.state))
		return err
	})
	if err == nil {
		if _, cerr := s.cfg.Update(func(f *config.File) error {
			f.Roots.Set("working", meta.Working)
			f.Roots.Set("picked", meta.Picked)
			return nil
		}); cerr != nil {
			t.Warnf("writing the root paths into config.json: %v", cerr)
		}
		if serr := s.lib.Use(func(c *catalog.Catalog) error { return s.syncCatalogConfig(ctx, c) }); serr != nil {
			t.Warnf("copying the root paths and settings into the catalog: %v", serr)
		}
		os.RemoveAll(RebuildDir(s.state))
	}
	s.dropScans()
	if oerr := s.openSession(true); oerr != nil {
		t.Errorf("opening the rebuilt library: %v", oerr)
		if err == nil {
			err = oerr
		}
	}
	s.pub.Publish(events.Assets(events.ReasonRestore, nil, nil))
	s.pub.Publish(events.Folders(events.FoldersRestore))
	s.pub.Publish(events.Settings())
	if err != nil {
		return nil, err
	}
	out := rebuildInstallResult{RebuildID: meta.RebuildID, LibraryID: s.lib.ID()}
	if replaced != "" {
		name := filepath.Base(replaced)
		out.Replaced = &name
		t.Infof("the previous catalog is kept as %s", name)
	}
	if st, err := s.lib.Status(ctx); err == nil && st != nil {
		out.Assets = st.Assets
	}
	t.Infof("rebuilt catalog %s installed: library %s, %d photos", meta.RebuildID, out.LibraryID, out.Assets)
	return out, nil
}
