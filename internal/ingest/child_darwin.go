//go:build darwin

package ingest

import "os/exec"

// childAttrs: macOS has no parent-death signal; the decode timeout bounds a hung child.
func childAttrs(cmd *exec.Cmd) {}
