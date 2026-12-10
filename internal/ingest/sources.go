package ingest

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"sort"
)

// Source is one shortcut of the source chooser (GET /api/import/sources).
type Source struct {
	Kind       string  `json:"kind"` // card, drive, home, recent
	Label      string  `json:"label"`
	Path       string  `json:"path"`
	FSType     *string `json:"fs_type"`
	ReadOnly   bool    `json:"read_only"`
	TotalBytes *int64  `json:"total_bytes"`
	FreeBytes  *int64  `json:"free_bytes"`
}

// Source kinds.
const (
	SourceCard   = "card"   // removable volume with a DCIM directory
	SourceDrive  = "drive"  // other removable or external volume
	SourceHome   = "home"   // the user's home directory
	SourceRecent = "recent" // source of one of the last 5 imports
)

// volume is a mounted file system that may be a card or an external drive.
type volume struct {
	path     string
	fsType   string
	readOnly bool
}

// Sources lists mounted cards and drives (Linux: mounts below /run/media, /media and /mnt, read
// from /proc/self/mountinfo; macOS: /Volumes, untested), the home directory and the sources of
// the last 5 imports. Storage roots and anything inside them are never listed.
func (in *Ingester) Sources(ctx context.Context) ([]Source, error) {
	var out []Source
	vols, err := mountedVolumes()
	if err != nil {
		return nil, err
	}
	sort.Slice(vols, func(i, j int) bool { return vols[i].path < vols[j].path })
	for _, v := range vols {
		if in.inRoot(v.path) {
			continue
		}
		s := Source{Kind: SourceDrive, Path: v.path, ReadOnly: v.readOnly}
		if v.fsType != "" {
			t := v.fsType
			s.FSType = &t
		}
		if st, err := os.Stat(filepath.Join(v.path, "DCIM")); err == nil && st.IsDir() {
			s.Kind = SourceCard
		}
		s.Label = filepath.Base(v.path)
		if total, free, err := volumeSpace(v.path); err == nil {
			s.TotalBytes, s.FreeBytes = &total, &free
			s.Label = fmt.Sprintf("%s (%s)", s.Label, humanGB(total))
		}
		out = append(out, s)
	}
	if home, err := os.UserHomeDir(); err == nil && !in.inRoot(home) {
		out = append(out, Source{Kind: SourceHome, Label: "Home", Path: home})
	}
	recent, err := in.RecentSources(ctx, 5)
	if err != nil {
		return nil, err
	}
	for _, p := range recent {
		if st, err := os.Stat(p); err != nil || !st.IsDir() || in.inRoot(p) {
			continue
		}
		out = append(out, Source{Kind: SourceRecent, Label: filepath.Base(p), Path: p})
	}
	return out, nil
}

// inRoot reports whether p is a configured storage root or inside one.
func (in *Ingester) inRoot(p string) bool {
	for _, r := range in.cfg.Roots {
		if !r.IsZero() && r.Contains(p) {
			return true
		}
	}
	return false
}

// humanGB formats a size in decimal gigabytes, as card makers label them.
func humanGB(n int64) string {
	switch gb := float64(n) / 1e9; {
	case gb >= 1000:
		return fmt.Sprintf("%.1f TB", gb/1000)
	case gb >= 10:
		return fmt.Sprintf("%.0f GB", gb)
	default:
		return fmt.Sprintf("%.1f GB", gb)
	}
}
