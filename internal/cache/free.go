//go:build linux || darwin

package cache

import (
	"fmt"
	"syscall"
)

// FreeBytes returns the space available to an unprivileged user on the file system that holds
// path.
func FreeBytes(path string) (int64, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return 0, fmt.Errorf("cache: statfs %s: %w", path, err)
	}
	return int64(st.Bavail) * int64(st.Bsize), nil
}

// DefaultOriginalsCap is the default originals cap for a cache at path: the smaller of
// MaxOriginalsCap (100 GB) and a quarter of the free space now. Compute it when the library is
// created and persist it.
func DefaultOriginalsCap(path string) (int64, error) {
	free, err := FreeBytes(path)
	if err != nil {
		return 0, err
	}
	return min(MaxOriginalsCap, free/4), nil
}
