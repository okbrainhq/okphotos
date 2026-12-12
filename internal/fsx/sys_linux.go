package fsx

import (
	"os"
	"runtime"
	"syscall"
	"unsafe"
)

const (
	atFDCWD             = -0x64
	renameFlagNoReplace = 0x1 // RENAME_NOREPLACE
)

// renameExcl is renameat2(AT_FDCWD, old, AT_FDCWD, new, RENAME_NOREPLACE).
func renameExcl(oldPath, newPath string) error {
	if sysRenameat2 == 0 {
		return syscall.ENOSYS
	}
	o, err := syscall.BytePtrFromString(oldPath)
	if err != nil {
		return err
	}
	n, err := syscall.BytePtrFromString(newPath)
	if err != nil {
		return err
	}
	fd := atFDCWD
	_, _, e := syscall.Syscall6(sysRenameat2, uintptr(fd), uintptr(unsafe.Pointer(o)), uintptr(fd),
		uintptr(unsafe.Pointer(n)), renameFlagNoReplace, 0)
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

// stopSelf stops the process at this point: SIGSTOP sent to the calling thread takes effect
// before the thread returns to Go code (a process-directed signal may let it run on a little).
func stopSelf() {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	syscall.Tgkill(syscall.Getpid(), syscall.Gettid(), syscall.SIGSTOP)
}

// syncFile flushes f to stable storage.
func syncFile(f *os.File) error {
	return f.Sync()
}
