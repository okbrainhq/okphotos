// okphotosd is the OKPhotos daemon: the catalog, the storage engine and the web UI on
// 127.0.0.1 (PLAN.md section 8).
//
//	okphotosd --state DIR [--cache DIR] [--port 8780]
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"syscall"
	"time"

	"okphotos/internal/imaging"
	"okphotos/internal/server"
)

// Default directories (PLAN.md 6.2).
func defaultStateDir() string {
	home, _ := os.UserHomeDir()
	if runtime.GOOS == "darwin" {
		return filepath.Join(home, "Library", "Application Support", "OKPhotos")
	}
	if x := os.Getenv("XDG_DATA_HOME"); filepath.IsAbs(x) {
		return filepath.Join(x, "okphotos")
	}
	return filepath.Join(home, ".local", "share", "okphotos")
}

func defaultCacheDir() string {
	home, _ := os.UserHomeDir()
	if runtime.GOOS == "darwin" {
		return filepath.Join(home, "Library", "Caches", "OKPhotos")
	}
	if x := os.Getenv("XDG_CACHE_HOME"); filepath.IsAbs(x) {
		return filepath.Join(x, "okphotos")
	}
	return filepath.Join(home, ".cache", "okphotos")
}

// prepareDir creates a private directory and returns its absolute, symlink-free path.
func prepareDir(p string) (string, error) {
	abs, err := filepath.Abs(p)
	if err != nil {
		return "", err
	}
	if err := os.MkdirAll(abs, 0o700); err != nil {
		return "", err
	}
	return filepath.EvalSymlinks(abs)
}

// lockState takes the exclusive lock that allows one daemon per state directory (PLAN.md 3,
// 6.11). The returned file must stay open for the life of the process.
func lockState(stateDir string) (*os.File, error) {
	f, err := os.OpenFile(filepath.Join(stateDir, "lock"), os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		f.Close()
		if errors.Is(err, syscall.EWOULDBLOCK) {
			return nil, fmt.Errorf("another okphotosd is already running on %s", stateDir)
		}
		return nil, err
	}
	return f, nil
}

func run() int {
	fs := flag.NewFlagSet("okphotosd", flag.ContinueOnError)
	state := fs.String("state", "", "state directory: catalog, inbox, config (default "+defaultStateDir()+")")
	cache := fs.String("cache", "", "cache directory: thumbnails, previews, originals (default "+defaultCacheDir()+")")
	port := fs.Int("port", 8780, "port on 127.0.0.1 for the web UI and API (0 picks a free port)")
	version := fs.Bool("version", false, "print versions and exit")
	if err := fs.Parse(os.Args[1:]); err != nil {
		return 2
	}
	if fs.NArg() > 0 {
		fmt.Fprintf(os.Stderr, "okphotosd: unexpected argument %q\n", fs.Arg(0))
		return 2
	}
	if *version {
		fmt.Printf("okphotosd %s (api %d, core %s, abi %d)\n", server.Version, server.APIVersion,
			imaging.Version(), imaging.ABI())
		return 0
	}
	if *port < 0 || *port > 65535 {
		fmt.Fprintln(os.Stderr, "okphotosd: --port must be 0-65535")
		return 2
	}
	if *state == "" {
		*state = defaultStateDir()
	}
	if *cache == "" {
		*cache = defaultCacheDir()
	}
	syscall.Umask(0o077)
	stateDir, err := prepareDir(*state)
	if err != nil {
		fmt.Fprintf(os.Stderr, "okphotosd: state directory: %v\n", err)
		return 1
	}
	cacheDir, err := prepareDir(*cache)
	if err != nil {
		fmt.Fprintf(os.Stderr, "okphotosd: cache directory: %v\n", err)
		return 1
	}
	lock, err := lockState(stateDir)
	if err != nil {
		fmt.Fprintf(os.Stderr, "okphotosd: %v\n", err)
		return 3
	}
	defer lock.Close()

	srv, err := server.New(server.Config{StateDir: stateDir, CacheDir: cacheDir, Port: *port})
	if err != nil {
		fmt.Fprintf(os.Stderr, "okphotosd: %v\n", err)
		return 1
	}
	if err := srv.Listen(); err != nil {
		fmt.Fprintf(os.Stderr, "okphotosd: %v\n", err)
		return 1
	}
	// One parseable line on stdout; launchers and tests read the address from it.
	fmt.Printf("okphotosd listening on %s (state %s, cache %s)\n", srv.URL(), stateDir, cacheDir)

	sigs := make(chan os.Signal, 2)
	signal.Notify(sigs, syscall.SIGINT, syscall.SIGTERM)
	done := make(chan error, 1)
	go func() { done <- srv.Serve() }()
	select {
	case err := <-done:
		if err != nil {
			fmt.Fprintf(os.Stderr, "okphotosd: %v\n", err)
			return 1
		}
	case sig := <-sigs:
		fmt.Fprintf(os.Stderr, "okphotosd: %v, shutting down\n", sig)
		ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
		defer cancel()
		_ = srv.Shutdown(ctx)
	}
	return 0
}

func main() { os.Exit(run()) }
