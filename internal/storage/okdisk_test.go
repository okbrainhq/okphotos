package storage

import (
	"context"
	"crypto/sha256"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"testing"

	"okphotos/internal/fsx"
)

func TestOKDiskVerifyCopy(t *testing.T) {
	sum := sha256.Sum256([]byte("abc"))
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/_okdisk/v1/hash" || r.URL.Query().Get("role") != "picked" {
			t.Errorf("unexpected verification request %v", r.URL)
		}
		w.Header().Set("X-OKDisk-API", "1")
		fmt.Fprintf(w, `{"size":3,"sha256":"%x"}`, sum)
	}))
	defer srv.Close()
	var p fsx.RootPath
	if err := p.UnmarshalText([]byte("okdisk://" + srv.Listener.Addr().String() + "/Photos")); err != nil {
		t.Fatal(err)
	}
	d, err := fsx.Open(fsx.Config{Path: p, Role: fsx.RolePicked, LibraryID: fsx.NewLibraryID()})
	if err != nil {
		t.Fatal(err)
	}
	a := &asset{SHA: sum, Size: 3}
	if err := verifyCopy(context.Background(), d, "a.raw", fsx.VerifyHash, a); err != nil {
		t.Fatal(err)
	}
	a.Size++
	if err := verifyCopy(context.Background(), d, "a.raw", fsx.VerifyHash, a); !errors.Is(err, fsx.ErrMismatch) {
		t.Fatalf("wrong size: %v", err)
	}
}
