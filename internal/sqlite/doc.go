// Package sqlite is the thin cgo binding to the system SQLite library, the only non-libc
// runtime dependency of the daemon (PLAN.md 2.1, 4). Owned by WP-B1.
//
// It carries its own "#cgo LDFLAGS: -lsqlite3", so the Makefile needs no change when it lands.
package sqlite
