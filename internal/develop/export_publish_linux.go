package develop

import "os"

// The caller unlinks the same-directory temporary file after publication.
func publishExclusive(tmp, dest string) error { return os.Link(tmp, dest) }
