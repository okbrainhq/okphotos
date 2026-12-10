package reconcile_test

import (
	"testing"

	"okphotos/internal/reconcile"
)

// TestSessions: one Reconciler per engine; a new engine gets a new one.
func TestSessions(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	s := reconcile.NewSessions(reconcile.Config{Logf: func(string, ...any) {}})
	cfg := reconcile.Config{Catalog: e.Cat, Cache: e.Cache, Engine: e.Eng, Working: e.Working, Picked: e.Picked}
	r1, err := s.For(cfg)
	must(t, err)
	r2, err := s.For(cfg)
	must(t, err)
	if r1 != r2 {
		t.Error("the same engine got a second Reconciler")
	}
	e2 := openEnv(t, clone(t), envOpts{})
	r3, err := s.For(reconcile.Config{Catalog: e2.Cat, Cache: e2.Cache, Engine: e2.Eng, Working: e2.Working, Picked: e2.Picked})
	must(t, err)
	if r3 == r1 {
		t.Error("a new engine got the old Reconciler")
	}
	if _, err := r3.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthQuick}, nil); err != nil {
		t.Fatal(err)
	}
}
