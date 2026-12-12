package fsx

import (
	"errors"
	"os"
	"path/filepath"
	"syscall"
	"testing"
)

func TestSyncFileFallback(t *testing.T) {
	pathErr := func(errno syscall.Errno) error {
		return &os.PathError{Op: "sync", Path: "/Volumes/nas/file", Err: errno}
	}

	for _, errno := range []syscall.Errno{syscall.ENOTTY, syscall.EINVAL, syscall.ENOTSUP, syscall.EOPNOTSUPP} {
		called := false
		err := syncFileWith(
			func() error { return pathErr(errno) },
			func() error { called = true; return nil },
		)
		if err != nil || !called {
			t.Errorf("errno %v: err=%v called=%v, want nil and fallback called", errno, err, called)
		}
	}

	// Fallback errors are returned, never swallowed.
	fallbackErr := pathErr(syscall.EIO)
	if err := syncFileWith(
		func() error { return pathErr(syscall.ENOTTY) },
		func() error { return fallbackErr },
	); !errors.Is(err, syscall.EIO) {
		t.Errorf("fallback error = %v, want EIO", err)
	}

	// Real I/O errors from primary sync do not trigger fallback.
	for _, errno := range []syscall.Errno{syscall.EIO, syscall.ENOSPC} {
		called := false
		err := syncFileWith(
			func() error { return pathErr(errno) },
			func() error { called = true; return nil },
		)
		if !errors.Is(err, errno) || called {
			t.Errorf("errno %v: err=%v called=%v, want %v without fallback", errno, err, called, errno)
		}
	}
}

func TestSyncFileAndFsyncFD(t *testing.T) {
	p := filepath.Join(t.TempDir(), "file.bin")
	f, err := os.OpenFile(p, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.WriteString("hello"); err != nil {
		f.Close()
		t.Fatal(err)
	}
	if err := syncFile(f); err != nil {
		f.Close()
		t.Fatalf("syncFile: %v", err)
	}
	if err := fsyncFD(f); err != nil {
		f.Close()
		t.Fatalf("fsyncFD: %v", err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	var pe *os.PathError
	if err := fsyncFD(f); !errors.As(err, &pe) || pe.Op != "sync" {
		t.Fatalf("fsyncFD on closed file = %v, want *os.PathError{Op: \"sync\"}", err)
	}
}
