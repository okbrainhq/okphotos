package develop

import (
	"context"
	"errors"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"

	"okphotos/internal/catalog"
)

// Jobs can overlap even when the destination paths are aliases. Share the
// namespace until the last job leaves. Never hold a lock over a render/fetch.
var exportDirs = struct {
	sync.Mutex
	active map[*exportNames]int
}{active: make(map[*exportNames]int)}

type exportNames struct {
	dir os.FileInfo
	mu  sync.Mutex
	// Folded filename -> unique pre-job spelling, or "" for an ambiguous
	// spelling or a file already published by an active batch. Only the
	// former may be replaced. Failed renders never consume a name.
	used map[string]string
	next map[string]int
}

func openExportNames(ctx context.Context, dest string) (*exportNames, error) {
	info, err := os.Stat(dest)
	if err != nil {
		return nil, err
	}
	exportDirs.Lock()
	var n *exportNames
	for active := range exportDirs.active {
		if os.SameFile(active.dir, info) {
			n = active
			break
		}
	}
	if n == nil {
		n = &exportNames{dir: info, next: make(map[string]int)}
	}
	exportDirs.active[n]++
	exportDirs.Unlock()
	n.mu.Lock()
	defer n.mu.Unlock()
	if n.used == nil {
		if err = n.scan(ctx, dest); err != nil {
			n.close()
			return nil, err
		}
	}
	return n, nil
}

func (n *exportNames) close() {
	exportDirs.Lock()
	defer exportDirs.Unlock()
	exportDirs.active[n]--
	if exportDirs.active[n] == 0 {
		delete(exportDirs.active, n)
	}
}

func (n *exportNames) scan(ctx context.Context, dest string) error {
	f, err := os.Open(dest)
	if err != nil {
		return err
	}
	defer f.Close()
	used := make(map[string]string)
	for ctx.Err() == nil {
		names, err := f.Readdirnames(512)
		for _, name := range names {
			ext := filepath.Ext(name)
			if !strings.EqualFold(ext, ".jpg") && !strings.EqualFold(ext, ".tif") {
				continue
			}
			key := catalog.Fold(name)
			if _, exists := used[key]; exists {
				name = ""
			}
			used[key] = name
		}
		if err == io.EOF {
			n.used = used
			return nil
		}
		if err != nil {
			return err
		}
	}
	return ctx.Err()
}

func (n *exportNames) exists(name string) bool {
	n.mu.Lock()
	defer n.mu.Unlock()
	_, ok := n.used[catalog.Fold(name)]
	return ok
}

// publish is the commit point. Use an atomic no-replace operation even after
// checking the index: another process can create a file during encoding.
// A late collision retries just the publication, never the render.
func (n *exportNames) publish(ctx context.Context, tmp, base string, o exportOpts) (string, error) {
	n.mu.Lock()
	defer n.mu.Unlock()
	stem := strings.TrimSuffix(base, o.ext)
	first := catalog.Fold(base)
	for i := 1; ; {
		if err := ctx.Err(); err != nil {
			return "", err
		}
		name := base
		if i > 1 {
			name = stem + "-" + strconv.Itoa(i) + o.ext
		}
		key := catalog.Fold(name)
		original, exists := n.used[key]
		if exists && i == 1 && o.onConflict == "replace" && original != "" {
			if err := os.Rename(tmp, filepath.Join(o.dest, original)); err != nil {
				return "", err
			}
			n.used[key] = ""
			return original, nil
		}
		if !exists {
			err := publishExclusive(tmp, filepath.Join(o.dest, name))
			if err == nil {
				n.used[key] = ""
				return name, nil
			}
			if !errors.Is(err, fs.ErrExist) {
				return "", err
			}
			n.used[key] = ""
		}
		if o.onConflict == "skip" {
			return "", nil
		}
		i = max(i+1, n.next[first])
		n.next[first] = i
	}
}
