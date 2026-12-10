//go:build linux

package ingest

import (
	"os/exec"
	"syscall"
)

// childAttrs makes the decoder child die with the daemon: a hung okphotoctl would otherwise
// outlive a killed daemon. (Pdeathsig follows the OS thread that started the child; Go keeps
// that thread alive in practice, and the timeout covers the rest.)
func childAttrs(cmd *exec.Cmd) {
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
}
