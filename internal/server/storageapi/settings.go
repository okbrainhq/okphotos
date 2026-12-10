package storageapi

import (
	"encoding/json"
	"errors"
	"net/http"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
)

func eventsSettings() events.Event { return events.Settings() }

// GET /api/settings (docs/API.md 10)
func (s *Service) getSettings(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJSON(w, http.StatusOK, s.cfg.Get().Settings)
}

// PUT /api/settings: any subset of the settings object, merged recursively. config.json is
// written first, then the catalog copy; then what depends on a setting follows it: the cache
// caps, the backup schedule, the inbox high-water mark of imports started from now on, and the
// roots (transfers, watchdog) by reopening the session. A `settings` event follows.
func (s *Service) putSettings(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var patch map[string]json.RawMessage
	if herr := server.DecodeJSONBody(r, &patch, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	raw, err := json.Marshal(patch)
	if err != nil {
		s.fail(w, r, err)
		return
	}
	s.opMu.Lock()
	defer s.opMu.Unlock()
	before := s.cfg.Get().Settings
	merged, err := before.Merge(raw)
	if err != nil {
		var fe *config.FieldError
		if errors.As(err, &fe) {
			param := fe.Param
			if param == "" {
				param = "settings"
			}
			server.WriteError(w, server.BadRequest(param, fe.Message))
			return
		}
		s.fail(w, r, err)
		return
	}
	f, err := s.cfg.Update(func(f *config.File) error {
		f.Settings = merged
		return nil
	})
	if err != nil {
		var fe *config.FieldError
		if errors.As(err, &fe) {
			server.WriteError(w, server.BadRequest(fe.Param, fe.Message))
			return
		}
		s.fail(w, r, err)
		return
	}
	if err := s.lib.Use(func(c *catalog.Catalog) error { return s.syncCatalogConfig(r.Context(), c) }); err != nil &&
		!errors.Is(err, server.ErrNoLibrary) {
		s.logf("copying the settings into the catalog: %v", err)
	}
	after := f.Settings
	if err := s.applyCaps(after); err != nil {
		s.logf("cache caps: %v", err)
	}
	if err := s.bk.Reload(); err != nil {
		s.logf("backup schedule: %v", err)
	}
	if after.TransfersPerRoot != before.TransfersPerRoot || after.WatchdogSeconds != before.WatchdogSeconds {
		if err := s.reopen(); err != nil {
			s.logf("reopening the roots with the new settings: %v", err)
		}
	} else if after.Cache.InboxMinFreeBytes != before.Cache.InboxMinFreeBytes {
		s.mu.Lock()
		if ss := s.sess; ss != nil {
			if ing, err := s.newIngester(ss); err == nil {
				ss.ing = ing
			}
		}
		s.mu.Unlock()
	}
	if eng := s.Engine(); eng != nil {
		eng.NotifyChanged() // apply policy and auto_demote change the plan's groups
	}
	s.api.PlanChanged()
	s.pub.Publish(events.Settings())
	s.publishCache()
	server.WriteJSON(w, http.StatusOK, after)
}
