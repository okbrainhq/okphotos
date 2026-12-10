package config

import (
	"fmt"
	"syscall"
)

// mntLocal is MNT_LOCAL of <sys/mount.h>: the filesystem is stored locally.
const mntLocal = 0x00001000

var remoteFS = map[string]bool{
	"nfs": true, "smbfs": true, "afpfs": true, "webdav": true, "ftp": true,
	"macfuse": true, "osxfuse": true, "fusefs": true, "cifs": true,
}

// CheckLocal returns an error when path is on a network or FUSE filesystem.
func CheckLocal(path string) error {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return err
	}
	var name []byte
	for _, c := range st.Fstypename {
		if c == 0 {
			break
		}
		name = append(name, byte(c))
	}
	if st.Flags&mntLocal == 0 || remoteFS[string(name)] {
		return fmt.Errorf("%s is on a %s filesystem that is not local", path, name)
	}
	return nil
}
