package ingest

import (
	"fmt"
	"syscall"
)

func atimeOf(st *syscall.Stat_t) string {
	return fmt.Sprintf("%d.%09d", st.Atimespec.Sec, st.Atimespec.Nsec)
}
