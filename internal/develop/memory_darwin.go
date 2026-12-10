package develop

import (
	"encoding/binary"
	"syscall"
)

// physicalMemory returns the machine's RAM in bytes (sysctl hw.memsize), or 0 when unknown.
func physicalMemory() int64 {
	s, err := syscall.Sysctl("hw.memsize")
	if err != nil {
		return 0
	}
	// syscall.Sysctl returns the raw value as a string and drops one trailing NUL byte.
	b := make([]byte, 8)
	copy(b, s)
	return int64(binary.LittleEndian.Uint64(b))
}
