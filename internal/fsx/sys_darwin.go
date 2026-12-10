package fsx

import (
	"syscall"
	"time"
	"unsafe"
)

const (
	sysRenameatxNP = 488 // SYS_renameatx_np
	atFDCWDDarwin  = -2
	renameExclFlag = 0x4 // RENAME_EXCL
)

// renameExcl is renameatx_np(AT_FDCWD, old, AT_FDCWD, new, RENAME_EXCL), the system call behind
// renamex_np(3).
func renameExcl(oldPath, newPath string) error {
	o, err := syscall.BytePtrFromString(oldPath)
	if err != nil {
		return err
	}
	n, err := syscall.BytePtrFromString(newPath)
	if err != nil {
		return err
	}
	fd := atFDCWDDarwin
	_, _, e := syscall.Syscall6(sysRenameatxNP, uintptr(fd), uintptr(unsafe.Pointer(o)), uintptr(fd),
		uintptr(unsafe.Pointer(n)), renameExclFlag, 0)
	if e != 0 {
		return e
	}
	return nil
}

// statfsFree is the space available to unprivileged users.
func statfsFree(path string) (int64, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return 0, err
	}
	return int64(st.Bavail) * int64(st.Bsize), nil
}

// stopSelf stops the process. Darwin has no tgkill; the short sleep keeps this thread from
// running on before the process-wide stop lands.
func stopSelf() {
	syscall.Kill(syscall.Getpid(), syscall.SIGSTOP)
	time.Sleep(100 * time.Millisecond)
}
