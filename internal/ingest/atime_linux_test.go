package ingest

import (
	"fmt"
	"syscall"
)

func atimeOf(st *syscall.Stat_t) string { return fmt.Sprintf("%d.%09d", st.Atim.Sec, st.Atim.Nsec) }
