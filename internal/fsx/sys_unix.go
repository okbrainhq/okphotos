//go:build linux || darwin

package fsx

import (
	"errors"
	"os"
	"syscall"
)

// renameNoReplace renames old to new without ever replacing new. Where the file system refuses
// the no-replace flag, it falls back to a plain rename: the absence check made just before by
// the caller is then the guard (STORAGE.md 5.2 step 6).
func renameNoReplace(oldPath, newPath string) error {
	err := renameExcl(oldPath, newPath)
	if err == nil {
		return nil
	}
	if errors.Is(err, syscall.ENOSYS) || errors.Is(err, syscall.EINVAL) ||
		errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EOPNOTSUPP) {
		return os.Rename(oldPath, newPath)
	}
	return &os.LinkError{Op: "rename", Old: oldPath, New: newPath, Err: err}
}

// syncDir fsyncs a directory so a rename in it is durable. Best effort: some mounts refuse.
func syncDir(dir string) error {
	f, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer f.Close()
	return syncFile(f)
}

// writable reports whether the process may write into dir.
func writable(dir string) bool {
	return syscall.Access(dir, 2 /* W_OK */) == nil
}
