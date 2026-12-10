// Package fsx is the only code that opens a path under a storage root: whole-file Put and Fetch,
// temp name plus rename, marker check, watchdog, probe, and the fault-injecting wrapper for
// tests. Contract: docs/STORAGE.md sections 2, 3 and 5. Owned by WP-B2.
package fsx
