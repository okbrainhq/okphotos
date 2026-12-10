//go:build darwin

package ingest

import (
	"os"
	"syscall"
)

// openSource opens a source file strictly read-only (macOS has no O_NOATIME; reads may update
// the access time on file systems mounted without noatime, as any reader does).
func openSource(p string) (*os.File, error) {
	return os.OpenFile(p, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
}

// readDirRO lists a source directory sorted by name (read-only; see openSource).
func readDirRO(p string) ([]os.DirEntry, error) { return os.ReadDir(p) }
