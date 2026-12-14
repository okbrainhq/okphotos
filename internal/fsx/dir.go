package fsx

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

// Root is the contract of STORAGE.md section 5. Every method checks the marker first, runs
// under the watchdog and returns an *Error.
type Root interface {
	Online() error
	Put(rel string, src io.Reader, size int64, mtime time.Time) error
	Fetch(rel string, dst io.Writer) (sha [32]byte, n int64, err error)
	Stat(rel string) (size int64, mtime time.Time, err error)
	Rename(oldRel, newRel string) error
	Remove(rel string) error
	MkdirAll(rel string) error
	Walk(rel string, fn func(rel string, size int64, mtime time.Time) error) error
}

// Volume is a Root plus what the executor, the daemon and the UI need beside the contract
// methods. *Dir and *Faulty implement it.
type Volume interface {
	Root
	// PutPart is Put with the temp name `.<name>.part-<op>` of operation op, so a replay can
	// find and remove its own leftover (RemovePart) before writing again.
	PutPart(op int64, rel string, src io.Reader, size int64, mtime time.Time) error
	// RemovePart removes the leftover temp file of operation op for rel. Missing is success.
	RemovePart(op int64, rel string) error
	// FreeSpace is the free space the file system reports: a hint only.
	FreeSpace() (int64, error)
	// Probe runs the probe of STORAGE.md 5.3.
	Probe(ProbeOptions) ProbeResult
	// State is the current state for the UI; Watch delivers changes.
	State() State
	Watch() (<-chan State, func())
	// Role and LibraryID are those of the configuration.
	Role() Role
	LibraryID() string
	// Path is the root path, for the API (it marshals to JSON).
	Path() RootPath
}

// Defaults (STORAGE.md 5.1).
const (
	DefaultTransfers    = 2
	DefaultStallTimeout = 30 * time.Second
	DefaultMarkerTTL    = 5 * time.Second
	BlockSize           = 1 << 20
)

// Config configures one root.
type Config struct {
	Path         RootPath
	LibraryID    string // 32 lowercase hex characters
	Role         Role
	Transfers    int           // concurrent Put and Fetch calls; 0 selects the host/root default
	StallTimeout time.Duration // watchdog: time without progress; 0 means DefaultStallTimeout
	MarkerTTL    time.Duration // how long a marker check is trusted; 0 means DefaultMarkerTTL
}

func (c *Config) validate() error {
	if c.Path.IsZero() {
		return &RootPathError{Role: c.Role, Reason: ReasonNotAbsolute}
	}
	if !ValidLibraryID(c.LibraryID) {
		return fmt.Errorf("fsx: library id %q is not 32 lowercase hex characters", c.LibraryID)
	}
	if !c.Role.Valid() {
		return fmt.Errorf("fsx: unknown role %q", c.Role)
	}
	if c.Transfers < 0 || c.StallTimeout < 0 || c.MarkerTTL < 0 {
		return errors.New("fsx: negative limit in config")
	}
	if c.Transfers == 0 {
		c.Transfers = DefaultTransfers
		if c.Path.IsOKDisk() && runtime.GOMAXPROCS(0) >= 8 {
			c.Transfers = 6
		}
	}
	if c.StallTimeout == 0 {
		c.StallTimeout = DefaultStallTimeout
	}
	if c.MarkerTTL == 0 {
		c.MarkerTTL = DefaultMarkerTTL
	}
	return nil
}

// Status is the state of a root as the UI shows it (docs/API.md 8.1).
type Status string

const (
	StatusOnline  Status = "online"
	StatusOffline Status = "offline" // marker missing or unreadable, or not checked yet
	StatusForeign Status = "foreign" // a marker of another library or role
	StatusStalled Status = "stalled" // a call exceeded the watchdog and has not returned
)

// State is a snapshot of a root's state.
type State struct {
	Role    Role
	Status  Status
	Since   time.Time
	Reason  string  // why it is not online; empty when online
	Marker  *Marker // the last marker read, if any parsed
	Blocked int     // calls abandoned by the watchdog that have not returned yet
}

// Dir is a Root over a directory path.
type Dir struct {
	cfg                    Config
	root                   string // cleaned absolute path
	hooks                  hooks  // nil in production; set by Faulty
	sem                    chan struct{}
	fetchQueue, writeQueue chan struct{}

	// onOpen, when set (tests), sees the flags of every open(2) on the root.
	onOpen func(path string, flag int)

	markerMu sync.Mutex // serialises marker reads

	mu        sync.Mutex
	checkedAt time.Time // when the cached marker result was obtained
	markerErr error     // cached marker result: nil = online
	marker    *Marker
	status    Status
	since     time.Time
	reason    string
	blocked   int           // abandoned calls still running
	stallCh   chan struct{} // closed when the root becomes stalled
	watchers  map[int]chan State
	nextWatch int
}

var _ Volume = (*Dir)(nil)

// Open returns a Dir for cfg. It makes no system call; the first method call reads the marker.
func Open(cfg Config) (*Dir, error) {
	if err := cfg.validate(); err != nil {
		return nil, err
	}
	return &Dir{
		cfg:        cfg,
		root:       cfg.Path.p,
		sem:        make(chan struct{}, cfg.Transfers),
		fetchQueue: make(chan struct{}, 1),
		writeQueue: make(chan struct{}, 1),
		status:     StatusOffline,
		since:      time.Now(),
		reason:     "not checked yet",
		stallCh:    make(chan struct{}),
	}, nil
}

// Role returns the configured role.
func (d *Dir) Role() Role { return d.cfg.Role }

// LibraryID returns the configured library id.
func (d *Dir) LibraryID() string { return d.cfg.LibraryID }

// Path returns the root path.
func (d *Dir) Path() RootPath { return d.cfg.Path }

// Config returns the effective configuration (defaults filled in).
func (d *Dir) Config() Config { return d.cfg }

func (d *Dir) abs(rel string) string {
	if rel == "" {
		return d.root
	}
	return filepath.Join(d.root, filepath.FromSlash(rel))
}

// ---- state --------------------------------------------------------------------------------

// State returns the current state.
func (d *Dir) State() State {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.stateLocked()
}

func (d *Dir) stateLocked() State {
	return State{Role: d.cfg.Role, Status: d.status, Since: d.since, Reason: d.reason, Marker: d.marker, Blocked: d.blocked}
}

// Watch returns a channel that receives the current state at once and then every change. The
// channel holds one value; a slow reader sees the latest state, not every intermediate one.
// Call the returned function to stop watching.
func (d *Dir) Watch() (<-chan State, func()) {
	ch := make(chan State, 1)
	d.mu.Lock()
	if d.watchers == nil {
		d.watchers = map[int]chan State{}
	}
	id := d.nextWatch
	d.nextWatch++
	d.watchers[id] = ch
	ch <- d.stateLocked()
	d.mu.Unlock()
	var once sync.Once
	return ch, func() {
		once.Do(func() {
			d.mu.Lock()
			delete(d.watchers, id)
			d.mu.Unlock()
		})
	}
}

// setStatusLocked changes the status and notifies watchers when it changed.
func (d *Dir) setStatusLocked(s Status, reason string) {
	if d.blocked > 0 && s != StatusStalled {
		// Stalled wins until every abandoned call has returned.
		d.reason = reason
		return
	}
	if s == d.status && reason == d.reason {
		return
	}
	if s != d.status {
		d.since = time.Now()
	}
	d.status, d.reason = s, reason
	st := d.stateLocked()
	for _, ch := range d.watchers {
		select {
		case ch <- st:
		default:
			select {
			case <-ch:
			default:
			}
			select {
			case ch <- st:
			default:
			}
		}
	}
}

// ---- calls and the watchdog ---------------------------------------------------------------

type callOpts struct {
	ctx      context.Context
	transfer bool // takes a transfer slot (Put, Fetch)
	mutate   bool // writes: needs a fresh marker read, not the cached one
	noMarker bool // InitRoot only
}

// call is one watched unit of work running in its own goroutine.
type call struct {
	ctx        context.Context
	inCallback bool // under d.mu (OKDisk walk)
	d          *Dir
	method     string
	rel        string
	last       atomic.Int64 // unix nanoseconds of the last progress
	abandoned  atomic.Bool
	finished   bool // under d.mu
}

func (c *call) tick() { c.last.Store(time.Now().UnixNano()) }

// admit refuses a call on a stalled root, or on a root whose cached marker check failed and is
// still fresh (then no system call is made at all).
func (d *Dir) admit(o callOpts) (chan struct{}, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.blocked > 0 {
		return nil, ErrStalled
	}
	if !o.noMarker && d.markerErr != nil && time.Since(d.checkedAt) < d.cfg.MarkerTTL {
		return nil, d.markerErr
	}
	return d.stallCh, nil
}

// TransferLimit reports the effective shared cap, including server re-reads.
func (d *Dir) TransferLimit() int { return cap(d.sem) }

// For OKDisk let just one waiter per class approach the shared semaphore.
// A fetch need not queue behind every store worker (or vice versa). No idle
// slot is reserved, and a watchdog-abandoned call keeps its real slot until
// its underlying I/O exits. Local volumes keep their single FIFO.
func (d *Dir) acquire(ctx context.Context, method string, stall <-chan struct{}) error {
	if d.cfg.Path.IsOKDisk() {
		gate := d.writeQueue
		if method == "fetch" || method == "batch" {
			gate = d.fetchQueue
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-stall:
			return ErrStalled
		case gate <- struct{}{}:
		}
		defer func() { <-gate }()
	}
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-stall:
		return ErrStalled
	case d.sem <- struct{}{}:
		// A ready semaphore can win the select against an already cancelled caller.
		if err := ctx.Err(); err != nil {
			<-d.sem
			return err
		}
		return nil
	}
}

// run executes fn under the marker check, the transfer limit and the watchdog.
func (d *Dir) run(method, rel string, o callOpts, fn func(c *call) error) error {
	if o.ctx == nil {
		o.ctx = context.Background()
	}
	if err := o.ctx.Err(); err != nil {
		return err
	}
	stallCh, err := d.admit(o)
	if err != nil {
		return d.wrap(method, rel, "", err)
	}
	if o.transfer {
		if err := d.acquire(o.ctx, method, stallCh); err != nil {
			if err == ErrStalled {
				return d.wrap(method, rel, "", err)
			}
			return err
		}
		d.mu.Lock()
		stalled := d.blocked > 0
		d.mu.Unlock()
		if stalled {
			<-d.sem
			return d.wrap(method, rel, "", ErrStalled)
		}
	}
	c := &call{d: d, method: method, rel: rel}
	remote := d.Path().IsOKDisk()
	ctx, cancel := context.WithCancel(o.ctx)
	defer cancel()
	c.ctx = ctx
	c.tick()
	if d.hooks != nil {
		d.hooks.beginCall(d, method, rel)
	}
	done := make(chan error, 1)
	go func() {
		var err error
		// OKDisk checks the marker in the operation itself, including writes.
		if err = c.ctx.Err(); err == nil && !o.noMarker && (!remote || method == "online") {
			err = c.checkMarker(o.mutate)
		}
		if err == nil {
			err = fn(c)
			if remote && !o.noMarker && method != "online" {
				if o.ctx.Err() == nil || err == nil {
					d.diskStatus(err)
				}
			}
			if !remote && err != nil && !o.noMarker && needsMarkerRecheck(err) {
				// A mount may have gone away. InitRoot is the exception: the marker
				// doesn't exist yet, so rechecking it would hide the write error.
				if merr := c.checkMarker(true); merr != nil {
					err = merr
				}
			}
		}
		if o.transfer {
			<-d.sem
		}
		d.finish(c)
		done <- err
	}()
	timeout := d.cfg.StallTimeout
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	for {
		select {
		case err := <-done:
			if d.hooks != nil {
				d.hooks.endCall(d, method, rel, err)
			}
			if stop, ok := err.(*walkStop); ok {
				return stop.error
			}
			if err != nil {
				return d.wrap(method, rel, "", err)
			}
			return nil
		case <-timer.C:
			idle := time.Since(time.Unix(0, c.last.Load()))
			if idle < timeout {
				timer.Reset(timeout - idle)
				continue
			}
			if d.abandon(c) {
				return d.wrap(method, rel, "", ErrStalled)
			}
			// A walk callback may be running or have just finished.
			timer.Reset(timeout)
		}
	}
}

// abandon marks the root stalled because c made no progress. It returns false when c has
// already finished (its result wins).
func (d *Dir) abandon(c *call) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	if c.finished || c.inCallback || (c.ctx != nil && time.Since(time.Unix(0, c.last.Load())) < d.cfg.StallTimeout) {
		return false
	}
	c.abandoned.Store(true)
	if d.blocked == 0 {
		close(d.stallCh)
	}
	d.blocked++
	d.setStatusLocked(StatusStalled, fmt.Sprintf("%s %s made no progress for %s", c.method, c.rel, d.cfg.StallTimeout))
	return true
}

// finish records that c returned. When the last abandoned call returns, the root leaves the
// stalled state: the marker cache is dropped, so the next call (or the check started here)
// must pass a fresh marker read before the root is online again.
func (d *Dir) finish(c *call) {
	d.mu.Lock()
	c.finished = true
	recovered := false
	if c.abandoned.Load() {
		d.blocked--
		if d.blocked == 0 {
			d.stallCh = make(chan struct{})
			d.checkedAt = time.Time{}
			d.markerErr = nil
			d.setStatusLocked(StatusOffline, "recovering from a stall: waiting for a marker check")
			recovered = true
		}
	}
	d.mu.Unlock()
	if recovered && !(d.Path().IsOKDisk() && c.method == "online") {
		go d.Online() //nolint:errcheck // the result updates the state
	}
}

// needsMarkerRecheck: errors after which the marker is read again before answering.
func needsMarkerRecheck(err error) bool {
	if errors.Is(err, ErrOffline) || errors.Is(err, ErrStalled) || errors.Is(err, errAbandoned) ||
		errors.Is(err, ErrExists) || errors.Is(err, ErrBadPath) ||
		errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return false // an unmounted (empty) directory cannot produce these
	}
	var ue userError
	return !errors.As(err, &ue)
}

// userError marks errors that come from the caller's side (source reader, destination writer,
// Walk callback) rather than from the root; they do not trigger a marker re-check.
type userError struct{ err error }

func (u userError) Error() string { return u.err.Error() }
func (u userError) Unwrap() error { return u.err }

// wrap turns err into an *Error for method on rel, keeping the step and sentinel it carries.
func (d *Dir) wrap(method, rel, step string, err error) error {
	var ue userError
	if errors.As(err, &ue) {
		return &Error{Op: method, Role: d.cfg.Role, Rel: rel, Step: step, Err: ue.err}
	}
	var fe *Error
	if errors.As(err, &fe) {
		e := *fe
		e.Op, e.Rel = method, rel
		if e.Step == "" {
			e.Step = step
		}
		return &e
	}
	e := &Error{Op: method, Role: d.cfg.Role, Rel: rel, Step: step}
	if isSentinel(err) {
		e.Kind = err
	} else {
		e.Kind, e.Err = kindOf(err), err
	}
	return e
}

func isSentinel(err error) bool {
	for _, s := range []error{ErrOffline, ErrStalled, ErrExists, ErrNotExist, ErrBadPath, ErrShortWrite,
		ErrShortRead, ErrRenameFailed, ErrForeignRoot, ErrMismatch} {
		if err == s {
			return true
		}
	}
	return false
}

// kindOf maps a system error to a sentinel.
func kindOf(err error) error {
	for _, s := range []error{ErrExists, ErrNotExist, ErrBadPath, ErrShortWrite, ErrShortRead, ErrRenameFailed, ErrMismatch} {
		if errors.Is(err, s) {
			return nil // already carried inside err
		}
	}
	switch {
	case errors.Is(err, fs.ErrNotExist):
		return ErrNotExist
	case errors.Is(err, fs.ErrExist):
		return ErrExists
	case errors.Is(err, io.ErrShortWrite):
		return ErrShortWrite
	case errors.Is(err, syscall.ENOTDIR):
		return ErrBadPath
	}
	return nil
}

// stepErr is the error of a failed step: it remembers the step name.
func (c *call) stepErr(step string, err error) error {
	if err == nil {
		return nil
	}
	if errors.Is(err, errAbandoned) || errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return err
	}
	var fe *Error
	if errors.As(err, &fe) {
		return err
	}
	if isSentinel(err) {
		return &Error{Op: c.method, Role: c.d.cfg.Role, Rel: c.rel, Step: step, Kind: err}
	}
	return &Error{Op: c.method, Role: c.d.cfg.Role, Rel: c.rel, Step: step, Kind: kindOf(err), Err: err}
}

// step runs one system call (or one block of a transfer) of the call. Hooks see it before and
// after; progress is recorded when it returns. A call that the watchdog abandoned starts no
// new step.
func (c *call) step(name, path string, fn func(in inject) error) error {
	if c.abandoned.Load() {
		return errAbandoned
	}
	var in inject
	if h := c.d.hooks; h != nil {
		var err error
		in, err = h.before(c, name, path)
		if err != nil {
			c.tick()
			return c.stepErr(name, err)
		}
		if c.abandoned.Load() {
			return errAbandoned
		}
	}
	err := fn(in)
	c.tick()
	if h := c.d.hooks; h != nil {
		h.after(c, name, path, err)
	}
	return c.stepErr(name, err)
}

// ---- marker check -------------------------------------------------------------------------

// checkMarker returns nil when the marker is good. A cached good result younger than the TTL is
// used unless fresh is set (writes always read the marker again: a mount can vanish between two
// calls, and I8 says nothing may be written then). A bad cached result is honoured by admit.
func (c *call) checkMarker(fresh bool) error {
	d := c.d
	d.mu.Lock()
	cached := !d.checkedAt.IsZero() && time.Since(d.checkedAt) < d.cfg.MarkerTTL
	cachedErr := d.markerErr
	d.mu.Unlock()
	if cached && (cachedErr != nil || !fresh) {
		return cachedErr
	}
	d.markerMu.Lock()
	defer d.markerMu.Unlock()
	if !fresh {
		// Another call may have refreshed it while we waited.
		d.mu.Lock()
		if !d.checkedAt.IsZero() && time.Since(d.checkedAt) < d.cfg.MarkerTTL {
			err := d.markerErr
			d.mu.Unlock()
			return err
		}
		d.mu.Unlock()
	}
	var raw []byte
	var err error
	if d.Path().IsOKDisk() {
		var b bytes.Buffer
		_, _, err = c.fetchRemote(MarkerRel, &b)
		raw = b.Bytes()
		if errors.Is(err, ErrNotExist) {
			err = fs.ErrNotExist
		}
	} else {
		err = c.step("marker", d.abs(MarkerRel), func(inject) error {
			b, err := d.readSmall(d.abs(MarkerRel), maxMarkerSize)
			raw = b
			return err
		})
	}
	if errors.Is(err, errAbandoned) || errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return err
	}
	var m *Marker
	var prob *markerProblem
	if err != nil {
		prob = &markerProblem{reason: "marker unreadable", cause: err}
		if errors.Is(err, fs.ErrNotExist) {
			prob = &markerProblem{reason: "marker missing", missing: true}
		}
	} else {
		m, prob = parseMarker(raw, d.cfg.LibraryID, d.cfg.Role)
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	d.checkedAt = time.Now()
	if m != nil {
		d.marker = m
	}
	if prob == nil {
		d.markerErr = nil
		d.setStatusLocked(StatusOnline, "")
		return nil
	}
	d.markerErr = &Error{Op: "marker", Role: d.cfg.Role, Rel: MarkerRel, Kind: ErrOffline, Err: prob}
	if prob.foreign {
		d.setStatusLocked(StatusForeign, prob.Error())
	} else {
		d.setStatusLocked(StatusOffline, prob.Error())
	}
	return d.markerErr
}

// readSmall reads a small file in one open (marker).
func (d *Dir) readSmall(path string, limit int64) ([]byte, error) {
	f, err := d.openFile(path, os.O_RDONLY, 0)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(b)) > limit {
		return nil, errors.New("marker too large")
	}
	return b, nil
}

// openFile is the only open(2) of a path under a root.
func (d *Dir) openFile(path string, flag int, perm os.FileMode) (*os.File, error) {
	if d.onOpen != nil {
		d.onOpen(path, flag)
	}
	return os.OpenFile(path, flag, perm)
}

// Online returns nil or ErrOffline / ErrStalled from the cached marker check, refreshing it
// when it is older than the TTL.
func (d *Dir) Online() error {
	return d.run("online", "", callOpts{}, func(*call) error { return nil })
}
