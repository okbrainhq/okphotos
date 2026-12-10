// okphotosd is the OKPhotos daemon: the catalog, the storage engine and the web UI on
// 127.0.0.1 (PLAN.md section 8).
//
//	okphotosd --state DIR [--cache DIR] [--port 8780] [--log-requests]
//	okphotosd rebuild-catalog [--state DIR] [--cache DIR] [--working DIR] [--picked DIR]
//	                          [--dry-run] [--replace] [--json]       (rebuild.go)
//
// Start-up: STATE and CACHE are created (mode 0700) and checked (local disk, distinct, not
// nested), STATE/lock is taken with flock (one daemon per state directory; a second one exits
// with status 3), STATE/config.json is read or created, the API packages are registered
// (modules.go), and the server listens on 127.0.0.1 only. SIGINT or SIGTERM shuts down
// gracefully: event streams end, running jobs are cancelled and recorded as interrupted, requests
// in flight finish (30 s at most). A second signal exits at once.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"os/signal"
	"syscall"
	"time"

	"okphotos/internal/imaging"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
)

// Exit statuses.
const (
	exitOK     = 0
	exitFail   = 1
	exitUsage  = 2
	exitLocked = 3
)

// shutdownTimeout bounds a graceful shutdown.
const shutdownTimeout = 30 * time.Second

func main() { os.Exit(run(os.Args[1:], os.Stdout, os.Stderr, nil)) }

// run is the whole daemon. sigs delivers shutdown requests; nil means SIGINT and SIGTERM.
func run(args []string, stdout, stderr io.Writer, sigs <-chan os.Signal) int {
	if len(args) > 0 && args[0] == "rebuild-catalog" {
		return runRebuildCatalog(args[1:], stdout, stderr, sigs)
	}
	fs := flag.NewFlagSet("okphotosd", flag.ContinueOnError)
	fs.SetOutput(stderr)
	state := fs.String("state", "", "state directory: catalog, inbox, config (default "+config.DefaultStateDir()+")")
	cache := fs.String("cache", "", "cache directory: thumbnails, previews, originals (default "+config.DefaultCacheDir()+")")
	port := fs.Int("port", 8780, "port on 127.0.0.1 for the web UI and API (0 picks a free port)")
	logRequests := fs.Bool("log-requests", false, "log every request (default: only changes, errors and slow requests)")
	version := fs.Bool("version", false, "print versions and exit")
	if err := fs.Parse(args); err != nil {
		return exitUsage
	}
	fail := func(code int, format string, a ...any) int {
		fmt.Fprintf(stderr, "okphotosd: "+format+"\n", a...)
		return code
	}
	if fs.NArg() > 0 {
		return fail(exitUsage, "unexpected argument %q", fs.Arg(0))
	}
	if *version {
		fmt.Fprintf(stdout, "okphotosd %s (api %d, core %s, abi %d)\n", server.Version, server.APIVersion,
			imaging.Version(), imaging.ABI())
		return exitOK
	}
	if *port < 0 || *port > 65535 {
		return fail(exitUsage, "--port must be 0-65535")
	}
	if *state == "" {
		*state = config.DefaultStateDir()
	}
	if *cache == "" {
		*cache = config.DefaultCacheDir()
	}
	startUmask()
	stateDir, err := config.PrepareDir(*state)
	if err != nil {
		return fail(exitFail, "state directory: %v", err)
	}
	cacheDir, err := config.PrepareDir(*cache)
	if err != nil {
		return fail(exitFail, "cache directory: %v", err)
	}
	if err := config.ValidateDirs(stateDir, cacheDir); err != nil {
		return fail(exitFail, "%v", err)
	}
	lock, err := config.Lock(stateDir)
	if errors.Is(err, config.ErrLocked) {
		return fail(exitLocked, "%v", err)
	}
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	defer lock.Release()

	settings, err := config.Open(stateDir, cacheDir)
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	logger := log.New(stderr, "okphotosd: ", log.LstdFlags)
	srv, err := server.New(server.Config{
		StateDir: stateDir, CacheDir: cacheDir, Port: *port,
		Settings: settings, Logger: logger, LogRequests: *logRequests,
	})
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	if err := registerModules(srv); err != nil {
		return fail(exitFail, "%v", err)
	}
	if err := srv.Listen(); err != nil {
		return fail(exitFail, "%v", err)
	}
	// One parseable line on stdout; launchers and tests read the address from it.
	fmt.Fprintf(stdout, "okphotosd listening on %s (state %s, cache %s)\n", srv.URL(), stateDir, cacheDir)

	if sigs == nil {
		ch := make(chan os.Signal, 2)
		signal.Notify(ch, syscall.SIGINT, syscall.SIGTERM)
		defer signal.Stop(ch)
		sigs = ch
	}
	done := make(chan error, 1)
	go func() { done <- srv.Serve() }()
	select {
	case err := <-done:
		if err != nil {
			return fail(exitFail, "%v", err)
		}
		return exitOK
	case sig := <-sigs:
		logger.Printf("%v: shutting down", sig)
	}
	ctx, cancel := context.WithTimeout(context.Background(), shutdownTimeout)
	defer cancel()
	stopped := make(chan error, 1)
	go func() { stopped <- srv.Shutdown(ctx) }()
	select {
	case err := <-stopped:
		<-done
		if err != nil {
			logger.Printf("shutdown: %v", err)
		}
		logger.Printf("stopped")
		return exitOK
	case sig := <-sigs:
		logger.Printf("%v: exiting without waiting", sig)
		return exitFail
	}
}
