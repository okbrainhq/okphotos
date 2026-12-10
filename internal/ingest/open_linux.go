//go:build linux

package ingest

import (
	"errors"
	"os"
	"sort"
	"syscall"
)

// openSource opens a source file strictly read-only. O_NOATIME keeps the access time unchanged
// where the kernel allows it (the caller owns the file); otherwise it falls back to a plain
// read-only open. Nothing in this package opens a source path any other way.
func openSource(p string) (*os.File, error) {
	f, err := os.OpenFile(p, os.O_RDONLY|syscall.O_NOATIME|syscall.O_NOFOLLOW, 0)
	if errors.Is(err, syscall.EPERM) {
		f, err = os.OpenFile(p, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
	}
	return f, err
}

// readDirRO lists a source directory sorted by name, opened read-only with O_NOATIME where
// allowed, so the scan leaves the directory's access time alone too.
func readDirRO(p string) ([]os.DirEntry, error) {
	f, err := os.OpenFile(p, os.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOATIME, 0)
	if errors.Is(err, syscall.EPERM) {
		f, err = os.OpenFile(p, os.O_RDONLY|syscall.O_DIRECTORY, 0)
	}
	if err != nil {
		return nil, err
	}
	defer f.Close()
	ents, err := f.ReadDir(-1)
	sort.Slice(ents, func(i, j int) bool { return ents[i].Name() < ents[j].Name() })
	return ents, err
}
