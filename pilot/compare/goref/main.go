//go:build okpcompare

// Command goref is the Go reference side of the C-vs-Go cache-hit compare (pilot/compare).
//
// It reads a scratch directory of generated thumbnails in the real cache layout
// (INPUT/thumbs/ab/cd/<sha>-<rev>.jpg, read-only), creates a fresh WORK directory under a build/
// directory, seeds a real production catalog (SQLite) and SSD cache there with matching SHA,
// edit_rev, bytes and metadata, and serves the production libraryapi handlers on 127.0.0.1 at an
// ephemeral port. It never opens INPUT as a cache and never touches the default STATE, CACHE,
// HOME or TMPDIR: all of them point into WORK, which is removed on exit unless -keep.
//
// Build (opt-in tag; core from `make core`; CGO env as in the root Makefile GO_ENV):
//
//	make core
//	CGO_ENABLED=1 CGO_CFLAGS="-g -O2 -I$PWD/core/include -DOKP_LIB_STAMP=$(cksum < build/libokphoto.a | tr -c '0-9\n' '_')" \
//	  GOTOOLCHAIN=local GOPROXY=off go build -tags okpcompare -o build/compare/goref ./pilot/compare/goref
//
// Run:
//
//	build/compare/goref -thumbs SCRATCH -work build/compare/run-go [-keep] [-exit-on-eof]
//
// When ready it writes WORK/manifest.json and prints one JSON line on stdout:
//
//	{"ready":true,"impl":"go","url":"http://127.0.0.1:PORT","manifest":"WORK/manifest.json","count":N,"pid":P}
//
// The manifest lists every thumbnail with its request path (/img/thumb/<sha>/<rev>), ETag,
// byte count, SHA-256 of the bytes, the input file and the Go cache file. GET needs no extra
// header; the Host header must be 127.0.0.1:PORT. It stops on SIGINT/SIGTERM or, with
// -exit-on-eof, when stdin closes (the harness dying closes the pipe). Exit 0 after a clean
// stop, 1 on failure, 2 on usage errors.
package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"image"
	_ "image/jpeg"
	"io"
	"io/fs"
	"log"
	"os"
	"os/signal"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/server/libraryapi"
)

const (
	exitOK    = 0
	exitFail  = 1
	exitUsage = 2
)

func main() {
	os.Exit(run(os.Args[1:], os.Stdin, os.Stdout, os.Stderr, nil))
}

// thumb is one input thumbnail and, once seeded, its place in the Go cache.
type thumb struct {
	SHA       string `json:"sha"`
	Rev       int64  `json:"rev"`
	Bytes     int64  `json:"bytes"`
	SHA256    string `json:"content_sha256"`
	Path      string `json:"path"` // request path
	ETag      string `json:"etag"`
	Input     string `json:"input"`
	CacheFile string `json:"cache_file"`
	width     int
	height    int
}

type manifest struct {
	Impl     string  `json:"impl"`
	URL      string  `json:"url"`
	Port     int     `json:"port"`
	PID      int     `json:"pid"`
	Input    string  `json:"input"`
	Work     string  `json:"work"`
	State    string  `json:"state"`
	Cache    string  `json:"cache"`
	Temp     string  `json:"temp"`
	Catalog  string  `json:"catalog"`
	WorkDev  uint64  `json:"work_dev"`
	InputDev uint64  `json:"input_dev"`
	Count    int     `json:"count"`
	Thumbs   []thumb `json:"thumbs"`
}

func run(args []string, stdin io.Reader, stdout, stderr io.Writer, sigs <-chan os.Signal) (code int) {
	fset := flag.NewFlagSet("goref", flag.ContinueOnError)
	fset.SetOutput(stderr)
	in := fset.String("thumbs", "", "input scratch directory containing thumbs/ab/cd/<sha>-<rev>.jpg (read-only)")
	workArg := fset.String("work", "", "fresh directory to create under a build/ directory (removed on exit)")
	keep := fset.Bool("keep", false, "keep the work directory on exit")
	onEOF := fset.Bool("exit-on-eof", false, "stop when stdin reaches EOF")
	maxRev := fset.Int64("max-rev", 1000, "largest accepted rev (each rev is one real edit write)")
	if err := fset.Parse(args); err != nil {
		return exitUsage
	}
	fail := func(c int, format string, a ...any) int {
		fmt.Fprintf(stderr, "goref: "+format+"\n", a...)
		return c
	}
	if fset.NArg() > 0 || *in == "" || *workArg == "" {
		return fail(exitUsage, "usage: goref -thumbs DIR -work build/.../NEW [-keep] [-exit-on-eof]")
	}
	input, work, err := checkPaths(*in, *workArg)
	if err != nil {
		return fail(exitUsage, "%v", err)
	}
	thumbs, err := scan(input, *maxRev)
	if err != nil {
		return fail(exitFail, "input: %v", err)
	}

	// Everything after this point lives in work, which goes away on every exit path.
	if err := os.Mkdir(work, 0o700); err != nil {
		return fail(exitFail, "work: %v", err)
	}
	if !*keep {
		defer func() {
			if err := os.RemoveAll(work); err != nil {
				code = fail(exitFail, "cleanup: %v", err)
			}
		}()
	}
	m := manifest{Impl: "go", PID: os.Getpid(), Input: input, Work: work,
		State: filepath.Join(work, "state"), Cache: filepath.Join(work, "cache"), Temp: filepath.Join(work, "temp")}
	home := filepath.Join(work, "home")
	for _, d := range []string{m.State, m.Cache, m.Temp, home, filepath.Join(home, "tmp")} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			return fail(exitFail, "%v", err)
		}
	}
	for _, k := range []string{config.EnvStateDir, config.EnvCacheDir, config.EnvTempDir} {
		os.Unsetenv(k)
	}
	for _, k := range []string{"HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_RUNTIME_DIR"} {
		os.Setenv(k, filepath.Join(home, strings.ToLower(k)))
	}
	os.Setenv("TMPDIR", filepath.Join(home, "tmp"))
	m.WorkDev, m.InputDev = devOf(work), devOf(input)

	// The daemon's startup (cmd/okphotosd main and registerModules), minus the modules a cache
	// hit does not use.
	if m.State, err = config.PrepareDir(m.State); err != nil {
		return fail(exitFail, "state: %v", err)
	}
	if m.Cache, err = config.PrepareDir(m.Cache); err != nil {
		return fail(exitFail, "cache: %v", err)
	}
	if err := config.ValidateDirs(m.State, m.Cache); err != nil {
		return fail(exitFail, "%v", err)
	}
	if m.Temp, err = config.PrepareDir(m.Temp); err != nil {
		return fail(exitFail, "temp: %v", err)
	}
	if err := config.CheckTempDir(m.Temp); err != nil {
		return fail(exitFail, "temp: %v", err)
	}
	if err := config.ValidateTempDirPath(&m.Temp, m.State, m.Cache, config.Roots{}); err != nil {
		return fail(exitFail, "temp: %v", err)
	}
	lock, err := config.Lock(m.State)
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	defer lock.Release()
	settings, err := config.Open(m.State, m.Cache)
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	logger := log.New(stderr, "goref: ", log.LstdFlags)
	srv, err := server.New(server.Config{StateDir: m.State, CacheDir: m.Cache, TempDir: m.Temp, TempSource: "cli",
		Settings: settings, Logger: logger})
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	caps := srv.Settings().Get().Settings.Cache
	ssd, err := cache.Open(cache.Config{Dir: srv.CacheDir(), TempDir: srv.TempDir, Caps: map[cache.Kind]int64{
		cache.Originals: caps.OriginalsCapBytes, cache.Previews: caps.PreviewsCapBytes,
		cache.Embedded: caps.EmbeddedCapBytes, cache.Proxies: caps.ProxiesCapBytes,
	}})
	if err != nil {
		return fail(exitFail, "cache: %v", err)
	}
	lib, err := libraryapi.OpenLibrary(srv.StateDir(), nil)
	if err != nil {
		return fail(exitFail, "%v", err)
	}
	defer lib.Close()
	m.Catalog = lib.Path()
	if err := seed(lib, ssd, thumbs); err != nil {
		return fail(exitFail, "seed: %v", err)
	}
	libraryapi.Register(srv, lib, libraryapi.Options{Cache: ssd})
	if err := srv.Listen(); err != nil {
		return fail(exitFail, "%v", err)
	}
	done := make(chan error, 1)
	go func() { done <- srv.Serve() }()
	stop := func() int {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		err := srv.Shutdown(ctx)
		if serr := <-done; err == nil {
			err = serr
		}
		if err != nil {
			return fail(exitFail, "shutdown: %v", err)
		}
		return exitOK
	}

	m.URL, m.Port, m.Count, m.Thumbs = strings.TrimSuffix(srv.URL(), "/"), srv.Port(), len(thumbs), thumbs
	mpath := filepath.Join(work, "manifest.json")
	data, err := json.MarshalIndent(m, "", "  ")
	if err == nil {
		err = os.WriteFile(mpath, append(data, '\n'), 0o600)
	}
	if err != nil {
		stop()
		return fail(exitFail, "manifest: %v", err)
	}
	ready, _ := json.Marshal(map[string]any{"ready": true, "impl": "go", "url": m.URL, "manifest": mpath,
		"count": m.Count, "pid": m.PID})
	fmt.Fprintf(stdout, "%s\n", ready)

	if sigs == nil {
		ch := make(chan os.Signal, 2)
		signal.Notify(ch, syscall.SIGINT, syscall.SIGTERM, syscall.SIGHUP)
		defer signal.Stop(ch)
		sigs = ch
	}
	eof := make(chan struct{})
	if *onEOF {
		go func() { io.Copy(io.Discard, stdin); close(eof) }()
	}
	select {
	case err := <-done:
		if err != nil {
			return fail(exitFail, "serve: %v", err)
		}
		return exitOK
	case <-sigs:
	case <-eof:
	}
	return stop()
}

// checkPaths resolves the input root (an existing directory with a real thumbs/ directory) and
// the work directory (not existing yet, its parent existing, below a directory named build,
// neither inside the other).
func checkPaths(in, work string) (string, string, error) {
	input, err := filepath.Abs(in)
	if err == nil {
		input, err = filepath.EvalSymlinks(input)
	}
	if err != nil {
		return "", "", fmt.Errorf("-thumbs: %v", err)
	}
	if st, err := os.Lstat(filepath.Join(input, "thumbs")); err != nil || !st.IsDir() {
		return "", "", fmt.Errorf("-thumbs: %s has no thumbs/ directory", input)
	}
	w, err := filepath.Abs(work)
	if err != nil {
		return "", "", fmt.Errorf("-work: %v", err)
	}
	base := filepath.Base(w)
	parent, err := filepath.EvalSymlinks(filepath.Dir(w))
	if err != nil || base == "." || base == ".." || base == string(filepath.Separator) {
		return "", "", fmt.Errorf("-work: %s: the parent directory must exist", w)
	}
	w = filepath.Join(parent, base)
	if _, err := os.Lstat(w); !errors.Is(err, fs.ErrNotExist) {
		return "", "", fmt.Errorf("-work: %s already exists (it must be fresh)", w)
	}
	underBuild := false
	for d := parent; d != filepath.Dir(d); d = filepath.Dir(d) {
		underBuild = underBuild || filepath.Base(d) == "build"
	}
	if !underBuild {
		return "", "", fmt.Errorf("-work: %s is not below a build/ directory", w)
	}
	if config.Nested(input, w) {
		return "", "", fmt.Errorf("-work %s and -thumbs %s overlap", w, input)
	}
	return input, w, nil
}

func isHex2(s string) bool {
	return len(s) == 2 && strings.Trim(s, "0123456789abcdef") == ""
}

// scan lists INPUT/thumbs without following links: only ab/cd/<sha>-<rev>.jpg regular files with
// canonical names in the right shard, valid JPEGs, one rev per SHA.
func scan(input string, maxRev int64) ([]thumb, error) {
	root := filepath.Join(input, "thumbs")
	var out []thumb
	seen := map[string]bool{}
	err := filepath.WalkDir(root, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if p == root {
			return nil
		}
		rel, _ := filepath.Rel(root, p)
		parts := strings.Split(filepath.ToSlash(rel), "/")
		switch {
		case d.Type()&fs.ModeSymlink != 0:
			return fmt.Errorf("%s: symbolic links are refused", p)
		case len(parts) < 3:
			if !d.IsDir() || !isHex2(parts[len(parts)-1]) {
				return fmt.Errorf("%s: unexpected entry (want ab/cd/<sha>-<rev>.jpg)", p)
			}
			return nil
		case len(parts) > 3 || !d.Type().IsRegular():
			return fmt.Errorf("%s: unexpected entry (want ab/cd/<sha>-<rev>.jpg)", p)
		}
		key, err := cache.Thumbs.ParseName(parts[2])
		if err != nil {
			return fmt.Errorf("%s: %v", p, err)
		}
		if want, _ := cache.Thumbs.RelPath(key); want != "thumbs/"+filepath.ToSlash(rel) {
			return fmt.Errorf("%s: not in its shard (want %s)", p, want)
		}
		if key.Rev > maxRev {
			return fmt.Errorf("%s: rev %d above -max-rev %d", p, key.Rev, maxRev)
		}
		if seen[key.SHA] {
			return fmt.Errorf("%s: more than one rev for sha %s", p, key.SHA)
		}
		seen[key.SHA] = true
		t, err := readThumb(p)
		if err != nil {
			return err
		}
		t.SHA, t.Rev, t.Input = key.SHA, key.Rev, p
		t.Path = fmt.Sprintf("/img/thumb/%s/%d", key.SHA, key.Rev)
		t.ETag = fmt.Sprintf(`"t-%s-%d"`, key.SHA, key.Rev)
		out = append(out, t)
		return nil
	})
	if err != nil {
		return nil, err
	}
	if len(out) == 0 {
		return nil, fmt.Errorf("%s: no thumbnails", root)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].SHA < out[j].SHA })
	return out, nil
}

// readThumb reads a regular file (opened read-only, never followed through a link) and checks
// it is a JPEG.
func readThumb(p string) (thumb, error) {
	f, err := os.OpenFile(p, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
	if err != nil {
		return thumb{}, err
	}
	defer f.Close()
	if st, err := f.Stat(); err != nil || !st.Mode().IsRegular() {
		return thumb{}, fmt.Errorf("%s: not a regular file", p)
	}
	data, err := io.ReadAll(f)
	if err != nil {
		return thumb{}, err
	}
	cfg, format, err := image.DecodeConfig(bytes.NewReader(data))
	if err != nil || format != "jpeg" {
		return thumb{}, fmt.Errorf("%s: not a JPEG", p)
	}
	sum := sha256.Sum256(data)
	return thumb{Bytes: int64(len(data)), SHA256: hex.EncodeToString(sum[:]), width: cfg.Width, height: cfg.Height}, nil
}

// seed creates the library, inserts one asset per thumbnail with the production catalog API
// (edit_rev reaches rev through rev real edit writes) and puts the bytes into the cache.
func seed(lib *libraryapi.Library, ssd *cache.Cache, thumbs []thumb) error {
	ctx := context.Background()
	var id [16]byte
	if _, err := rand.Read(id[:]); err != nil {
		return err
	}
	if err := lib.Create(ctx, hex.EncodeToString(id[:])); err != nil {
		return err
	}
	at := time.Date(2026, 12, 1, 0, 0, 0, 0, time.UTC)
	err := lib.Use(func(c *catalog.Catalog) error {
		return c.Update(ctx, func(tx *catalog.Tx) error {
			f, err := tx.EnsureFolderPath("Compare")
			if err != nil {
				return err
			}
			for _, t := range thumbs {
				var sum [32]byte
				hex.Decode(sum[:], []byte(t.SHA))
				name := "CMP_" + t.SHA[:16] + ".JPG"
				aid, err := tx.InsertAsset(catalog.NewAsset{SHA256: sum, Size: t.Bytes, Kind: "jpeg",
					FolderID: f.ID, Name: name, StoredPath: "Compare/" + name, Tier: "working",
					ImportedAt: at, CapturedAt: "2026-11-30T10:00:00", Width: t.width, Height: t.height,
					MetaRev: 1, SidecarRevStored: 1})
				if err != nil {
					return fmt.Errorf("%s: %w", t.SHA, err)
				}
				for r := int64(1); r <= t.Rev; r++ {
					if _, _, err := tx.PutEdit(aid, catalog.EditWrite{Params: json.RawMessage(fmt.Sprintf(`{"compare":%d}`, r)),
						Label: "Compare"}); err != nil {
						return fmt.Errorf("%s: edit: %w", t.SHA, err)
					}
				}
			}
			return nil
		})
	})
	if err != nil {
		return err
	}
	return lib.Use(func(c *catalog.Catalog) error {
		for i := range thumbs {
			t := &thumbs[i]
			var sum [32]byte
			hex.Decode(sum[:], []byte(t.SHA))
			a, err := c.AssetBySHA(ctx, sum)
			if err != nil {
				return err
			}
			if a.EditRev != t.Rev {
				return fmt.Errorf("%s: edit_rev %d, want %d", t.SHA, a.EditRev, t.Rev)
			}
			f, err := os.OpenFile(t.Input, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
			if err != nil {
				return err
			}
			e, err := ssd.Put(cache.Thumbs, cache.Key{SHA: t.SHA, Rev: t.Rev}, f)
			f.Close()
			if err != nil {
				return fmt.Errorf("%s: cache: %w", t.SHA, err)
			}
			if e.Bytes != t.Bytes {
				return fmt.Errorf("%s: cached %d bytes, want %d", t.SHA, e.Bytes, t.Bytes)
			}
			if t.CacheFile, err = ssd.Path(cache.Thumbs, cache.Key{SHA: t.SHA, Rev: t.Rev}); err != nil {
				return err
			}
		}
		return nil
	})
}

func devOf(p string) uint64 {
	var st syscall.Stat_t
	if syscall.Stat(p, &st) != nil {
		return 0
	}
	return uint64(st.Dev)
}
