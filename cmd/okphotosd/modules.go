package main

import (
	"okphotos/internal/cache"
	"okphotos/internal/develop"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
)

// registerModules installs the handlers of the API work packages on the server, replacing the
// 501 placeholders of docs/API.md section 12. Each package adds one call here, for example
//
//	library.Register(srv, cat)   // C2
//	develop.Register(srv, opts)  // C3
//	storageapi.Register(srv, …)  // C4
//
// and inside it calls srv.Handle for each endpoint it implements. srv.Events() is the event
// publisher, srv.Jobs() / srv.StartJob the job manager, srv.Settings() config.json, and
// srv.SetLibrary installs the catalog view used by GET /api/status and the no_library check.
func registerModules(srv *server.Server) error {
	// The SSD cache, one per CACHE directory; shared by every package that reads or fills it.
	caps := srv.Settings().Get().Settings.Cache
	ssd, err := cache.Open(cache.Config{Dir: srv.CacheDir(), Caps: map[cache.Kind]int64{
		cache.Originals: caps.OriginalsCapBytes, cache.Previews: caps.PreviewsCapBytes,
		cache.Embedded: caps.EmbeddedCapBytes, cache.Proxies: caps.ProxiesCapBytes,
	}})
	if err != nil {
		return err
	}

	// C2: the catalog (STATE/catalog/okphotos.db, opened and migrated when it exists) and the
	// library endpoints. lib.Create (first PUT /api/storage/roots, C4) and lib.Replace (restore,
	// B6/C4) change it while the daemon runs.
	lib, err := libraryapi.OpenLibrary(srv.StateDir(), nil)
	if err != nil {
		return err
	}
	library := libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd})

	// C3: Develop. The catalog through lib.Use (never held across a restore); edit writes ask
	// for a plan event. Originals come from the synthetic chart until WP-A4 builds real bases;
	// then switch Source to develop.CacheSource{Cache: ssd, Fetch: …} (Fetch from C4). Develop
	// does not install renditions (library.SetRenditions): thumbnails and previews are B5's.
	// Registered after the library so its shutdown hook (sessions, bases) runs before the
	// catalog closes.
	develop.Register(srv, develop.Options{
		Catalog:      lib.Use,
		EditsChanged: library.PlanChanged,
		Source:       develop.SyntheticSource{},
	})
	return nil
}
