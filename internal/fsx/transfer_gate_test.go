package fsx

import (
	"context"
	"runtime"
	"testing"
)

func TestOKDiskEffectiveLimit(t *testing.T) {
	var path RootPath
	if err := path.UnmarshalText([]byte("okdisk://127.0.0.1:1234/working")); err != nil {
		t.Fatal(err)
	}
	old := runtime.GOMAXPROCS(8)
	defer runtime.GOMAXPROCS(old)
	for _, tc := range []struct{ cpu, configured, want int }{{8, 0, 6}, {4, 0, 2}, {8, 2, 2}, {8, 1, 1}} {
		runtime.GOMAXPROCS(tc.cpu)
		d, err := Open(Config{Path: path, Role: RoleWorking, LibraryID: NewLibraryID(), Transfers: tc.configured})
		if err != nil {
			t.Fatal(err)
		}
		if d.TransferLimit() != tc.want {
			t.Fatalf("%+v: got %d", tc, d.TransferLimit())
		}
		ctx, cancel := context.WithCancel(context.Background())
		cancel()
		for i := 0; i < 16; i++ {
			if err := d.acquire(ctx, "hash", nil); err != context.Canceled {
				t.Fatalf("admitted cancelled verify: %v", err)
			}
		}
		for j := 0; j < tc.want; j++ {
			if err := d.acquire(context.Background(), "put", nil); err != nil {
				t.Fatal(err)
			}
		}
		for _, op := range []string{"fetch", "hash", "put"} {
			if err := d.acquire(ctx, op, nil); err != context.Canceled {
				t.Fatal(op, err)
			}
		}
		if len(d.sem) != tc.want || len(d.fetchQueue)+len(d.writeQueue) != 0 {
			t.Fatal("cancel disturbed active transfers or leaked a gate")
		}
	}
}
