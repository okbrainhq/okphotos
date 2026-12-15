package ingest

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
	"unicode/utf8"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
)

// Status of a scanned file (API.md 7, STORAGE.md 13). Precedence when several apply: empty →
// damaged; same bytes in the library or earlier in this scan → duplicate; truncated → damaged;
// name clash → collision; else new.
type Status string

// Statuses.
const (
	StatusNew       Status = "new"
	StatusDuplicate Status = "duplicate"
	StatusCollision Status = "collision"
	StatusDamaged   Status = "damaged"
)

// Damage kinds.
const (
	DamagedEmpty     = "empty"
	DamagedTruncated = "truncated"
)

// HashMode says whether the scan reads whole files to find duplicates by content.
type HashMode int

const (
	// HashAuto hashes when the files to look at total at most AutoHashLimit bytes. Larger
	// sources (a 65 GB card) rely on the quick check (same source path, size and mtime as an
	// earlier import) and on the hash taken while copying, which is authoritative anyway.
	HashAuto HashMode = iota
	// HashAlways hashes every file during the scan.
	HashAlways
	// HashNever never reads whole files during the scan.
	HashNever
)

// AutoHashLimit is HashAuto's threshold.
const AutoHashLimit = 4 << 30

// ScanRequest is POST /api/import/scan.
type ScanRequest struct {
	Source     string // absolute path of a readable directory
	DestFolder string // library folder path; "" = top level
	Hash       HashMode
}

// InRoot is set when the source is a tier root or inside one (API.md 7: the UI offers "add in
// place", WP-B7).
type InRoot struct {
	Role   string `json:"role"`
	Folder string `json:"folder"`
}

// Item is one file found by the scan (GET /api/import/scan/{id}/items).
type Item struct {
	Index       int
	Rel         string // below the source, '/'-separated
	Name        string
	Size        int64
	MTime       time.Time
	Format      Format
	Status      Status
	Damaged     string // "", DamagedEmpty, DamagedTruncated
	DuplicateOf int64  // asset id for StatusDuplicate when the duplicate is in the library
	DupIndex    int    // index of the earlier file of this scan with the same bytes, or -1
	DestFolder  string // library folder path the file lands in
	DestName    string
	Import      bool // false for duplicates and empty files
	Preview     bool // a scan thumbnail can be made (ScanThumbnail)
	Stack       int  // index of the RAW (on a JPEG) or JPEG (on a RAW) it will be stacked with, -1
	SHA         [32]byte
	HasSHA      bool
	orientation int    // successful container probe, scan thumbnail only; never trusted for import
	ProbeError  string // the scan's header probe failed (not a status: import decides)
}

// Kind is the catalog kind (raw, jpeg, video, other), the `kind` of the API item.
func (it *Item) Kind() string { return it.Format.CatalogKind() }

// ScanError is a directory or file the scan could not read.
type ScanError struct {
	Rel string
	Err string
}

// Scan is the result of a scan. While State is ScanRunning, Snapshot gives a consistent copy;
// once it is done the fields are stable.
type Scan struct {
	ID         string // set by the caller (C4)
	Source     string
	DestFolder string
	InRoot     *InRoot
	Hashed     bool

	mu      sync.Mutex
	state   string
	items   []Item
	ignored int
	skipped int // symlinks, special files, sub-trees that are roots, STATE or CACHE
	errs    []ScanError
	err     error
}

// Scan states.
const (
	ScanRunning   = "running"
	ScanDone      = "done"
	ScanFailed    = "failed"
	ScanCancelled = "cancelled"
)

// ScanSnapshot is a copy of a scan's state.
type ScanSnapshot struct {
	State   string
	Items   []Item
	Ignored int
	Skipped int
	Errors  []ScanError
	Err     error
}

// Snapshot returns a copy of the current state.
func (s *Scan) Snapshot() ScanSnapshot {
	s.mu.Lock()
	defer s.mu.Unlock()
	return ScanSnapshot{State: s.state, Items: append([]Item(nil), s.items...), Ignored: s.ignored,
		Skipped: s.skipped, Errors: append([]ScanError(nil), s.errs...), Err: s.err}
}

// State is the scan state.
func (s *Scan) State() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.state
}

// Items returns the items (a copy).
func (s *Scan) Items() []Item { return s.Snapshot().Items }

// Counts is the `counts` object.
type Counts struct {
	Total     int `json:"total"`
	New       int `json:"new"`
	Duplicate int `json:"duplicate"`
	Damaged   int `json:"damaged"`
	Collision int `json:"collision"`
}

func (c *Counts) add(st Status) {
	c.Total++
	switch st {
	case StatusNew:
		c.New++
	case StatusDuplicate:
		c.Duplicate++
	case StatusDamaged:
		c.Damaged++
	case StatusCollision:
		c.Collision++
	}
}

// FolderSummary is one entry of `folders`.
type FolderSummary struct {
	Rel       string `json:"rel"`
	New       int    `json:"new"`
	Duplicate int    `json:"duplicate"`
	Damaged   int    `json:"damaged"`
	Collision int    `json:"collision"`
	Bytes     int64  `json:"bytes"` // bytes that would be copied
}

// Summary is the aggregate part of GET /api/import/scan/{id}.
type Summary struct {
	State   string
	Counts  Counts
	Ignored int
	Bytes   struct{ Total, ToImport int64 }
	Folders []FolderSummary
}

// Summary computes counts, bytes and per-folder figures from the snapshot.
func (sn ScanSnapshot) Summary() Summary {
	var out Summary
	out.State = sn.State
	out.Ignored = sn.Ignored
	byDir := map[string]*FolderSummary{}
	var order []string
	for i := range sn.Items {
		it := &sn.Items[i]
		out.Counts.add(it.Status)
		out.Bytes.Total += it.Size
		dir := path.Dir(it.Rel)
		if dir == "." {
			dir = ""
		}
		f := byDir[dir]
		if f == nil {
			f = &FolderSummary{Rel: dir}
			byDir[dir] = f
			order = append(order, dir)
		}
		switch it.Status {
		case StatusNew:
			f.New++
		case StatusDuplicate:
			f.Duplicate++
		case StatusDamaged:
			f.Damaged++
		case StatusCollision:
			f.Collision++
		}
		if it.Import {
			out.Bytes.ToImport += it.Size
			f.Bytes += it.Size
		}
	}
	sort.Strings(order)
	for _, d := range order {
		out.Folders = append(out.Folders, *byDir[d])
	}
	return out
}

// Errors returned by Scan before anything is read.
var (
	ErrNotAbsolute   = errors.New("ingest: source must be an absolute, clean path")
	ErrNotDir        = errors.New("ingest: source is not a directory")
	ErrSourceInLocal = errors.New("ingest: source is inside STATE, CACHE, the backup root or the previews root")
)

// SourceError wraps a failure to open the source; Is(fs.ErrNotExist) / Is(fs.ErrPermission)
// map to fs_not_found / fs_denied.
type SourceError struct{ Err error }

func (e *SourceError) Error() string { return "ingest: source: " + e.Err.Error() }
func (e *SourceError) Unwrap() error { return e.Err }

// CheckSource validates a source directory for a scan (POST /api/import/scan) without reading
// it: absolute and clean, an existing readable directory, not inside STATE, CACHE or the backup
// root. It returns the in-root information for tier roots.
func (in *Ingester) CheckSource(source string) (*InRoot, error) {
	if !filepath.IsAbs(source) || filepath.Clean(source) != source {
		return nil, ErrNotAbsolute
	}
	st, err := os.Stat(source)
	if err != nil {
		return nil, &SourceError{err}
	}
	if !st.IsDir() {
		return nil, ErrNotDir
	}
	d, err := os.Open(source)
	if err != nil {
		return nil, &SourceError{err}
	}
	d.Close()
	for _, p := range []string{in.cfg.StateDir, in.cfg.CacheDir} {
		if p != "" && within(p, source) {
			return nil, ErrSourceInLocal
		}
	}
	for _, role := range []fsx.Role{fsx.RoleBackup, fsx.RolePreviews} {
		if r, ok := in.cfg.Roots[role]; ok && !r.IsZero() && r.Contains(source) {
			return nil, ErrSourceInLocal
		}
	}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		r, ok := in.cfg.Roots[role]
		if !ok || r.IsZero() || !r.Contains(source) {
			continue
		}
		rel, _ := r.Rel(source)
		return &InRoot{Role: string(role), Folder: rel}, nil
	}
	return nil, nil
}

// within reports whether child is parent or below it, after resolving symlinks where possible.
func within(parent, child string) bool {
	res := func(p string) string {
		p = filepath.Clean(p)
		if r, err := filepath.EvalSymlinks(p); err == nil {
			return r
		}
		return p
	}
	pp, cc := res(parent), res(child)
	if pp == cc {
		return true
	}
	if pp == "/" {
		return true
	}
	return strings.HasPrefix(cc, pp+"/")
}

// ignoredName reports names the import never reads (API.md 7): every name starting with '.'.
func ignoredName(name string) bool { return strings.HasPrefix(name, ".") }

// StartScan validates the request and returns a Scan in state running; run it with Run (C4 runs
// it inside an import_scan job). The scan never writes to the source.
func (in *Ingester) NewScan(req ScanRequest) (*Scan, error) {
	inRoot, err := in.CheckSource(req.Source)
	if err != nil {
		return nil, err
	}
	dest, err := cleanDest(req.DestFolder)
	if err != nil {
		return nil, err
	}
	return &Scan{Source: req.Source, DestFolder: dest, InRoot: inRoot, state: ScanRunning, Hashed: req.Hash == HashAlways}, nil
}

// cleanDest validates a destination folder path (API.md 1.6).
func cleanDest(p string) (string, error) {
	if p == "" {
		return "", nil
	}
	if strings.HasPrefix(p, "/") || strings.HasSuffix(p, "/") {
		return "", &catalog.ParamError{Param: "dest_folder", Message: "must be a relative folder path with no leading or trailing '/'"}
	}
	for _, seg := range strings.Split(p, "/") {
		if seg == "" || seg == "." || seg == ".." || strings.HasPrefix(seg, ".") || !utf8.ValidString(seg) ||
			strings.TrimSpace(seg) != seg || len(seg) > 255 {
			return "", &catalog.ParamError{Param: "dest_folder", Message: fmt.Sprintf("invalid folder name %q", seg)}
		}
	}
	return p, nil
}

// Scan is NewScan followed by Run.
func (in *Ingester) Scan(ctx context.Context, req ScanRequest, p Progress) (*Scan, error) {
	s, err := in.NewScan(req)
	if err != nil {
		return nil, err
	}
	return s, in.RunScan(ctx, s, req.Hash, p)
}

// RunScan walks the source, classifies every file and decides its status. It returns when the
// scan is done, failed or cancelled (ctx).
func (in *Ingester) RunScan(ctx context.Context, s *Scan, mode HashMode, p Progress) (err error) {
	if p == nil {
		p = nopProgress{}
	}
	defer func() {
		s.mu.Lock()
		switch {
		case err == nil:
			s.state = ScanDone
		case ctx.Err() != nil:
			s.state = ScanCancelled
		default:
			s.state = ScanFailed
		}
		s.err = err
		s.mu.Unlock()
	}()
	p.SetUnit("files")
	files, err := in.walk(ctx, s)
	if err != nil {
		return err
	}
	var total int64
	for _, f := range files {
		total += f.Size
	}
	hash := mode == HashAlways || mode == HashAuto && total <= AutoHashLimit
	s.mu.Lock()
	s.Hashed = hash
	s.mu.Unlock()
	return in.classify(ctx, s, files, hash, p)
}

// walk lists the regular files below the source in path order. Directories are read with
// readDirRO (a read-only open that leaves access times alone); nothing else is opened.
func (in *Ingester) walk(ctx context.Context, s *Scan) ([]Item, error) {
	var files []Item
	skipDir := func(abs string) bool {
		for _, p := range []string{in.cfg.StateDir, in.cfg.CacheDir} {
			if p != "" && within(p, abs) {
				return true
			}
		}
		if s.InRoot != nil {
			return false // the whole source is in a root; only its own subtree matters
		}
		for _, r := range in.cfg.Roots {
			if !r.IsZero() && r.Contains(abs) {
				return true
			}
		}
		return false
	}
	var visit func(rel string) error
	visit = func(rel string) error {
		if err := ctx.Err(); err != nil {
			return err
		}
		abs := s.Source
		if rel != "" {
			abs = filepath.Join(s.Source, filepath.FromSlash(rel))
		}
		ents, err := readDirRO(abs)
		if err != nil {
			s.mu.Lock()
			s.errs = append(s.errs, ScanError{Rel: rel, Err: err.Error()})
			s.mu.Unlock()
			if rel == "" {
				return &SourceError{err}
			}
			return nil
		}
		// os.ReadDir sorts by name; byte order of names gives the rel order the contract uses.
		for _, e := range ents {
			if err := ctx.Err(); err != nil {
				return err
			}
			name := e.Name()
			r := name
			if rel != "" {
				r = rel + "/" + name
			}
			if ignoredName(name) {
				s.mu.Lock()
				s.ignored++
				s.mu.Unlock()
				continue
			}
			switch t := e.Type(); {
			case t.IsDir():
				if skipDir(filepath.Join(abs, name)) {
					s.mu.Lock()
					s.skipped++
					s.mu.Unlock()
					continue
				}
				if err := visit(r); err != nil {
					return err
				}
			case t.IsRegular():
				info, err := e.Info()
				if err != nil {
					s.mu.Lock()
					s.errs = append(s.errs, ScanError{Rel: r, Err: err.Error()})
					s.mu.Unlock()
					continue
				}
				files = append(files, Item{Rel: r, Name: name, Size: info.Size(), MTime: info.ModTime(),
					Format: FormatOf(name), DupIndex: -1, Stack: -1})
			default: // symlinks, devices, sockets
				s.mu.Lock()
				s.skipped++
				s.mu.Unlock()
			}
		}
		return nil
	}
	if err := visit(""); err != nil {
		return nil, err
	}
	sort.Slice(files, func(i, j int) bool { return files[i].Rel < files[j].Rel })
	for i := range files {
		files[i].Index = i
	}
	return files, nil
}

// classify hashes or probes each file, in rel order, and assigns statuses and destination names.
func (in *Ingester) classify(ctx context.Context, s *Scan, files []Item, hash bool, p Progress) error {
	// Every pending index owns a distinct slot. The consumer publishes only a
	// contiguous prefix; even a slow first file cannot grow the reorder window.
	const batch = 32
	workers := min(in.cfg.ScanWorkers, len(files))
	window := min(len(files), batch+2*workers)
	work := make(chan int, window)
	ready := make([]chan struct{}, window)
	for i := range ready {
		ready[i] = make(chan struct{}, 1)
		work <- i
	}
	ctx, cancel := context.WithCancel(ctx)
	var wg sync.WaitGroup
	defer func() { cancel(); close(work); wg.Wait() }()
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			var buf []byte
			if hash {
				buf = make([]byte, 256<<10)
			}
			for i := range work {
				if ctx.Err() != nil {
					return
				}
				in.probeFile(ctx, s, &files[i], buf)
				ready[i%window] <- struct{}{}
			}
		}()
	}
	d := newDecider(s.Source, s.DestFolder)
	for start := 0; start < len(files); {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-ready[start%window]:
		}
		// Amortize reader checkout and snapshot setup over already available items.
		// Never wait for a probe or a progress callback inside a catalog view.
		end := start + 1
	drain:
		for end < len(files) && end-start < batch {
			select {
			case <-ready[end%window]:
				end++
			default:
				break drain
			}
		}
		for i := start; i < end && i+window < len(files); i++ {
			work <- i + window
		}
		if err := in.cat.View(ctx, func(conn *sqlite.Conn) error {
			for i := start; i < end; i++ {
				if err := ctx.Err(); err != nil {
					return err
				}
				if err := d.decide(conn, files, i, false); err != nil {
					return err
				}
			}
			return nil
		}); err != nil {
			return err
		}
		s.mu.Lock()
		s.items = files[:end:end]
		s.mu.Unlock()
		p.Progress(int64(end), int64(len(files)), files[end-1].Name)
		start = end
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	s.mu.Lock()
	pairStacks(files)
	s.mu.Unlock()
	return ctx.Err()
}

// The worker exclusively owns f until it signals the ordered consumer.
func (in *Ingester) probeFile(ctx context.Context, s *Scan, f *Item, buf []byte) {
	if f.Size == 0 {
		f.Damaged = DamagedEmpty
		return
	}
	f.Preview = f.Format == FormatJPEG
	container := f.Format.containerParsed() && s.InRoot == nil
	if buf == nil && !container {
		return
	}
	abs := filepath.Join(s.Source, filepath.FromSlash(f.Rel))
	if buf != nil {
		sum, n, err := hashFile(ctx, abs, f.Size, buf)
		switch {
		case err != nil:
			f.ProbeError = err.Error()
		case n != f.Size:
			f.ProbeError = "file changed during the scan"
		default:
			f.SHA, f.HasSHA = sum, true
		}
	}
	if container && ctx.Err() == nil {
		m, err := in.ctl.meta(ctx, abs)
		if err == nil {
			if m.Truncated {
				f.Damaged = DamagedTruncated
			}
			f.Preview = m.Preview != nil
			f.orientation = m.Orientation
		} else {
			var de *DecodeError
			if errors.As(err, &de) && f.ProbeError == "" {
				f.ProbeError = de.Error()
			}
		}
	}
}

// hashFile streams a source file through SHA-256.
func hashFile(ctx context.Context, p string, size int64, buf []byte) ([32]byte, int64, error) {
	var sum [32]byte
	f, err := openSource(p)
	if err != nil {
		return sum, 0, err
	}
	defer f.Close()
	h := sha256.New()
	n, err := io.CopyBuffer(h, io.LimitReader(&ctxReader{ctx: ctx, r: f}, size+1), buf)
	if err != nil {
		return sum, n, err
	}
	copy(sum[:], h.Sum(nil))
	return sum, n, nil
}

type ctxReader struct {
	ctx context.Context
	r   io.Reader
}

func (c *ctxReader) Read(p []byte) (int, error) {
	if err := c.ctx.Err(); err != nil {
		return 0, err
	}
	return c.r.Read(p)
}

// destOf returns the library folder and the cleaned file name a source file lands at.
func destOf(dest, rel string) (folder, name string) {
	dir, name := path.Split(rel)
	dir = strings.TrimSuffix(dir, "/")
	var segs []string
	if dest != "" {
		segs = append(segs, dest)
	}
	if dir != "" {
		for _, s := range strings.Split(dir, "/") {
			segs = append(segs, cleanName(s))
		}
	}
	return strings.Join(segs, "/"), cleanName(name)
}

// cleanName turns a source file or directory name into a valid catalog name (API.md 4.2):
// invalid UTF-8 and control characters become '_', surrounding spaces are trimmed, and the
// name is cut to 255 bytes keeping its extension. Names starting with '.' never get here.
func cleanName(s string) string {
	s = strings.ToValidUTF8(s, "_")
	s = strings.Map(func(r rune) rune {
		if r < 0x20 || r == 0x7f || (r >= 0x80 && r < 0xa0) || r == '/' {
			return '_'
		}
		return r
	}, s)
	s = strings.TrimSpace(s)
	if s == "" || s == "." || s == ".." {
		s = "_"
	}
	if strings.HasPrefix(s, ".") {
		s = "_" + s[1:]
	}
	if len(s) > 255 {
		base, ext := splitExt(s)
		if len(ext) > 32 {
			ext = ""
		}
		cut := 255 - len(ext)
		for cut > 0 && !utf8.RuneStart(base[cut]) {
			cut--
		}
		s = base[:cut] + ext
	}
	return s
}

// withSuffix inserts -n before the extension: L1000123.DNG → L1000123-2.DNG.
func withSuffix(name string, n int) string {
	base, ext := splitExt(name)
	s := fmt.Sprintf("%s-%d%s", base, n, ext)
	if len(s) > 255 {
		cut := 255 - len(s) + len(base)
		for cut > 0 && !utf8.RuneStart(base[cut]) {
			cut--
		}
		s = fmt.Sprintf("%s-%d%s", base[:cut], n, ext)
	}
	return s
}

// libraryFolder is what the catalog holds in one destination folder: names (case-folded) and
// the hash of the asset holding each.
type libraryFolder struct {
	names map[string][32]byte
}

// loadFolder reads the names in the library folder at path (matched case-insensitively, as
// EnsureFolderPath does).
func loadFolder(conn *sqlite.Conn, folder string) (libraryFolder, error) {
	lf := libraryFolder{names: map[string][32]byte{}}
	if folder == "" {
		return lf, nil
	}
	rows := conn.Query(`SELECT a.name_fold, coalesce(a.file_sha256, a.sha256) FROM assets a JOIN folders f ON f.id = a.folder_id
		WHERE f.path_fold = ?`, catalog.Fold(folder))
	for rows.Next() {
		var sha [32]byte
		copy(sha[:], rows.Blob(1))
		lf.names[rows.Text(0)] = sha
	}
	return lf, rows.Err()
}

// decideWith decides every file on an open read connection. excluded[i] marks files the owner
// left out: they keep an empty-file or duplicate status but take no name.
func decideWith(conn *sqlite.Conn, source, dest string, files []Item, excluded []bool) error {
	d := newDecider(source, dest)
	for i := range files {
		if err := d.decide(conn, files, i, excluded != nil && excluded[i]); err != nil {
			return err
		}
	}
	pairStacks(files)
	return nil
}

// decider assigns statuses and names in rel order, one file at a time.
type decider struct {
	source, dest string
	folders      map[string]*libraryFolder
	taken        map[string]map[string]bool // folder → folded names assigned in this scan
	seen         map[[32]byte]int
}

func newDecider(source, dest string) *decider {
	return &decider{source: source, dest: dest, folders: map[string]*libraryFolder{},
		taken: map[string]map[string]bool{}, seen: map[[32]byte]int{}}
}

// decide sets the status, duplicate reference, destination and Import of files[i]; every file
// before i must have been decided already.
func (d *decider) decide(conn *sqlite.Conn, files []Item, i int, excluded bool) error {
	f := &files[i]
	f.DestFolder, f.DestName = destOf(d.dest, f.Rel)
	f.Status, f.DuplicateOf, f.DupIndex, f.Import, f.Stack = "", 0, -1, false, -1
	lf := d.folders[f.DestFolder]
	if lf == nil {
		l, err := loadFolder(conn, f.DestFolder)
		if err != nil {
			return err
		}
		lf = &l
		d.folders[f.DestFolder] = lf
		d.taken[f.DestFolder] = map[string]bool{}
	}
	// 1. empty
	if f.Damaged == DamagedEmpty {
		f.Status = StatusDamaged
		return nil
	}
	// 2. duplicate: same bytes in the library or earlier in this scan
	if f.HasSHA {
		if j, ok := d.seen[f.SHA]; ok {
			f.Status, f.DupIndex = StatusDuplicate, j
			return nil
		}
		id, err := conn.QueryInt64("SELECT id FROM assets WHERE copy_of IS NULL AND (sha256 = ? OR file_sha256 = ?) ORDER BY id LIMIT 1", f.SHA[:], f.SHA[:])
		if err == nil {
			f.Status, f.DuplicateOf = StatusDuplicate, id
			return nil
		}
		if err != sqlite.ErrNoRows {
			return err
		}
	} else if id, ok, err := quickDuplicate(conn, filepath.Join(d.source, filepath.FromSlash(f.Rel)), f.Size, f.MTime); err != nil {
		return err
	} else if ok {
		f.Status, f.DuplicateOf = StatusDuplicate, id
		return nil
	}
	if excluded {
		return nil
	}
	if f.HasSHA {
		d.seen[f.SHA] = i
	}
	f.Import = true
	// 3. truncated, 4. collision, 5. new
	taken := d.taken[f.DestFolder]
	fold := catalog.Fold(f.DestName)
	clash := taken[fold]
	if sha, ok := lf.names[fold]; ok && !(f.HasSHA && sha == f.SHA) {
		clash = true
	}
	if clash {
		for n := 2; ; n++ {
			cand := withSuffix(f.DestName, n)
			cf := catalog.Fold(cand)
			if _, inLib := lf.names[cf]; !inLib && !taken[cf] {
				f.DestName, fold = cand, cf
				break
			}
		}
	}
	taken[fold] = true
	switch {
	case f.Damaged == DamagedTruncated:
		f.Status = StatusDamaged
	case clash:
		f.Status = StatusCollision
	default:
		f.Status = StatusNew
	}
	return nil
}

// quickDuplicate finds an asset imported earlier from the same source path with the same size
// and mtime (an unchanged file of a source imported before).
func quickDuplicate(conn *sqlite.Conn, abs string, size int64, mtime time.Time) (int64, bool, error) {
	id, err := conn.QueryInt64(`SELECT a.id FROM import_files f JOIN assets a ON a.id = coalesce(f.asset_id, f.dup_of)
		WHERE f.source_path = ? AND f.size = ? AND f.mtime_ns = ? AND (f.asset_id IS NOT NULL OR f.dup_of IS NOT NULL)
		LIMIT 1`, abs, size, mtime.UnixNano())
	if err == sqlite.ErrNoRows {
		return 0, false, nil
	}
	return id, err == nil, err
}

// pairStacks links each imported JPEG to an imported RAW with the same base name (final names,
// case-insensitive) in the same destination folder: they become one stack, RAW on top.
func pairStacks(files []Item) {
	raws := map[string]int{}
	for i := range files {
		f := &files[i]
		if f.Import && f.Format == FormatRAW {
			base, _ := splitExt(f.DestName)
			k := f.DestFolder + "\x00" + catalog.Fold(base)
			if _, ok := raws[k]; !ok {
				raws[k] = i
			}
		}
	}
	for i := range files {
		f := &files[i]
		if !f.Import || f.Format != FormatJPEG {
			continue
		}
		base, _ := splitExt(f.DestName)
		if r, ok := raws[f.DestFolder+"\x00"+catalog.Fold(base)]; ok && files[r].Stack < 0 {
			f.Stack, files[r].Stack = r, i
		}
	}
}

// shaHex is the lower-case hex of a hash.
func shaHex(s [32]byte) string { return hex.EncodeToString(s[:]) }
