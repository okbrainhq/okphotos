//go:build darwin

package ingest

import (
	"os"
	"path/filepath"
	"syscall"
)

// mountedVolumes lists /Volumes (macOS). The boot volume appears there as a symlink to "/" and
// is skipped. Written for macOS but not tested on it (the project's CI host is Linux).
func mountedVolumes() ([]volume, error) {
	ents, err := os.ReadDir("/Volumes")
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var out []volume
	for _, e := range ents {
		p := filepath.Join("/Volumes", e.Name())
		if e.Name() == "" || e.Name()[0] == '.' {
			continue
		}
		if e.Type()&os.ModeSymlink != 0 {
			if t, err := filepath.EvalSymlinks(p); err != nil || t == "/" {
				continue
			}
		}
		var st syscall.Statfs_t
		if err := syscall.Statfs(p, &st); err != nil {
			continue
		}
		if st.Flags&0x00004000 != 0 { // MNT_ROOTFS
			continue
		}
		var name []byte
		for _, c := range st.Fstypename {
			if c == 0 {
				break
			}
			name = append(name, byte(c))
		}
		out = append(out, volume{path: p, fsType: string(name), readOnly: st.Flags&0x00000001 != 0}) // MNT_RDONLY
	}
	return out, nil
}

func volumeSpace(p string) (total, free int64, err error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(p, &st); err != nil {
		return 0, 0, err
	}
	return int64(st.Blocks) * int64(st.Bsize), int64(st.Bavail) * int64(st.Bsize), nil
}
