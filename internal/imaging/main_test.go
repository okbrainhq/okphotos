package imaging

import (
	"fmt"
	"os"
	"testing"
)

// TestMain runs LeakSanitizer after the tests in a sanitizer build (make core-asan-go): every
// test closes what it opens, so any C allocation still around is a leak of the bridge.
func TestMain(m *testing.M) {
	code := m.Run()
	if Sanitized() {
		if LeakCheck() {
			fmt.Fprintln(os.Stderr, "imaging: LeakSanitizer found leaked C memory")
			code = 1
		} else {
			fmt.Println("imaging: LeakSanitizer found no leaks")
		}
	}
	os.Exit(code)
}
