// Package storagetest is the harness of `make storage-gate` (PLAN 6.12, 10): scratch libraries
// with two tier roots and a backup root, an import stand-in, the checkers of the storage
// invariants (I1-I4, I8), a worker process that can be SIGKILLed at any executor step, and the
// crash matrix that drives it. WP-B4 owns it; WP-E1 extends the gate with it (see
// CrashMatrix and Scenario), and other packages' tests may use Lib for a real engine over
// scratch directories.
//
// Everything works under a directory the caller gives, normally t.TempDir(). Nothing here
// touches the default STATE or CACHE directories or any real mount.
//
// The checkers read the scratch roots directly with package os, on purpose: they must not
// depend on the code they check. This is a test harness over directories it created itself;
// production code reaches a root only through fsx.
package storagetest

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"io/fs"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
)

// Layout is a scratch library on disk:
//
//	<Dir>/state/catalog/okphotos.db, <Dir>/state/inbox/…   STATE
//	<Dir>/cache/                                           CACHE
//	<Dir>/working/, <Dir>/picked/, <Dir>/backup/           the three roots, with markers
//	<Dir>/lib.json                                         the library id
type Layout struct {
	Dir       string
	LibraryID string
	// Roots, when set, places roots outside Dir: role ("working", "picked", "backup") → an
	// absolute directory. `make test-roots` (WP-E1, tests/roots) uses it to put the three roots
	// on the owner's real mounts while STATE and CACHE stay under Dir. Unset roles stay at
	// Dir/<role>. Clone refuses a layout with Roots (it would share the roots).
	Roots map[string]string
}

// Roles of the three roots, as directory names under Layout.Dir.
var rootRoles = []fsx.Role{fsx.RoleWorking, fsx.RolePicked, fsx.RoleBackup}

func (l Layout) StateDir() string    { return filepath.Join(l.Dir, "state") }
func (l Layout) CacheDir() string    { return filepath.Join(l.Dir, "cache") }
func (l Layout) CatalogPath() string { return filepath.Join(l.StateDir(), "catalog", "okphotos.db") }
func (l Layout) RootDir(role string) string {
	if p, ok := l.Roots[role]; ok {
		return p
	}
	return filepath.Join(l.Dir, role)
}

// Create makes the directories of a new scratch library under dir and writes the three root
// markers.
func Create(dir string) (Layout, error) {
	return CreateWithRoots(dir, nil)
}

// CreateWithRoots is Create with some roots placed elsewhere (Layout.Roots): each of those
// directories must exist; the marker is written into it. The roots are recorded in lib.json,
// so Load (and a worker process) finds them again.
func CreateWithRoots(dir string, roots map[string]string) (Layout, error) {
	l := Layout{Dir: dir, LibraryID: fsx.NewLibraryID(), Roots: roots}
	for _, d := range []string{l.StateDir(), l.CacheDir()} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			return l, err
		}
	}
	for _, role := range rootRoles {
		if err := os.MkdirAll(l.RootDir(string(role)), 0o755); err != nil {
			return l, err
		}
		cfg, err := l.RootConfig(role)
		if err != nil {
			return l, err
		}
		if _, err := fsx.InitRoot(cfg); err != nil {
			return l, err
		}
	}
	b, _ := json.Marshal(struct {
		LibraryID string            `json:"library_id"`
		Roots     map[string]string `json:"roots,omitempty"`
	}{l.LibraryID, l.Roots})
	return l, os.WriteFile(filepath.Join(dir, "lib.json"), b, 0o644)
}

// Load reads the layout of a scratch library made by Create (or copied from one).
func Load(dir string) (Layout, error) {
	b, err := os.ReadFile(filepath.Join(dir, "lib.json"))
	if err != nil {
		return Layout{}, err
	}
	var v struct {
		LibraryID string            `json:"library_id"`
		Roots     map[string]string `json:"roots"`
	}
	if err := json.Unmarshal(b, &v); err != nil {
		return Layout{}, err
	}
	return Layout{Dir: dir, LibraryID: v.LibraryID, Roots: v.Roots}, nil
}

// RootConfig is the fsx configuration of one root of the layout.
func (l Layout) RootConfig(role fsx.Role) (fsx.Config, error) {
	var p fsx.RootPath
	if err := p.UnmarshalText([]byte(l.RootDir(string(role)))); err != nil {
		return fsx.Config{}, err
	}
	return fsx.Config{Path: p, LibraryID: l.LibraryID, Role: role}, nil
}

// MarkerFile is the marker of a root of the layout.
func (l Layout) MarkerFile(role string) string {
	return filepath.Join(l.RootDir(role), filepath.FromSlash(fsx.MarkerRel))
}

// Clone copies the whole scratch library to dir (which must not exist or be empty) and returns
// its layout. The library must be closed.
func (l Layout) Clone(dir string) (Layout, error) {
	if len(l.Roots) > 0 {
		return Layout{}, fmt.Errorf("storagetest: a layout with roots outside its directory cannot be cloned")
	}
	if err := copyTree(l.Dir, dir); err != nil {
		return Layout{}, err
	}
	return Layout{Dir: dir, LibraryID: l.LibraryID}, nil
}

func copyTree(src, dst string) error {
	return filepath.WalkDir(src, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(src, p)
		target := filepath.Join(dst, rel)
		info, err := d.Info()
		if err != nil {
			return err
		}
		if d.IsDir() {
			return os.MkdirAll(target, info.Mode().Perm()|0o700)
		}
		if !info.Mode().IsRegular() {
			return nil
		}
		in, err := os.Open(p)
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := os.OpenFile(target, os.O_WRONLY|os.O_CREATE|os.O_EXCL, info.Mode().Perm())
		if err != nil {
			return err
		}
		if _, err := io.Copy(out, in); err != nil {
			out.Close()
			return err
		}
		if err := out.Close(); err != nil {
			return err
		}
		return os.Chtimes(target, info.ModTime(), info.ModTime())
	})
}

// Options configure Open. The zero value gives a quiet engine with fast retries over plain
// fault-injectable roots.
type Options struct {
	// Workers is storage.Config.Workers (default 4).
	Workers int
	// FromEnv opens the roots with fsx.OpenFromEnv, so a worker process takes its fault plan
	// from OKPHOTOS_FSX_FAULTS. Otherwise the roots are fsx.Faulty with an empty plan
	// (Lib.FWorking, Lib.FPicked).
	FromEnv bool
	// StallTimeout and MarkerTTL are the fsx settings (defaults here: 2 s and 20 ms; the
	// worker uses a long MarkerTTL so that its sequence of root calls is deterministic).
	StallTimeout time.Duration
	MarkerTTL    time.Duration
	// Backoff replaces the retry backoff (default here: 10 ms flat).
	Backoff func(attempt int) time.Duration
	// RootPoll is storage.Config.RootPoll (default here: 20 ms).
	RootPoll time.Duration
	// PolicyTick is storage.Config.PolicyTick (0: the engine default of 30 s). Tests that
	// drive a fake clock and call Engine.PolicyTick themselves set it far beyond what they
	// advance, so that the scheduler goroutine does not tick in between.
	PolicyTick time.Duration
	// Settings, AfterBatch, StepHook, Clock, Events, Jobs, Logf go to storage.Config unchanged.
	Settings   func() storage.Settings
	AfterBatch func(batchID int64, sum storage.BatchSummary)
	StepHook   func(storage.StepEvent)
	Clock      storage.Clock
	Events     events.Publisher
	Jobs       *jobs.Manager
	Logf       func(format string, args ...any)
	// OriginalsCap is the cache cap for originals (default: unlimited).
	OriginalsCap int64
	// NoEngine opens the catalog and the roots only.
	NoEngine bool
}

// Lib is an open scratch library.
type Lib struct {
	Layout
	Cat      *catalog.Catalog
	Cache    *cache.Cache
	Working  fsx.Volume
	Picked   fsx.Volume
	FWorking *fsx.Faulty // nil with Options.FromEnv and a plan-less environment
	FPicked  *fsx.Faulty
	Eng      *storage.Engine // not started; nil with Options.NoEngine

	importSeq int
	closed    bool
}

// Open opens the catalog, the cache and the two tier roots of the layout and creates an
// engine over them. The engine is not started.
func (l Layout) Open(o Options) (*Lib, error) {
	lib := &Lib{Layout: l}
	if o.StallTimeout == 0 {
		o.StallTimeout = 2 * time.Second
	}
	if o.MarkerTTL == 0 {
		o.MarkerTTL = 20 * time.Millisecond
	}
	if o.Backoff == nil {
		o.Backoff = func(int) time.Duration { return 10 * time.Millisecond }
	}
	if o.RootPoll == 0 {
		o.RootPoll = 20 * time.Millisecond
	}
	if o.Logf == nil {
		o.Logf = func(string, ...any) {}
	}
	var err error
	if lib.Cat, err = catalog.Open(l.CatalogPath(), nil); err != nil {
		return nil, err
	}
	capb := o.OriginalsCap
	if capb == 0 {
		capb = cache.Unlimited
	}
	if lib.Cache, err = cache.Open(cache.Config{Dir: l.CacheDir(), Caps: map[cache.Kind]int64{cache.Originals: capb}}); err != nil {
		lib.Cat.Close()
		return nil, err
	}
	open := func(role fsx.Role) (fsx.Volume, *fsx.Faulty, error) {
		cfg, err := l.RootConfig(role)
		if err != nil {
			return nil, nil, err
		}
		cfg.StallTimeout, cfg.MarkerTTL = o.StallTimeout, o.MarkerTTL
		if o.FromEnv {
			v, err := fsx.OpenFromEnv(cfg)
			f, _ := v.(*fsx.Faulty)
			return v, f, err
		}
		f, err := fsx.NewFaulty(cfg, fsx.FaultPlan{})
		return f, f, err
	}
	if lib.Working, lib.FWorking, err = open(fsx.RoleWorking); err == nil {
		lib.Picked, lib.FPicked, err = open(fsx.RolePicked)
	}
	if err != nil {
		lib.Cat.Close()
		return nil, err
	}
	if o.NoEngine {
		return lib, nil
	}
	lib.Eng, err = storage.New(storage.Config{
		Catalog: lib.Cat, Cache: lib.Cache, Working: lib.Working, Picked: lib.Picked, StateDir: l.StateDir(),
		Events: o.Events, Jobs: o.Jobs, Settings: o.Settings, Workers: o.Workers, Clock: o.Clock, Backoff: o.Backoff,
		RootPoll: o.RootPoll, StepHook: o.StepHook, AfterBatch: o.AfterBatch, Logf: o.Logf, PolicyTick: o.PolicyTick,
	})
	if err != nil {
		lib.Cat.Close()
		return nil, err
	}
	return lib, nil
}

// Close stops the engine and closes the catalog. Hung faults are released first.
func (l *Lib) Close() error {
	if l.closed {
		return nil
	}
	l.closed = true
	for _, f := range []*fsx.Faulty{l.FWorking, l.FPicked} {
		if f != nil {
			f.Release()
		}
	}
	if l.Eng != nil {
		l.Eng.Close()
	}
	return l.Cat.Close()
}

// Faulty returns the fault-injecting root of a role ("working" or "picked").
func (l *Lib) Faulty(role string) *fsx.Faulty {
	if role == storage.RootPicked {
		return l.FPicked
	}
	return l.FWorking
}

// Content returns size pseudo-random bytes for a seed. The same seed gives the same bytes.
func Content(seed uint64, size int) []byte {
	var s [32]byte
	copy(s[:], fmt.Sprintf("okphotos-gate-%d", seed))
	r := rand.NewChaCha8(s)
	b := make([]byte, size)
	for i := 0; i < size; i += 8 {
		v := r.Uint64()
		for j := 0; j < 8 && i+j < size; j++ {
			b[i+j] = byte(v >> (8 * j))
		}
	}
	return b
}

// Photo is a file to import.
type Photo struct {
	Folder   string // library folder, for example "2026/kyoto"
	Name     string
	Data     []byte
	Damaged  bool
	ImportID string // default "i_00001"
}

// Import does what WP-B5 does for one file before it hands over to the store operation
// (STORAGE.md 13 step 4): the bytes go to STATE/inbox/<import-id>/<sha>.<ext> (through tmp/,
// fsynced), and the asset row is inserted with tier ” and local_state inbox. It returns the
// asset id. No store operation is created: call Eng.Store.
func (l *Lib) Import(ctx context.Context, p Photo) (int64, error) {
	if p.ImportID == "" {
		p.ImportID = "i_00001"
	}
	sum := sha256.Sum256(p.Data)
	final := storage.InboxFile(l.StateDir(), p.ImportID, hex.EncodeToString(sum[:]), p.Name)
	tmpDir := filepath.Join(filepath.Dir(final), "tmp")
	if err := os.MkdirAll(tmpDir, 0o700); err != nil {
		return 0, err
	}
	l.importSeq++
	tmp := filepath.Join(tmpDir, fmt.Sprintf("copy-%d-%d", os.Getpid(), l.importSeq))
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return 0, err
	}
	if _, err := f.Write(p.Data); err == nil {
		err = f.Sync()
	}
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = os.Rename(tmp, final)
	}
	if err != nil {
		os.Remove(tmp)
		return 0, err
	}
	var id int64
	err = l.Cat.Update(ctx, func(tx *catalog.Tx) error {
		folder, err := tx.EnsureFolderPath(p.Folder)
		if err != nil {
			return err
		}
		kind := "raw"
		if ext := strings.ToLower(filepath.Ext(p.Name)); ext == ".jpg" || ext == ".jpeg" {
			kind = "jpeg"
		}
		id, err = tx.InsertAsset(catalog.NewAsset{SHA256: sum, Size: int64(len(p.Data)), Kind: kind, FolderID: folder.ID,
			Name: p.Name, Damaged: p.Damaged, ImportID: p.ImportID, SourcePath: "/media/card/" + p.Name,
			CapturedAt: "2026-12-02T09:41:07", CapturedOffset: "+09:00"})
		return err
	})
	return id, err
}

// ImportStored imports the photos, runs their store operations and waits until all are stored
// in the working tier. The engine must be started.
func (l *Lib) ImportStored(ctx context.Context, photos ...Photo) ([]int64, error) {
	var ids []int64
	for _, p := range photos {
		id, err := l.Import(ctx, p)
		if err != nil {
			return nil, err
		}
		if _, err := l.Eng.Store(ctx, id); err != nil {
			return nil, err
		}
		ids = append(ids, id)
	}
	if err := l.Eng.WaitIdle(ctx); err != nil {
		return nil, err
	}
	for _, id := range ids {
		a, err := l.Cat.Asset(ctx, id)
		if err != nil {
			return nil, err
		}
		if a.Tier != storage.RootWorking {
			return nil, fmt.Errorf("asset %d was not stored: tier %q, pending %+v", id, a.Tier, a.Pending)
		}
	}
	return ids, nil
}

// ApplyAll applies the current plan with every group, demotions included, and waits until the
// engine has nothing live left. It returns the batch id (0 when the plan was empty).
func (l *Lib) ApplyAll(ctx context.Context) (int64, error) {
	p, err := l.Eng.Plan(ctx)
	if err != nil {
		return 0, err
	}
	if p.Totals.Count == 0 {
		return 0, l.Eng.WaitIdle(ctx)
	}
	b, err := l.Eng.Apply(ctx, p.ID, storage.PlanKinds)
	if err != nil {
		return 0, err
	}
	return b.ID, l.Eng.WaitIdle(ctx)
}

// Marks is a shorthand for catalog.SetMarks on one asset.
func (l *Lib) Marks(ctx context.Context, id int64, ch catalog.MarksChange) error {
	_, err := l.Cat.SetMarks(ctx, []int64{id}, ch, false)
	return err
}

// Rate sets the stars of an asset (R1 picks it).
func (l *Lib) Rate(ctx context.Context, id int64, stars int) error {
	return l.Marks(ctx, id, catalog.MarksChange{Rating: &stars})
}

// Flag sets the flag of an asset: "pick", "none" or "reject".
func (l *Lib) Flag(ctx context.Context, id int64, flag string) error {
	return l.Marks(ctx, id, catalog.MarksChange{Flag: &flag})
}

// Label sets the colour label of an asset.
func (l *Lib) Label(ctx context.Context, id int64, label string) error {
	return l.Marks(ctx, id, catalog.MarksChange{Label: &label})
}

// Edit stores a develop edit on an asset (bumps edit_rev and meta_rev).
func (l *Lib) Edit(ctx context.Context, id int64, exposure float64) error {
	_, _, err := l.Cat.PutEdit(ctx, id, catalog.EditWrite{Params: json.RawMessage(fmt.Sprintf(`{"v":1,"exposure":%g}`, exposure))})
	return err
}

// MoveTo moves assets to another library folder (created when missing): desired state only.
func (l *Lib) MoveTo(ctx context.Context, folder string, ids ...int64) error {
	var fid int64
	if err := l.Cat.Update(ctx, func(tx *catalog.Tx) error {
		f, err := tx.EnsureFolderPath(folder)
		fid = f.ID
		return err
	}); err != nil {
		return err
	}
	_, err := l.Cat.MoveAssets(ctx, ids, fid, false)
	return err
}

// Trash sets or clears trashed_at on assets: desired state only.
func (l *Lib) Trash(ctx context.Context, trashed bool, ids ...int64) error {
	_, err := l.Cat.SetTrashed(ctx, ids, trashed, false)
	return err
}

// OpsOf returns the operations of an asset, oldest first.
func (l *Lib) OpsOf(ctx context.Context, asset int64) ([]storage.Op, error) {
	ops, _, err := l.Eng.ListOps(ctx, storage.OpFilter{Asset: asset, Limit: 1000})
	for i, j := 0, len(ops)-1; i < j; i, j = i+1, j-1 {
		ops[i], ops[j] = ops[j], ops[i]
	}
	return ops, err
}

// query runs a read-only statement and hands every row to fn.
func (l *Lib) query(ctx context.Context, sql string, fn func(r *sqlite.Rows), args ...any) error {
	return l.Cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query(sql, args...)
		defer rows.Close()
		for rows.Next() {
			fn(rows)
		}
		return rows.Err()
	})
}

// Quiesce waits until the engine has nothing in flight, nothing that could start, and nothing
// waiting for a retry: what is left is done, failed, blocked, or waiting behind a blocked
// operation. With faults in play that is "the engine did all it can for now".
func (l *Lib) Quiesce(ctx context.Context) error {
	for {
		if err := l.Eng.WaitSettled(ctx); err != nil {
			return err
		}
		c, err := l.Eng.OpCounts(ctx)
		if err != nil {
			return err
		}
		if c[storage.StateRetrying] == 0 && c[storage.StateRunning] == 0 {
			// Settled twice in a row with nothing retrying: a retry that was due in between
			// would have shown as running or retrying.
			if err := l.Eng.WaitSettled(ctx); err != nil {
				return err
			}
			if c2, _ := l.Eng.OpCounts(ctx); c2[storage.StateRetrying] == 0 && c2[storage.StateRunning] == 0 {
				return nil
			}
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(5 * time.Millisecond):
		}
	}
}

// OpLog collects the `op` events of an engine: which states every operation went through and
// with which error codes. Pass it as Options.Events.
type OpLog struct {
	mu     sync.Mutex
	states map[int64][]string // op id → states, in order, without repeats
	codes  map[string]int     // "state/code" → count
	kinds  map[int64]string
}

// NewOpLog returns an empty log.
func NewOpLog() *OpLog {
	return &OpLog{states: map[int64][]string{}, codes: map[string]int{}, kinds: map[int64]string{}}
}

// Publish implements events.Publisher.
func (o *OpLog) Publish(ev events.Event) {
	if ev.Name != events.NameOp {
		return
	}
	b, err := json.Marshal(ev.Data)
	if err != nil {
		return
	}
	var v struct {
		Op storage.Op `json:"op"`
	}
	if json.Unmarshal(b, &v) != nil {
		return
	}
	o.mu.Lock()
	defer o.mu.Unlock()
	st := o.states[v.Op.ID]
	if len(st) == 0 || st[len(st)-1] != v.Op.State {
		o.states[v.Op.ID] = append(st, v.Op.State)
		code := ""
		if v.Op.LastError != nil {
			code = v.Op.LastError.Code
		}
		o.codes[v.Op.State+"/"+code]++
	}
	o.kinds[v.Op.ID] = v.Op.Kind
}

// Saw reports how many times an operation entered state with the given error code ("" for
// none; "*" for any).
func (o *OpLog) Saw(state, code string) int {
	o.mu.Lock()
	defer o.mu.Unlock()
	if code != "*" {
		return o.codes[state+"/"+code]
	}
	n := 0
	for k, c := range o.codes {
		if strings.HasPrefix(k, state+"/") {
			n += c
		}
	}
	return n
}

// Codes returns every "state/code" seen, for messages.
func (o *OpLog) Codes() map[string]int {
	o.mu.Lock()
	defer o.mu.Unlock()
	out := map[string]int{}
	for k, v := range o.codes {
		out[k] = v
	}
	return out
}
