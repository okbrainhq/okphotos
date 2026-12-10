package imaging

/*
#if defined(__SANITIZE_ADDRESS__)
#define OKP_GO_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define OKP_GO_ASAN 1
#endif
#endif

#ifdef OKP_GO_ASAN
#include <sanitizer/lsan_interface.h>
static int okp_go_sanitized(void) { return 1; }
static int okp_go_leak_check(void) { return __lsan_do_recoverable_leak_check(); }
#else
static int okp_go_sanitized(void) { return 0; }
static int okp_go_leak_check(void) { return 0; }
#endif
*/
import "C"

// Sanitized reports whether the bridge was compiled with AddressSanitizer (make core-asan-go).
func Sanitized() bool { return C.okp_go_sanitized() != 0 }

// LeakCheck runs LeakSanitizer now, in a sanitizer build, and reports whether it found C
// memory that nothing references (the report goes to standard error). Go exits without running
// the C exit handlers, so LeakSanitizer's own check at exit never happens: tests call this at
// the end of TestMain, once every Context, Image, Base and Pixels has been closed. Memory
// referenced only from the Go heap is invisible to LeakSanitizer and counts as leaked, so call
// it when no C object is meant to be alive. Without a sanitizer it does nothing.
func LeakCheck() (leaked bool) { return C.okp_go_leak_check() != 0 }
