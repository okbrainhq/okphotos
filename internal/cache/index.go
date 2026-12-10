package cache

import (
	"container/list"
	"sort"
	"time"
)

// Entry is one file in the cache.
type Entry struct {
	Kind     Kind
	Key      Key
	Name     string    // file name, Kind.Name(Key)
	Bytes    int64     // size on disk
	LastUsed time.Time // LRU clock; persisted as the file's mtime for evictable kinds
	Path     string    // absolute path; filled in by Cache on returned entries, ignored by Index
}

// Index records the entries of the cache and their LRU order. It mirrors the catalog table
// cache_entries(kind, key, bytes, last_used, pins); pins are not part of it (they are kept in
// memory by Cache).
//
// Cache calls every method with its own lock held, so an implementation needs no locking of its
// own but must not call back into Cache. Disk is the truth: at Open the cache scans its
// directory and calls Replace with what it found; a persistent implementation may keep its own
// LastUsed for names it already knows (the later of the two) and must drop names not in the
// scan. The methods have no error results: an Index is a mirror and a failure to persist it
// costs LRU accuracy only, never data.
type Index interface {
	// Replace discards the contents and loads entries (in any order).
	Replace(entries []Entry)
	// Add inserts or replaces an entry and makes it the most recently used of its kind.
	Add(e Entry)
	// Remove drops an entry; unknown names are ignored.
	Remove(kind Kind, name string)
	// Touch sets LastUsed and makes the entry the most recently used of its kind.
	Touch(kind Kind, name string, at time.Time)
	// Lookup returns the entry with that name.
	Lookup(kind Kind, name string) (Entry, bool)
	// Totals returns the bytes and number of entries of a kind.
	Totals(kind Kind) (bytes int64, entries int)
	// Oldest calls fn for the entries of a kind, least recently used first, until fn returns
	// false. fn must not modify the index.
	Oldest(kind Kind, fn func(Entry) bool)
}

// NewMemIndex returns the in-memory Index used when Config.Index is nil.
func NewMemIndex() Index {
	m := &memIndex{}
	m.reset()
	return m
}

type memIndex struct {
	kinds [numKinds]memKind
}

type memKind struct {
	lru   *list.List // of *Entry, front = least recently used
	names map[string]*list.Element
	bytes int64
}

func (m *memIndex) reset() {
	for i := range m.kinds {
		m.kinds[i] = memKind{lru: list.New(), names: map[string]*list.Element{}}
	}
}

func (m *memIndex) Replace(entries []Entry) {
	m.reset()
	sorted := append([]Entry(nil), entries...)
	sort.SliceStable(sorted, func(i, j int) bool { return sorted[i].LastUsed.Before(sorted[j].LastUsed) })
	for _, e := range sorted {
		m.Add(e)
	}
}

func (m *memIndex) Add(e Entry) {
	if !e.Kind.valid() {
		return
	}
	e.Path = ""
	k := &m.kinds[e.Kind]
	if el, ok := k.names[e.Name]; ok {
		k.bytes -= el.Value.(*Entry).Bytes
		k.lru.Remove(el)
	}
	k.names[e.Name] = k.lru.PushBack(&e)
	k.bytes += e.Bytes
}

func (m *memIndex) Remove(kind Kind, name string) {
	if !kind.valid() {
		return
	}
	k := &m.kinds[kind]
	if el, ok := k.names[name]; ok {
		k.bytes -= el.Value.(*Entry).Bytes
		k.lru.Remove(el)
		delete(k.names, name)
	}
}

func (m *memIndex) Touch(kind Kind, name string, at time.Time) {
	if !kind.valid() {
		return
	}
	k := &m.kinds[kind]
	if el, ok := k.names[name]; ok {
		el.Value.(*Entry).LastUsed = at
		k.lru.MoveToBack(el)
	}
}

func (m *memIndex) Lookup(kind Kind, name string) (Entry, bool) {
	if !kind.valid() {
		return Entry{}, false
	}
	if el, ok := m.kinds[kind].names[name]; ok {
		return *el.Value.(*Entry), true
	}
	return Entry{}, false
}

func (m *memIndex) Totals(kind Kind) (int64, int) {
	if !kind.valid() {
		return 0, 0
	}
	return m.kinds[kind].bytes, len(m.kinds[kind].names)
}

func (m *memIndex) Oldest(kind Kind, fn func(Entry) bool) {
	if !kind.valid() {
		return
	}
	for el := m.kinds[kind].lru.Front(); el != nil; el = el.Next() {
		if !fn(*el.Value.(*Entry)) {
			return
		}
	}
}
