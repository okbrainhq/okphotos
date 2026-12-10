//go:build linux && !amd64 && !arm64

package fsx

// No renameat2 number wired up for this architecture: the absence check before the rename is
// the guard.
const sysRenameat2 = 0
