package ingest

import (
	"fmt"
	"syscall"
)

// No O_NOATIME on macOS. Even the snapshot's own ReadDir can change atime;
// ctime catches writes and metadata changes without penalizing reads.
func sourceTimes(st *syscall.Stat_t, _ bool) string {
	return fmt.Sprintf(" ctime=%d.%09d", st.Ctimespec.Sec, st.Ctimespec.Nsec)
}
