package storageapi

import (
	"errors"
	"io/fs"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/server"
)

// fsListMax is the most entries GET /api/fs/list returns (docs/API.md 7).
const fsListMax = 5000

// fsListTimeout bounds one listing: a hung network mount must not hold the request forever.
const fsListTimeout = 10 * time.Second

// inRootJSON is the `in_root` object of the file browser and of a scan.
type inRootJSON struct {
	Role   string `json:"role"`
	Folder string `json:"folder"`
}

type fsEntry struct {
	Name     string     `json:"name"`
	Path     string     `json:"path"`
	Dir      bool       `json:"dir"`
	Size     *int64     `json:"size"`
	MTime    *time.Time `json:"mtime"`
	Readable bool       `json:"readable"`
}

// inRoot reports whether p is a configured storage root or inside one (role and the folder
// relative to it), from config.json. The comparison resolves symbolic links (fsx.RootPath).
func (s *Service) inRoot(p string) *inRootJSON {
	f := s.cfg.Get()
	for _, role := range fsx.Roles {
		rp := f.Roots.Get(string(role))
		if rp == "" {
			continue
		}
		r, err := rootPath(rp)
		if err != nil {
			continue
		}
		if !r.Contains(p) {
			continue
		}
		rel, _ := r.Rel(p) // "" at the root itself
		return &inRootJSON{Role: string(role), Folder: rel}
	}
	return nil
}

// GET /api/fs/list?path=&files= (docs/API.md 7): one directory of the machine, for the source
// browser and for choosing root paths. Names starting with "." are left out; symlinks are listed
// by what they point to. The source is never written.
func (s *Service) getFSList(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r, "path", "files"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	q := r.URL.Query()
	if len(q["path"]) > 1 || len(q["files"]) > 1 {
		server.WriteError(w, server.BadRequest("path", "path and files may be given once"))
		return
	}
	files := false
	switch q.Get("files") {
	case "", "0":
	case "1":
		files = true
	default:
		server.WriteError(w, server.BadRequest("files", "files must be 1 or 0"))
		return
	}
	p := q.Get("path")
	if _, given := q["path"]; !given {
		home, err := os.UserHomeDir()
		if err != nil {
			s.fail(w, r, err)
			return
		}
		p = home
	}
	if !filepath.IsAbs(p) || filepath.Clean(p) != p {
		server.WriteError(w, server.BadRequest("path", "path must be an absolute, clean path"))
		return
	}
	type result struct {
		body map[string]any
		err  error
	}
	done := make(chan result, 1)
	go func() {
		body, err := s.listDir(p, files)
		done <- result{body, err}
	}()
	select {
	case res := <-done:
		if res.err != nil {
			server.WriteError(w, fsError(res.err, "path"))
			return
		}
		server.WriteJSON(w, http.StatusOK, res.body)
	case <-time.After(fsListTimeout):
		server.WriteError(w, server.NewError(http.StatusServiceUnavailable, "unavailable",
			"listing "+p+" did not finish in time (a hung mount?)"))
	case <-r.Context().Done():
	}
}

func (s *Service) listDir(p string, files bool) (map[string]any, error) {
	st, err := os.Stat(p)
	if err != nil {
		return nil, err
	}
	if !st.IsDir() {
		return nil, errNotDir
	}
	ents, err := os.ReadDir(p)
	if err != nil {
		return nil, err
	}
	out := make([]fsEntry, 0, len(ents))
	for _, e := range ents {
		name := e.Name()
		if strings.HasPrefix(name, ".") {
			continue
		}
		full := filepath.Join(p, name)
		fi, err := os.Stat(full) // follows symlinks: listed by what they point to
		if err != nil {
			if e.Type()&fs.ModeSymlink != 0 {
				continue // dangling link
			}
			fi, err = e.Info()
			if err != nil {
				continue
			}
		}
		isDir := fi.IsDir()
		if !isDir && (!files || !fi.Mode().IsRegular()) {
			continue
		}
		ent := fsEntry{Name: name, Path: full, Dir: isDir, Readable: readable(full, isDir)}
		mt := fi.ModTime().UTC().Truncate(time.Second)
		ent.MTime = &mt
		if !isDir {
			sz := fi.Size()
			ent.Size = &sz
		}
		out = append(out, ent)
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].Dir != out[j].Dir {
			return out[i].Dir
		}
		a, b := asciiLower(out[i].Name), asciiLower(out[j].Name)
		if a != b {
			return a < b
		}
		return out[i].Name < out[j].Name
	})
	truncated := false
	if len(out) > fsListMax {
		out, truncated = out[:fsListMax], true
	}
	var parent any
	if p != "/" {
		parent = filepath.Dir(p)
	}
	var inRoot any
	if ir := s.inRoot(p); ir != nil {
		inRoot = ir
	}
	return map[string]any{"path": p, "parent": parent, "in_root": inRoot, "entries": out, "truncated": truncated}, nil
}

var errNotDir = errors.New("not a directory")

// readable reports whether the owner can read the entry (a directory also needs search).
func readable(p string, dir bool) bool {
	mode := uint32(4) // R_OK
	if dir {
		mode |= 1 // X_OK
	}
	return syscall.Access(p, mode) == nil
}

func asciiLower(s string) string {
	b := []byte(s)
	for i, c := range b {
		if c >= 'A' && c <= 'Z' {
			b[i] = c + 'a' - 'A'
		}
	}
	return string(b)
}

// fsError maps a filesystem error of a path given by the client (docs/API.md 11).
func fsError(err error, param string) *server.HTTPError {
	switch {
	case errors.Is(err, errNotDir), errors.Is(err, syscall.ENOTDIR):
		return server.NewError(http.StatusBadRequest, "fs_not_dir", "not a directory")
	case errors.Is(err, fs.ErrNotExist):
		return server.NewError(http.StatusNotFound, "fs_not_found", "no such directory")
	case errors.Is(err, fs.ErrPermission):
		return server.NewError(http.StatusForbidden, "fs_denied", "permission denied")
	}
	return server.NewError(http.StatusForbidden, "fs_denied", "cannot read: "+err.Error())
}
