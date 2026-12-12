package ingest

import (
	"fmt"
	"syscall"
)

func sourceTimes(st *syscall.Stat_t, checkAtime bool) string {
	if !checkAtime {
		return ""
	}
	return fmt.Sprintf(" atime=%d.%09d", st.Atim.Sec, st.Atim.Nsec)
}
