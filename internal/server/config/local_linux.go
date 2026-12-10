package config

import (
	"fmt"
	"syscall"
)

// Filesystem magic numbers (statfs f_type) of network and user-space filesystems. davfs2,
// sshfs and rclone mounts are FUSE (or Coda for older davfs2).
var remoteFS = map[uint32]string{
	0x6969:     "nfs",
	0x517B:     "smb",
	0xFF534D42: "cifs",
	0xFE534D42: "smb2",
	0x73757245: "coda",
	0x5346414F: "afs",
	0x6B414653: "kafs",
	0x01021997: "9p",
	0x65735546: "fuse",
	0x00C36400: "ceph",
	0x564C:     "ncp",
	0x0BD00BD0: "lustre",
	0x01161970: "gfs2",
	0x7461636F: "ocfs2",
}

// CheckLocal returns an error when path is on a network or FUSE filesystem.
func CheckLocal(path string) error {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return err
	}
	if name, ok := remoteFS[uint32(st.Type)]; ok {
		return fmt.Errorf("%s is on a %s filesystem", path, name)
	}
	return nil
}
