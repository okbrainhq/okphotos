package fsx

import (
	"errors"
	"os"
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

// syncFile flushes f to stable storage. On macOS, (*os.File).Sync calls fcntl(F_FULLFSYNC) and
// only falls back to fsync(2) on ENOTSUP; mounts such as webdavfs refuse F_FULLFSYNC with
// ENOTTY (or EINVAL/EOPNOTSUPP), so fall back to plain fsync(2) in those cases.
func syncFile(f *os.File) error {
	return syncFileWith(f.Sync, func() error {
		return fsyncFD(f)
	})
}

func syncFileWith(primary, fallback func() error) error {
	err := primary()
	if err == nil {
		return nil
	}
	if !errors.Is(err, syscall.ENOTTY) && !errors.Is(err, syscall.EINVAL) &&
		!errors.Is(err, syscall.ENOTSUP) && !errors.Is(err, syscall.EOPNOTSUPP) {
		return err
	}
	return fallback()
}

func fsyncFD(f *os.File) error {
	raw, err := f.SyscallConn()
	if err != nil {
		return &os.PathError{Op: "sync", Path: f.Name(), Err: err}
	}
	var serr error
	if err := raw.Control(func(fd uintptr) {
		for {
			serr = syscall.Fsync(int(fd))
			if serr != syscall.EINTR {
				return
			}
		}
	}); err != nil {
		return &os.PathError{Op: "sync", Path: f.Name(), Err: err}
	}
	if serr != nil {
		return &os.PathError{Op: "sync", Path: f.Name(), Err: serr}
	}
	return nil
}
