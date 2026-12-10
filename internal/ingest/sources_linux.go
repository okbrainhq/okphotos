//go:build linux

package ingest

import (
	"bufio"
	"os"
	"strconv"
	"strings"
	"syscall"
)

// volumeParents are the directories below which removable and external volumes are mounted.
var volumeParents = []string{"/run/media/", "/media/", "/mnt/"}

// mountedVolumes reads /proc/self/mountinfo.
func mountedVolumes() ([]volume, error) {
	f, err := os.Open("/proc/self/mountinfo")
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return parseMountinfo(bufio.NewScanner(f))
}

func parseMountinfo(sc *bufio.Scanner) ([]volume, error) {
	var out []volume
	seen := map[string]bool{}
	for sc.Scan() {
		// id parent major:minor root mountpoint options [optional fields] - fstype source superoptions
		fields := strings.Fields(sc.Text())
		if len(fields) < 10 {
			continue
		}
		sep := -1
		for i := 6; i < len(fields); i++ {
			if fields[i] == "-" {
				sep = i
				break
			}
		}
		if sep < 0 || sep+1 >= len(fields) {
			continue
		}
		mp := unescapeMount(fields[4])
		ok := false
		for _, p := range volumeParents {
			if strings.HasPrefix(mp, p) && len(mp) > len(p) {
				ok = true
			}
		}
		if !ok || seen[mp] {
			continue
		}
		seen[mp] = true
		ro := false
		for _, o := range strings.Split(fields[5], ",") {
			if o == "ro" {
				ro = true
			}
		}
		out = append(out, volume{path: mp, fsType: fields[sep+1], readOnly: ro})
	}
	return out, sc.Err()
}

// unescapeMount decodes the octal escapes (\040 for a space) of a mountinfo path.
func unescapeMount(s string) string {
	if !strings.Contains(s, `\`) {
		return s
	}
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && i+3 < len(s) {
			if v, err := strconv.ParseUint(s[i+1:i+4], 8, 8); err == nil {
				b.WriteByte(byte(v))
				i += 3
				continue
			}
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

func volumeSpace(p string) (total, free int64, err error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(p, &st); err != nil {
		return 0, 0, err
	}
	return int64(st.Blocks) * int64(st.Bsize), int64(st.Bavail) * int64(st.Bsize), nil
}
