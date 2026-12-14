package fsx

import (
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"time"
)

// Role is the role of a root.
type Role string

const (
	RoleWorking  Role = "working"
	RolePicked   Role = "picked"
	RoleBackup   Role = "backup"
	RolePreviews Role = "previews"
)

// Roles lists the roles in API order.
var Roles = []Role{RoleWorking, RolePicked, RoleBackup, RolePreviews}

// Valid reports whether r is one of the known roles.
func (r Role) Valid() bool {
	return r == RoleWorking || r == RolePicked || r == RoleBackup || r == RolePreviews
}

// Marker is the content of `.okphotos/root.json` (STORAGE.md 3.1).
type Marker struct {
	Format    string    `json:"format"`
	Version   int       `json:"version"`
	LibraryID string    `json:"library_id"`
	Role      Role      `json:"role"`
	CreatedAt time.Time `json:"created_at"`
}

// Marker constants.
const (
	MarkerFormat  = "okphotos-root"
	MarkerVersion = 1
	maxMarkerSize = 64 << 10
)

// NewLibraryID returns 16 random bytes as 32 lowercase hex characters.
func NewLibraryID() string {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		panic("fsx: no randomness: " + err.Error())
	}
	return hex.EncodeToString(b[:])
}

// ValidLibraryID reports whether id is 32 lowercase hex characters.
func ValidLibraryID(id string) bool { return len(id) == 32 && isLowerHex(id) }

// markerProblem says why a marker does not make the root online.
type markerProblem struct {
	foreign bool // a well-formed marker of another library or role
	missing bool // no marker file (ErrMarkerMissing)
	reason  string
	cause   error
}

func (m *markerProblem) Error() string {
	if m.cause != nil {
		return m.reason + ": " + m.cause.Error()
	}
	return m.reason
}
func (m *markerProblem) Unwrap() error { return m.cause }

// Is makes errors.Is(err, ErrMarkerMissing) true for a missing marker.
func (m *markerProblem) Is(target error) bool { return target == ErrMarkerMissing && m.missing }

// parseMarker checks raw marker bytes against the configured library and role.
func parseMarker(b []byte, libraryID string, role Role) (*Marker, *markerProblem) {
	var m Marker
	if err := json.Unmarshal(b, &m); err != nil {
		return nil, &markerProblem{reason: "marker does not parse", cause: err}
	}
	if m.Format != MarkerFormat {
		return nil, &markerProblem{reason: fmt.Sprintf("marker format %q", m.Format)}
	}
	if m.Version != MarkerVersion {
		return nil, &markerProblem{reason: fmt.Sprintf("marker version %d not supported", m.Version)}
	}
	if m.LibraryID != libraryID {
		return &m, &markerProblem{foreign: true, reason: "marker of another library"}
	}
	if m.Role != role {
		return &m, &markerProblem{foreign: true, reason: fmt.Sprintf("marker for role %q", m.Role)}
	}
	return &m, nil
}

// InitRoot writes the marker of cfg into an existing directory (STORAGE.md 3.1). It is the only
// write fsx makes without a marker check, and is called only when the owner adds the root. It
// accepts a directory that already holds the same marker (re-adding a root after a restore)
// and refuses one with another library_id or role (ErrForeignRoot). The marker is written like
// any file: temp name, fsync, close, rename without replacing.
func InitRoot(cfg Config) (*Marker, error) {
	if err := cfg.validate(); err != nil {
		return nil, err
	}
	if cfg.Path.IsOKDisk() {
		return initRemote(cfg)
	}
	root := cfg.Path.p
	fi, err := os.Stat(root)
	if err != nil {
		return nil, &RootPathError{Role: cfg.Role, Path: root, Reason: ReasonNotFound}
	}
	if !fi.IsDir() {
		return nil, &RootPathError{Role: cfg.Role, Path: root, Reason: ReasonNotDir}
	}
	markerAbs := filepath.Join(root, filepath.FromSlash(MarkerRel))
	if b, err := os.ReadFile(markerAbs); err == nil {
		m, prob := parseMarker(b, cfg.LibraryID, cfg.Role)
		if prob == nil {
			return m, nil
		}
		return m, &Error{Op: "init", Role: cfg.Role, Rel: MarkerRel, Kind: ErrForeignRoot, Err: prob}
	} else if !errors.Is(err, fs.ErrNotExist) {
		return nil, &Error{Op: "init", Role: cfg.Role, Rel: MarkerRel, Err: err}
	}
	if err := os.Mkdir(filepath.Join(root, MarkerDir), 0o755); err != nil && !errors.Is(err, fs.ErrExist) {
		return nil, &Error{Op: "init", Role: cfg.Role, Rel: MarkerDir, Err: err}
	}
	m := newMarker(cfg)
	b, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return nil, err
	}
	b = append(b, '\n')
	// A Dir that only knows how to write; its marker check is bypassed for this one call.
	d, err := Open(cfg)
	if err != nil {
		return nil, err
	}
	err = d.run("init", MarkerRel, callOpts{transfer: true, noMarker: true}, func(c *call) error {
		return d.put(c, MarkerRel, randomToken(), bytes.NewReader(b), int64(len(b)), time.Time{}, false)
	})
	if err != nil {
		return nil, err
	}
	return m, nil
}

func randomToken() string {
	var b [4]byte
	if _, err := rand.Read(b[:]); err != nil {
		panic("fsx: no randomness: " + err.Error())
	}
	return "x" + hex.EncodeToString(b[:])
}

func newMarker(cfg Config) *Marker {
	return &Marker{
		Format:    MarkerFormat,
		Version:   MarkerVersion,
		LibraryID: cfg.LibraryID,
		Role:      cfg.Role,
		CreatedAt: time.Now().UTC().Truncate(time.Second),
	}
}

// RootInspection is a read-only check of a root path and its marker without requiring a known
// library ID. Nothing is written to the root.
type RootInspection struct {
	Status        Status
	Reason        string
	Marker        *Marker
	Missing       bool
	FreeBytesHint *int64
}

// InspectRoot reads the marker of path for expectedRole without writing to the root or requiring
// a library ID. When a valid marker for expectedRole is present, Status is StatusOnline and Marker
// carries its library ID; when a marker for another role is present, Status is StatusForeign; when
// no marker file exists, Missing is true and Status is StatusOffline. Any read/parse/stall error
// is returned alongside the observed status and reason.
func InspectRoot(path RootPath, expectedRole Role) (RootInspection, error) {
	if path.IsZero() {
		return RootInspection{Status: StatusOffline, Reason: ReasonNotAbsolute}, &RootPathError{Role: expectedRole, Reason: ReasonNotAbsolute}
	}
	if !expectedRole.Valid() {
		return RootInspection{Status: StatusOffline, Reason: "unknown role"}, fmt.Errorf("fsx: unknown role %q", expectedRole)
	}
	d, err := Open(Config{Path: path, LibraryID: NewLibraryID(), Role: expectedRole})
	if err != nil {
		return RootInspection{Status: StatusOffline, Reason: err.Error()}, err
	}
	err = d.Online()
	st := d.State()
	if st.Marker != nil {
		m := *st.Marker
		if m.Role != expectedRole {
			return RootInspection{
				Status: StatusForeign,
				Reason: fmt.Sprintf("marker for role %q", m.Role),
				Marker: &m,
			}, nil
		}
		ins := RootInspection{
			Status: StatusOnline,
			Marker: &m,
		}
		if d2, err2 := Open(Config{Path: path, LibraryID: m.LibraryID, Role: expectedRole}); err2 == nil {
			if free, ferr := d2.FreeSpace(); ferr == nil {
				ins.FreeBytesHint = &free
			}
		}
		return ins, nil
	}
	if errors.Is(err, ErrMarkerMissing) {
		return RootInspection{
			Status:  StatusOffline,
			Reason:  "marker missing",
			Missing: true,
		}, nil
	}
	reason := st.Reason
	if reason == "" && err != nil {
		reason = err.Error()
	}
	status := st.Status
	if status == "" {
		status = StatusOffline
	}
	return RootInspection{Status: status, Reason: reason}, err
}
