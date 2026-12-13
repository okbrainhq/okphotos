package ingest

import (
	"errors"
	"path/filepath"
	"time"

	"okphotos/internal/server/events"
)

// NewDescriber returns an Ingester that only describes files (Describe): the catalog rebuild
// runs when there is no catalog to give New, and Describe never uses one. Cache and StateDir
// are required (Describe's temporary files go under StateDir); Ctl, DecodeTimeout, Encoder and
// Render are used as New uses them. Scan, Prepare and Run must not be called on it.
func NewDescriber(cfg Config) (*Ingester, error) {
	if cfg.Cache == nil || cfg.StateDir == "" {
		return nil, errors.New("ingest: a describer needs Cache and StateDir")
	}
	cfg.StateDir = filepath.Clean(cfg.StateDir)
	if cfg.DecodeTimeout <= 0 {
		cfg.DecodeTimeout = 60 * time.Second
	}
	if cfg.Events == nil {
		cfg.Events = events.Discard
	}
	if cfg.Encoder == nil {
		cfg.Encoder = EncodeC
	}
	return &Ingester{cfg: cfg, renderSlots: make(chan struct{}, 2), ctl: ctl{path: cfg.Ctl, timeout: cfg.DecodeTimeout}}, nil
}
