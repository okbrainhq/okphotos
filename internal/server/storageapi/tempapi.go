package storageapi

import (
	"encoding/json"
	"errors"
	"net/http"

	"okphotos/internal/server"
	"okphotos/internal/server/config"
)

const tempStorageScope = "Effective runtime directory for temporary var files (backup/restore staging and validation, cache staging, RAW preview renders, scan thumbnails, and metadata staging). Durable state (catalog, config, jobs, inbox) stays in STATE and cached renditions stay in CACHE; changing this does not delete or move existing files."

type tempBody struct {
	EffectivePath   string  `json:"effective_path"`
	ConfiguredPath  *string `json:"configured_path"`
	DefaultPath     string  `json:"default_path"`
	Source          string  `json:"source"`
	OverrideEnv     string  `json:"override_env"`
	OverrideFlag    string  `json:"override_flag"`
	Overridden      bool    `json:"overridden"`
	RestartRequired bool    `json:"restart_required"`
	Writable        bool    `json:"writable"`
	FallbackReason  *string `json:"fallback_reason"`
	FreeBytes       *int64  `json:"free_bytes"`
	TotalBytes      *int64  `json:"total_bytes"`
	Scope           string  `json:"scope"`
}

func (s *Service) tempBodyNow() tempBody {
	info := s.srv.RefreshTempDir()
	b := tempBody{
		EffectivePath:   info.EffectivePath,
		ConfiguredPath:  info.ConfiguredPath,
		DefaultPath:     info.DefaultPath,
		Source:          info.Source,
		OverrideEnv:     info.OverrideEnv,
		OverrideFlag:    info.OverrideFlag,
		Overridden:      info.Overridden,
		RestartRequired: info.RestartRequired,
		Writable:        info.Writable,
		FallbackReason:  info.FallbackReason,
		Scope:           tempStorageScope,
	}
	if free, total, err := diskSpace(info.EffectivePath); err == nil {
		b.FreeBytes, b.TotalBytes = &free, &total
	}
	return b
}

// GET /api/storage/temp (docs/API.md 8.5): effective temporary var storage location, precedence
// source (cli, env, config, default), free space, and scope.
func (s *Service) getTemp(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJSON(w, http.StatusOK, s.tempBodyNow())
}

// PUT /api/storage/temp {"path": "/abs/path" | null}: validate and persist the temp var storage
// directory in STATE/config.json and apply it immediately to new runtime operations (unless
// overridden by --temp or OKPHOTOS_TEMP).
func (s *Service) putTemp(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var raw map[string]json.RawMessage
	if herr := server.DecodeJSONBody(r, &raw, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	for k := range raw {
		if k != "path" {
			server.WriteError(w, server.BadRequest(k, "unknown field "+k))
			return
		}
	}
	rawPath, ok := raw["path"]
	if !ok {
		server.WriteError(w, server.BadRequest("path", "path is required (string or null)"))
		return
	}
	var path *string
	if string(rawPath) != "null" {
		var p string
		if err := json.Unmarshal(rawPath, &p); err != nil {
			server.WriteError(w, server.BadRequest("path", "path must be a string or null"))
			return
		}
		path = &p
	}

	s.opMu.Lock()
	defer s.opMu.Unlock()
	cur := s.cfg.Get()
	if path != nil {
		if err := config.ValidateTempDirPath(path, s.state, s.srv.CacheDir(), cur.Roots); err != nil {
			server.WriteError(w, server.BadRequest("path", err.Error()))
			return
		}
		if err := config.CheckTempDir(*path); err != nil {
			server.WriteError(w, server.BadRequest("path", err.Error()))
			return
		}
	}
	if _, err := s.cfg.Update(func(f *config.File) error {
		f.TempDir = path
		return nil
	}); err != nil {
		var fe *config.FieldError
		if errors.As(err, &fe) {
			server.WriteError(w, server.BadRequest("path", fe.Message))
			return
		}
		s.fail(w, r, err)
		return
	}
	body := s.tempBodyNow()
	s.pub.Publish(eventsSettings())
	server.WriteJSON(w, http.StatusOK, body)
}
