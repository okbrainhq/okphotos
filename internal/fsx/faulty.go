package fsx

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
)

// inject is what a fault asks the step itself to do.
type inject struct {
	short bool // put.write: write half the block; fetch.read: behave as end of file
}

// hooks is the seam Faulty uses. A nil hooks (production) costs one comparison per step.
type hooks interface {
	before(c *call, step, path string) (inject, error)
	after(c *call, step, path string, err error)
	beginCall(d *Dir, method, rel string)
	endCall(d *Dir, method, rel string, err error)
}

// FaultKind names a fault.
type FaultKind string

const (
	// FaultError makes the step fail with Errno (default EIO) without running it.
	FaultError FaultKind = "error"
	// FaultShortWrite: on put.write, half the block is written and the write reports a short
	// write.
	FaultShortWrite FaultKind = "short_write"
	// FaultShortRead: on fetch.read, the file appears to end here.
	FaultShortRead FaultKind = "short_read"
	// FaultDelay sleeps Delay before the step (no progress meanwhile, so a delay longer than
	// the watchdog time trips it).
	FaultDelay FaultKind = "delay"
	// FaultHang blocks the step until Faulty.Release is called (or forever).
	FaultHang FaultKind = "hang"
	// FaultVanishMarker deletes the marker file before the step, as when a mount goes away.
	// Faulty.RestoreMarker puts it back.
	FaultVanishMarker FaultKind = "vanish_marker"
	// FaultForeignMarker replaces the marker with one of another library before the step.
	FaultForeignMarker FaultKind = "foreign_marker"
	// FaultLoseWrite: a Put matching Path succeeds (clean fsync, close and rename), and then,
	// before the AfterCalls-th later call on the root (default the next one), the file is
	// removed (Lose "absent", default) or cut to half its size (Lose "short"). This is the
	// mount that acknowledged a write and lost it. Step is ignored.
	FaultLoseWrite FaultKind = "lose_write"
	// FaultRefuseRename makes a rename step (put.rename, rename.rename) fail with Errno
	// (default EXDEV) without renaming.
	FaultRefuseRename FaultKind = "refuse_rename"
	// FaultKill sends SIGKILL to the process before (When "before", default) or after the
	// step. The fault is logged first (and the log fsynced).
	FaultKill FaultKind = "kill"
	// FaultStop sends SIGSTOP to the process before or after the step; the test driver
	// inspects the scratch directory, then sends SIGKILL or SIGCONT.
	FaultStop FaultKind = "stop"
)

// Fault is one rule of a FaultPlan.
type Fault struct {
	Kind FaultKind `json:"kind"`
	// Step is a step name (see Steps) or a path.Match pattern such as "put.*". Empty means
	// "*", except for short_write (put.write), short_read (fetch.read) and refuse_rename
	// (*.rename).
	Step string `json:"step,omitempty"`
	// Path is a path.Match pattern on the rel of the call ("*" does not cross "/"; use "**"
	// for any rel); empty matches every call.
	Path string `json:"path,omitempty"`
	// Method limits the rule to calls of one method (put, fetch, stat, rename, remove,
	// remove_part, mkdir, walk, online, statfs); empty matches all.
	Method string `json:"method,omitempty"`
	// Role limits the rule to one root when a plan is shared by several Faulty roots.
	Role Role `json:"role,omitempty"`
	// Nth: the rule first fires on the Nth matching step (1-based; 0 means 1).
	Nth int `json:"nth,omitempty"`
	// Count: how many times it fires from then on (0 means once; -1 every time).
	Count int `json:"count,omitempty"`
	// Errno for error and refuse_rename: "EIO", "ENOSPC", "ENOTCONN", "ESTALE", "ETIMEDOUT",
	// "EXDEV", "EACCES", "EPERM", "EROFS", "ENAMETOOLONG", "ENOENT", "EEXIST".
	Errno string `json:"errno,omitempty"`
	// Delay for delay, as a Go duration ("250ms").
	Delay string `json:"delay,omitempty"`
	// When for kill and stop: "before" (default) or "after".
	When string `json:"when,omitempty"`
	// Lose for lose_write: "absent" (default) or "short".
	Lose string `json:"lose,omitempty"`
	// AfterCalls for lose_write: the damage is done just before this later call (default 1).
	AfterCalls int `json:"after_calls,omitempty"`
}

// FaultPlan is a list of faults. It can be built in Go, or loaded from JSON through the
// environment (EnvFaults) so that a separate process (a test daemon that gets SIGKILLed) runs
// with it.
type FaultPlan struct {
	Faults []Fault `json:"faults"`
	// Log, when set, is a file to which every fired fault is appended as one JSON line (and
	// fsynced) before it acts, so the parent of a killed process knows where it died.
	Log string `json:"log,omitempty"`
}

// Environment variables read by LoadFaultPlanEnv.
const (
	// EnvFaults holds a FaultPlan as JSON, or "@" followed by the path of a JSON file.
	EnvFaults = "OKPHOTOS_FSX_FAULTS"
	// EnvFaultsLog overrides the plan's Log.
	EnvFaultsLog = "OKPHOTOS_FSX_FAULTS_LOG"
)

// ParseFaultPlan parses and checks a JSON plan.
func ParseFaultPlan(b []byte) (FaultPlan, error) {
	var p FaultPlan
	dec := json.NewDecoder(strings.NewReader(string(b)))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&p); err != nil {
		return FaultPlan{}, fmt.Errorf("fsx: fault plan: %w", err)
	}
	return p, p.check()
}

// LoadFaultPlanEnv reads EnvFaults. ok is false when it is not set.
func LoadFaultPlanEnv() (plan FaultPlan, ok bool, err error) {
	v := os.Getenv(EnvFaults)
	if v == "" {
		return FaultPlan{}, false, nil
	}
	b := []byte(v)
	if strings.HasPrefix(v, "@") {
		if b, err = os.ReadFile(v[1:]); err != nil {
			return FaultPlan{}, true, fmt.Errorf("fsx: fault plan: %w", err)
		}
	}
	plan, err = ParseFaultPlan(b)
	if l := os.Getenv(EnvFaultsLog); l != "" {
		plan.Log = l
	}
	return plan, true, err
}

// OpenFromEnv opens cfg as a Faulty root when EnvFaults is set, and as a plain Dir otherwise.
// It is meant for test daemons and helper processes; production code calls Open.
func OpenFromEnv(cfg Config) (Volume, error) {
	plan, ok, err := LoadFaultPlanEnv()
	if err != nil {
		return nil, err
	}
	if !ok {
		return Open(cfg)
	}
	return NewFaulty(cfg, plan)
}

var errnoNames = map[string]syscall.Errno{
	"EIO": syscall.EIO, "ENOSPC": syscall.ENOSPC, "ENOTCONN": syscall.ENOTCONN, "ESTALE": syscall.ESTALE,
	"ETIMEDOUT": syscall.ETIMEDOUT, "EXDEV": syscall.EXDEV, "EACCES": syscall.EACCES, "EPERM": syscall.EPERM,
	"EROFS": syscall.EROFS, "ENAMETOOLONG": syscall.ENAMETOOLONG, "ENOENT": syscall.ENOENT,
	"EEXIST": syscall.EEXIST, "EINVAL": syscall.EINVAL, "EBUSY": syscall.EBUSY,
}

func (p FaultPlan) check() error {
	for i, f := range p.Faults {
		if err := f.check(); err != nil {
			return fmt.Errorf("fsx: fault %d: %w", i, err)
		}
	}
	return nil
}

func (f Fault) check() error {
	switch f.Kind {
	case FaultError, FaultShortWrite, FaultShortRead, FaultDelay, FaultHang, FaultVanishMarker,
		FaultForeignMarker, FaultLoseWrite, FaultRefuseRename, FaultKill, FaultStop:
	default:
		return fmt.Errorf("unknown kind %q", f.Kind)
	}
	if f.Errno != "" {
		if _, ok := errnoNames[f.Errno]; !ok {
			return fmt.Errorf("unknown errno %q", f.Errno)
		}
	}
	if f.Kind == FaultDelay {
		if _, err := time.ParseDuration(f.Delay); err != nil {
			return fmt.Errorf("delay: %w", err)
		}
	}
	for _, pat := range []string{f.Step, f.Path} {
		if pat != "" && pat != "**" {
			if _, err := path.Match(pat, ""); err != nil {
				return fmt.Errorf("pattern %q: %w", pat, err)
			}
		}
	}
	if f.When != "" && f.When != "before" && f.When != "after" {
		return fmt.Errorf("when %q", f.When)
	}
	if f.Lose != "" && f.Lose != "absent" && f.Lose != "short" {
		return fmt.Errorf("lose %q", f.Lose)
	}
	if f.Count < -1 || f.Nth < 0 || f.AfterCalls < 0 {
		return errors.New("negative nth, count or after_calls")
	}
	return nil
}

// FiredFault records one fault that acted.
type FiredFault struct {
	Index  int       `json:"index"` // position in the plan
	Kind   FaultKind `json:"kind"`
	Role   Role      `json:"role"`
	Method string    `json:"method"`
	Rel    string    `json:"rel"`
	Step   string    `json:"step"`
	When   string    `json:"when,omitempty"`
	At     time.Time `json:"at"`
	PID    int       `json:"pid"`
}

// Faulty is a Dir over a scratch directory with fault injection (STORAGE.md 5.5). It is a
// Volume, so it can stand in for a Dir anywhere. Tests only.
type Faulty struct {
	*Dir
	inj *injector
}

var _ Volume = (*Faulty)(nil)

func (f *Faulty) fsxDir() *Dir {
	if f == nil {
		return nil
	}
	return f.Dir
}

// NewFaulty opens cfg as a Dir with the faults of plan.
func NewFaulty(cfg Config, plan FaultPlan) (*Faulty, error) {
	if err := plan.check(); err != nil {
		return nil, err
	}
	d, err := Open(cfg)
	if err != nil {
		return nil, err
	}
	inj := &injector{d: d, release: make(chan struct{})}
	inj.setPlan(plan)
	d.hooks = inj
	return &Faulty{Dir: d, inj: inj}, nil
}

// SetPlan replaces the plan (and resets the counters).
func (f *Faulty) SetPlan(p FaultPlan) error {
	if err := p.check(); err != nil {
		return err
	}
	f.inj.setPlan(p)
	return nil
}

// Add appends faults to the plan.
func (f *Faulty) Add(faults ...Fault) error {
	for _, x := range faults {
		if err := x.check(); err != nil {
			return err
		}
	}
	f.inj.mu.Lock()
	defer f.inj.mu.Unlock()
	for _, x := range faults {
		f.inj.rules = append(f.inj.rules, &rule{Fault: x})
	}
	return nil
}

// Clear removes every fault (pending lost writes are dropped too) and releases hangs.
func (f *Faulty) Clear() {
	f.inj.setPlan(FaultPlan{Log: f.inj.log})
	f.Release()
}

// Release unblocks every step held by a hang fault, now and later.
func (f *Faulty) Release() {
	f.inj.mu.Lock()
	defer f.inj.mu.Unlock()
	select {
	case <-f.inj.release:
	default:
		close(f.inj.release)
	}
}

// Rearm makes later hang faults block again after a Release.
func (f *Faulty) Rearm() {
	f.inj.mu.Lock()
	defer f.inj.mu.Unlock()
	select {
	case <-f.inj.release:
		f.inj.release = make(chan struct{})
	default:
	}
}

// RestoreMarker puts back a marker removed or replaced by vanish_marker or foreign_marker.
func (f *Faulty) RestoreMarker() error {
	f.inj.mu.Lock()
	saved := f.inj.savedMarker
	f.inj.mu.Unlock()
	if saved == nil {
		return errors.New("fsx: no marker saved")
	}
	p := f.Dir.abs(MarkerRel)
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	return os.WriteFile(p, saved, 0o644)
}

// Fired returns the faults that acted so far.
func (f *Faulty) Fired() []FiredFault {
	f.inj.mu.Lock()
	defer f.inj.mu.Unlock()
	return append([]FiredFault(nil), f.inj.fired...)
}

// OnKill replaces the SIGKILL / SIGSTOP of kill and stop faults (in-process tests). The
// function runs in the step's goroutine; returning from it lets the step go on.
func (f *Faulty) OnKill(fn func(FiredFault)) {
	f.inj.mu.Lock()
	defer f.inj.mu.Unlock()
	f.inj.onKill = fn
}

// ---- the injector -----------------------------------------------------------------------

type rule struct {
	Fault
	seen  int
	fired int
}

type pendingLoss struct {
	abs       string
	short     bool
	countdown int
}

type injector struct {
	d           *Dir
	mu          sync.Mutex
	rules       []*rule
	log         string
	fired       []FiredFault
	release     chan struct{}
	savedMarker []byte
	pending     []*pendingLoss
	onKill      func(FiredFault)
}

func (in *injector) setPlan(p FaultPlan) {
	in.mu.Lock()
	defer in.mu.Unlock()
	in.rules = nil
	for _, f := range p.Faults {
		in.rules = append(in.rules, &rule{Fault: f})
	}
	in.log = p.Log
	in.pending = nil
}

func matchPat(pat, s string) bool {
	if pat == "" || pat == "**" {
		return true
	}
	ok, _ := path.Match(pat, s)
	return ok
}

// match finds the rules accepted by want that fire at this point, and counts the match.
func (in *injector) match(method, rel, step string, want func(*rule) bool) []int {
	var out []int
	for i, r := range in.rules {
		if !want(r) || (r.Role != "" && r.Role != in.d.cfg.Role) || (r.Method != "" && r.Method != method) {
			continue
		}
		if r.Kind != FaultLoseWrite && !matchPat(r.stepPattern(), step) {
			continue
		}
		if r.Kind == FaultRefuseRename && !strings.HasSuffix(step, ".rename") {
			continue
		}
		if !matchPat(r.Path, rel) {
			continue
		}
		r.seen++
		nth := r.Nth
		if nth == 0 {
			nth = 1
		}
		if r.seen < nth {
			continue
		}
		limit := r.Count
		if limit == 0 {
			limit = 1
		}
		if limit > 0 && r.fired >= limit {
			continue
		}
		r.fired++
		out = append(out, i)
	}
	return out
}

// stepPattern is Step, or the step a kind applies to when Step is empty.
func (r *rule) stepPattern() string {
	if r.Step != "" {
		return r.Step
	}
	switch r.Kind {
	case FaultShortWrite:
		return "put.write"
	case FaultShortRead:
		return "fetch.read"
	case FaultRefuseRename:
		return "*.rename"
	}
	return "*"
}

func isKillAfter(r *rule) bool {
	return (r.Kind == FaultKill || r.Kind == FaultStop) && r.When == "after"
}

func (in *injector) record(i int, method, rel, step, when string) FiredFault {
	ff := FiredFault{Index: i, Kind: in.rules[i].Kind, Role: in.d.cfg.Role, Method: method, Rel: rel, Step: step,
		When: when, At: time.Now().UTC(), PID: os.Getpid()}
	in.fired = append(in.fired, ff)
	if in.log != "" {
		if f, err := os.OpenFile(in.log, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644); err == nil {
			b, _ := json.Marshal(ff)
			f.Write(append(b, '\n'))
			f.Sync()
			f.Close()
		}
	}
	return ff
}

func (in *injector) before(c *call, step, p string) (inject, error) {
	in.mu.Lock()
	idx := in.match(c.method, c.rel, step, func(r *rule) bool { return r.Kind != FaultLoseWrite && !isKillAfter(r) })
	rules := make([]*rule, len(idx))
	ffs := make([]FiredFault, len(idx))
	for j, i := range idx {
		rules[j] = in.rules[i]
		ffs[j] = in.record(i, c.method, c.rel, step, "before")
	}
	release, onKill := in.release, in.onKill
	in.mu.Unlock()

	var res inject
	for j, r := range rules {
		switch r.Kind {
		case FaultError:
			return res, &os.PathError{Op: step, Path: p, Err: in.errno(r.Errno, syscall.EIO)}
		case FaultRefuseRename:
			return res, &os.PathError{Op: step, Path: p, Err: in.errno(r.Errno, syscall.EXDEV)}
		case FaultShortWrite, FaultShortRead:
			res.short = true
		case FaultDelay:
			dl, _ := time.ParseDuration(r.Delay)
			time.Sleep(dl)
		case FaultHang:
			<-release
		case FaultVanishMarker:
			in.vanish(false)
		case FaultForeignMarker:
			in.vanish(true)
		case FaultKill, FaultStop:
			kill(r.Kind, ffs[j], onKill)
		}
	}
	return res, nil
}

func (in *injector) after(c *call, step, p string, err error) {
	in.mu.Lock()
	idx := in.match(c.method, c.rel, step, isKillAfter)
	kinds := make([]FaultKind, len(idx))
	ffs := make([]FiredFault, len(idx))
	for j, i := range idx {
		kinds[j] = in.rules[i].Kind
		ffs[j] = in.record(i, c.method, c.rel, step, "after")
	}
	onKill := in.onKill
	in.mu.Unlock()
	for j := range idx {
		kill(kinds[j], ffs[j], onKill)
	}
}

func (in *injector) errno(name string, def syscall.Errno) syscall.Errno {
	if e, ok := errnoNames[name]; ok {
		return e
	}
	return def
}

// vanish removes the marker (or replaces it with a foreign one), keeping the original bytes.
func (in *injector) vanish(foreign bool) {
	p := in.d.abs(MarkerRel)
	b, err := os.ReadFile(p)
	if err == nil {
		in.mu.Lock()
		in.savedMarker = b
		in.mu.Unlock()
	}
	if !foreign {
		os.Remove(p)
		return
	}
	m := Marker{Format: MarkerFormat, Version: MarkerVersion, LibraryID: NewLibraryID(), Role: in.d.cfg.Role,
		CreatedAt: time.Now().UTC().Truncate(time.Second)}
	nb, _ := json.Marshal(m)
	os.WriteFile(p, nb, 0o644)
}

func kill(kind FaultKind, ff FiredFault, onKill func(FiredFault)) {
	if onKill != nil {
		onKill(ff)
		return
	}
	if kind == FaultStop {
		stopSelf()
		return
	}
	syscall.Kill(os.Getpid(), syscall.SIGKILL)
	select {} // the signal is on its way
}

func (in *injector) beginCall(d *Dir, method, rel string) {
	in.mu.Lock()
	var due []*pendingLoss
	keep := in.pending[:0]
	for _, p := range in.pending {
		p.countdown--
		if p.countdown <= 0 {
			due = append(due, p)
		} else {
			keep = append(keep, p)
		}
	}
	in.pending = keep
	in.mu.Unlock()
	for _, p := range due {
		if p.short {
			if fi, err := os.Stat(p.abs); err == nil {
				os.Truncate(p.abs, fi.Size()/2)
			}
		} else {
			os.Remove(p.abs)
		}
	}
}

func (in *injector) endCall(d *Dir, method, rel string, err error) {
	if err != nil || method != "put" {
		return
	}
	in.mu.Lock()
	defer in.mu.Unlock()
	for _, i := range in.match(method, rel, "", func(r *rule) bool { return r.Kind == FaultLoseWrite }) {
		r := in.rules[i]
		in.record(i, method, rel, "", "")
		n := r.AfterCalls
		if n == 0 {
			n = 1
		}
		in.pending = append(in.pending, &pendingLoss{abs: d.abs(rel), short: r.Lose == "short", countdown: n})
	}
}
