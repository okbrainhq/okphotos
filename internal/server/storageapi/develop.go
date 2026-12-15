package storageapi

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"os"

	"okphotos/internal/catalog"
	"okphotos/internal/develop"
	"okphotos/internal/fsx"
	"okphotos/internal/storage"
)

// FetchOriginal is develop.CacheSource.Fetch: it reads an original that is not in the SSD
// cache from its tier root into w (the cache's temp file), in one sequential pass through fsx,
// and checks size and SHA-256. A root that is not online is *develop.RootOfflineError (503
// root_offline): nothing is attempted on it.
func (s *Service) FetchOriginal(ctx context.Context, a *catalog.Asset, w io.Writer) error {
	role := fsx.Role(a.FileTier())
	storedPath := a.FileStoredPath()
	if role != fsx.RoleWorking && role != fsx.RolePicked || storedPath == "" {
		return &develop.RootOfflineError{Root: "working"}
	}
	sess := s.current()
	if sess == nil || sess.vols[role] == nil {
		return &develop.RootOfflineError{Root: string(role)}
	}
	v := sess.vols[role]
	if ctx != nil {
		if err := ctx.Err(); err != nil {
			return err
		}
	}
	if err := v.Online(); err != nil {
		return &develop.RootOfflineError{Root: string(role)}
	}
	if ctx != nil {
		if err := ctx.Err(); err != nil {
			return err
		}
	}
	sum, n, err := fsx.FetchContext(ctx, v, storedPath, w)
	if err != nil {
		if ctx != nil && ctx.Err() != nil {
			return ctx.Err()
		}
		if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
			return err
		}
		if fsx.Classify(err) == fsx.ClassOffline {
			return &develop.RootOfflineError{Root: string(role)}
		}
		return err
	}
	wantSHA := a.FileSHA256()
	if n != a.Size || !bytes.Equal(sum[:], wantSHA[:]) {
		return fmt.Errorf("storageapi: the %s copy of asset %d does not match its size or SHA-256 (verify the library)", role, a.ID)
	}
	return nil
}

// OriginalOnline is develop.CacheSource.Online: whether the root FetchOriginal would read the
// asset's original from is online (WP-E3: capabilities.full_res of a session opened from a
// proxy). It reads nothing but the root's marker, which fsx caches.
func (s *Service) OriginalOnline(a *catalog.Asset) bool {
	role := fsx.Role(a.FileTier())
	if role != fsx.RoleWorking && role != fsx.RolePicked || a.FileStoredPath() == "" {
		return false
	}
	sess := s.current()
	if sess == nil || sess.vols[role] == nil {
		return false
	}
	return sess.vols[role].Online() == nil
}

// InboxOriginal is develop.CacheSource.Inbox: the inbox copy of an asset that is not stored on
// a root yet (STATE/inbox/<import_id>/<sha>.<ext>), or "".
func (s *Service) InboxOriginal(a *catalog.Asset) string {
	importID := a.FileImportID()
	if importID == "" {
		return ""
	}
	p := storage.InboxFile(s.state, importID, a.FileSHA(), a.FileName())
	if st, err := os.Stat(p); err != nil || !st.Mode().IsRegular() || st.Size() != a.Size {
		return ""
	}
	return p
}
