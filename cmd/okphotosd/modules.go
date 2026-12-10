package main

import (
	"okphotos/internal/cache"
	"okphotos/internal/server"
	"okphotos/internal/server/libraryapi"
)

// registerModules installs the handlers of the API work packages on the server, replacing the
// 501 placeholders of docs/API.md section 12. Each package adds one call here, for example
//
//	library.Register(srv, cat)   // C2
//	develop.Register(srv, core)  // C3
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
	libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd})
	return nil
}
