package main

import "okphotos/internal/server"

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
	_ = srv
	return nil
}
