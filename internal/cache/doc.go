// Package cache is the content-addressed SSD cache: per-kind caps, LRU eviction, pins and
// crash-safe writes. Contract: docs/STORAGE.md sections 4 and 6. Owned by WP-B3.
//
// # Layout
//
// Everything lives under one CACHE directory (Config.Dir), with the paths of STORAGE.md 4:
//
//	thumbs/ab/cd/<sha>-<rev>.jpg     Thumbs     never evicted (only removed explicitly)
//	previews/ab/cd/<sha>-<rev>.jpg   Previews   LRU
//	embedded/ab/cd/<sha>.jpg         Embedded   LRU
//	originals/ab/cd/<sha>.<ext>      Originals  LRU, capped
//	proxies/ab/cd/<sha>.okpx         Proxies    LRU
//	tmp/                             files being written; emptied by Open
//
// # Writes
//
// A Writer streams into tmp/ while hashing (SHA-256). Commit fsyncs and closes the file, checks
// the hash (an Originals entry must hash to its key; a mismatch discards the file and returns
// ErrHashMismatch), renames it into place and fsyncs the directory. A crash at any point leaves
// either no entry or the complete entry; leftovers in tmp/ are removed by the next Open.
//
// # Index, LRU and caps
//
// The Index records (kind, name, bytes, last used) per entry; it mirrors the catalog table
// cache_entries but the cache does not need the catalog: Open scans the directory and hands the
// result to Index.Replace, taking sizes from disk and last-used times from file mtimes (Get sets
// the mtime of an evictable entry to the time of use). The default Index is in memory. Disk is
// the truth; a persistent Index (WP-B1) may merge its own last-used times in Replace.
//
// Each evictable kind has a byte cap. After every commit, release and cap change the cache
// evicts least-recently-used unpinned entries of that kind until it is at or below its cap. So
// whenever the cache's lock is free: if a kind is above its cap, every entry of that kind is
// pinned.
//
// # Pins (I5)
//
// A pin protects an entry from eviction and from Remove. Pins are counted and keyed by
// (kind, name), so an entry can be pinned before it exists (for example a batch pins the
// originals it is about to fetch). Get and GetOrFetch return a pinned Handle; Pin pins without
// requiring the entry. Every Handle must be Released. Pins live in memory only and do not
// survive a restart: callers re-pin on resume (an open Develop session, a queued copy and a
// running batch each pin again when they restart).
//
// The inbox (STATE/inbox) is not part of the cache and this package never deletes anything in
// it, except the one file handed to Adopt, which moves into originals/.
//
// # Platforms
//
// Linux and macOS; standard library only. Tested on Linux. macOS-specific behaviour used:
// rename(2) atomicity, fsync on directories, statfs(2) for free space.
package cache
