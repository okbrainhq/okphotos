// Package fsx is the only code that touches a storage root: whole-file Put and Fetch, temp name
// plus rename, the marker check, the watchdog and the offline/stalled state, retry
// classification, the probe, verification, and the fault-injecting wrapper Faulty for tests.
// Contract: docs/STORAGE.md sections 2, 3 and 5. Owned by WP-B2.
//
// # Using a root
//
//	cfg := fsx.Config{Path: roots.Working, LibraryID: lib, Role: fsx.RoleWorking}
//	fsx.InitRoot(cfg)            // only when the owner adds the root: writes .okphotos/root.json
//	d, _ := fsx.Open(cfg)        // no I/O yet
//	d.MkdirAll("2026/2026-12 Kyoto")
//	d.PutPart(opID, "2026/2026-12 Kyoto/L1000123.DNG", f, size, captured)
//	switch fsx.Classify(err) { case fsx.ClassOffline: wait; case fsx.ClassRetryable: retry after fsx.Jitter(n); … }
//
// An okdisk:// root uses direct HTTP; marker checks run on the server for each operation.
// For local disks, every Root method validates its rel, checks the marker (cached for MarkerTTL; writes always
// read it again), runs under the watchdog, and returns an *Error that unwraps to a sentinel
// (ErrOffline, ErrExists, …) and to the system error.
//
// # The rule: only fsx touches a path under a root
//
// A storage root path is never a Go string outside this package. It is the opaque type
// RootPath, which has no method returning a usable path: it enters the program through
// UnmarshalText/UnmarshalJSON (config file, API request, flag.TextVar) and leaves through
// MarshalText/MarshalJSON (config file, API response). Its String method is for logs and is
// deliberately not a file name. So code outside fsx has no way to join a root path with a rel
// and hand it to os, io/ioutil, filepath.Walk or syscall: it calls a Root method instead.
//
// The lint test (TestLintRootPathsStayInFsx) parses every non-test Go file of the module outside
// internal/fsx and fails the build when it finds:
//
//  1. a call of fsx.ParseRootPath (string → RootPath; tests only);
//  2. an explicit call of MarshalText / AppendText on any value in a file that imports fsx
//     (the encoders call it; code must not, because the result is the path as text);
//  3. a string literal naming the on-root layout that only fsx may build: ".okphotos" (the
//     marker, trash and probe directory) or "okphotos-root" (the marker format) anywhere, and
//     ".part-" (temp names) in a file that imports fsx (tools keep their own local temp
//     names). Use TrashPath, PartName, ParsePartName and MarkerRel instead;
//  4. an import of unsafe in a file that imports fsx (the other way to read the unexported
//     path).
//
// Test files are exempt: they work on scratch directories (t.TempDir) and may build those
// paths, inspect them with os, and call ParseRootPath. Circumventing the type on purpose (for
// example a JSON round trip into a string) is outside what a linter can see and is caught in
// review.
//
// # Faulty
//
// NewFaulty(cfg, plan) is a Dir whose every step (see Steps) passes through a fault injector:
// errors, short writes and reads, delays, hangs, a vanishing or foreign marker, a write lost
// after a clean close, a refused rename, and SIGKILL/SIGSTOP before or after any step. A plan
// can come from the environment (EnvFaults: JSON, or @file) so that a separate process can be
// killed at a chosen step; OpenFromEnv picks Faulty when the variable is set.
//
// Linux and macOS. Only Linux is exercised by the tests here; the macOS no-replace rename uses
// renameatx_np(RENAME_EXCL) and falls back to the absence check when the file system refuses it.
package fsx
