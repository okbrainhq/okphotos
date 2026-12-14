package reconcile

import (
	"sync"

	"okphotos/internal/storage"
)

// Sessions hands out one Reconciler per open library session. The daemon opens a new engine
// over new roots when the root paths change and after a restore; each engine gets its own
// Reconciler (and with it its adopter). Base holds what every session shares (Jobs, Describe,
// Settings, DeepRate, Busy, Logf); For fills in the session's catalog, cache, engine, roots,
// STATE and events.
type Sessions struct {
	Base Config

	mu   sync.Mutex
	last *storage.Engine
	r    *Reconciler
}

// NewSessions returns an empty set of sessions over base.
func NewSessions(base Config) *Sessions { return &Sessions{Base: base} }

// For returns the Reconciler of the session cfg describes (cfg.Engine identifies it), creating
// it the first time: call it when the session opens, so that an adopt repair the engine's
// recovery resumes finds its adopter. Fields of cfg that are zero are taken from Base.
func (s *Sessions) For(cfg Config) (*Reconciler, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.r != nil && s.last == cfg.Engine {
		return s.r, nil
	}
	b := s.Base
	if cfg.Jobs == nil {
		cfg.Jobs = b.Jobs
	}
	if cfg.Describe == nil {
		cfg.Describe = b.Describe
	}
	if cfg.Events == nil {
		cfg.Events = b.Events
	}
	if cfg.Settings == nil {
		cfg.Settings = b.Settings
	}
	if cfg.DeepRate == 0 {
		cfg.DeepRate = b.DeepRate
	}
	if cfg.Busy == nil {
		cfg.Busy = b.Busy
	}
	if cfg.Logf == nil {
		cfg.Logf = b.Logf
	}
	if cfg.Now == nil {
		cfg.Now = b.Now
	}
	if cfg.OnAssetAdded == nil {
		cfg.OnAssetAdded = b.OnAssetAdded
	}
	r, err := New(cfg)
	if err != nil {
		return nil, err
	}
	s.last, s.r = cfg.Engine, r
	return r, nil
}
