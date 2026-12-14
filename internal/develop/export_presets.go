package develop

import (
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"path"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"unicode/utf8"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
	"okphotos/internal/sqlite"
)

const (
	settingExportPresets = "export.presets"

	maxExportPresetName = 100
	maxNamingTemplate   = 200
	maxCustomText       = 100
	minSeqStart         = 1
	maxSeqStart         = 999999
	minSeqPad           = 1
	maxSeqPad           = 6
	maxFilenameBytes    = 255
)

// exportNamingJSON is the persisted and API representation of Lightroom-like export naming.
type exportNamingJSON struct {
	Template   string `json:"template"`
	CustomText string `json:"custom_text"`
	SeqStart   int    `json:"seq_start"`
	SeqPad     int    `json:"seq_pad"`
}

// exportNamingReq is the JSON request body shape for naming options.
type exportNamingReq struct {
	Template   *string `json:"template"`
	CustomText *string `json:"custom_text"`
	SeqStart   *int    `json:"seq_start"`
	SeqPad     *int    `json:"seq_pad"`
}

type namingTokenKind int

const (
	namingLiteral namingTokenKind = iota
	namingOriginal
	namingCustom
	namingDate
	namingDateCompact
	namingSeq
)

type namingPart struct {
	kind namingTokenKind
	text string
	pad  int // 0 = use exportNaming.seqPad
}

// exportNaming is a validated, compiled filename template for one export job.
type exportNaming struct {
	cfg   exportNamingJSON
	parts []namingPart
}

type exportNameError struct {
	msg string
}

func (e *exportNameError) Error() string { return e.msg }

func defaultExportNaming() exportNamingJSON {
	return exportNamingJSON{
		Template: "{original}",
		SeqStart: 1,
		SeqPad:   3,
	}
}

func hasControlOrNUL(s string) bool {
	for _, r := range s {
		if r < 0x20 || r == 0x7f {
			return true
		}
	}
	return false
}

func hasPathSep(s string) bool {
	return strings.ContainsAny(s, "/\\")
}

// parseExportNaming validates and compiles a naming configuration. When req is nil, returns nil
// (use the existing default: original stem + output extension).
func parseExportNaming(req *exportNamingReq, ext string) (*exportNaming, *server.HTTPError) {
	if req == nil {
		return nil, nil
	}
	cfg := defaultExportNaming()
	if req.Template != nil {
		cfg.Template = *req.Template
	}
	if cfg.Template == "" {
		cfg.Template = "{original}"
	}
	if req.CustomText != nil {
		cfg.CustomText = *req.CustomText
	}
	if req.SeqStart != nil {
		cfg.SeqStart = *req.SeqStart
	}
	if req.SeqPad != nil {
		cfg.SeqPad = *req.SeqPad
	}
	return compileExportNaming(cfg, ext)
}

func compileExportNaming(cfg exportNamingJSON, ext string) (*exportNaming, *server.HTTPError) {
	if cfg.Template == "" {
		cfg.Template = "{original}"
	}
	if !utf8.ValidString(cfg.Template) || utf8.RuneCountInString(cfg.Template) > maxNamingTemplate {
		return nil, server.BadRequest("naming", fmt.Sprintf("naming template must be valid UTF-8 and at most %d characters", maxNamingTemplate))
	}
	if hasControlOrNUL(cfg.Template) {
		return nil, server.BadRequest("naming", "naming template must not contain control characters")
	}
	if hasPathSep(cfg.Template) {
		return nil, server.BadRequest("naming", "naming template must not contain path separators (/ or \\)")
	}
	if !utf8.ValidString(cfg.CustomText) || utf8.RuneCountInString(cfg.CustomText) > maxCustomText {
		return nil, server.BadRequest("custom_text", fmt.Sprintf("custom_text must be valid UTF-8 and at most %d characters", maxCustomText))
	}
	if hasControlOrNUL(cfg.CustomText) {
		return nil, server.BadRequest("custom_text", "custom_text must not contain control characters")
	}
	if hasPathSep(cfg.CustomText) {
		return nil, server.BadRequest("custom_text", "custom_text must not contain path separators (/ or \\)")
	}
	if cfg.SeqStart < minSeqStart || cfg.SeqStart > maxSeqStart {
		return nil, server.BadRequest("seq_start", fmt.Sprintf("seq_start must be from %d to %d", minSeqStart, maxSeqStart))
	}
	if cfg.SeqPad < minSeqPad || cfg.SeqPad > maxSeqPad {
		return nil, server.BadRequest("seq_pad", fmt.Sprintf("seq_pad must be from %d to %d", minSeqPad, maxSeqPad))
	}

	parts, herr := parseNamingParts(cfg.Template)
	if herr != nil {
		return nil, herr
	}
	n := &exportNaming{cfg: cfg, parts: parts}

	// Validate rendered output with a realistic sample so empty names, ".", ".." or hidden names fail upfront.
	if ext == "" {
		ext = ".jpg"
	}
	sample := catalog.Asset{Name: "L1000001.DNG", CapturedAt: "2026-10-14T12:00:00"}
	rendered, err := n.render(sample, cfg.SeqStart, ext, "")
	if err != nil {
		param := "naming"
		if strings.TrimSpace(cfg.CustomText) == "" && usesOnlyCustom(parts) {
			param = "custom_text"
		}
		return nil, server.BadRequest(param, err.Error())
	}
	if err := validateExportFilename(rendered, ""); err != nil {
		return nil, server.BadRequest("naming", err.Error())
	}
	return n, nil
}

func usesOnlyCustom(parts []namingPart) bool {
	hasCustom := false
	for _, p := range parts {
		switch p.kind {
		case namingCustom:
			hasCustom = true
		case namingLiteral:
			if strings.TrimSpace(p.text) != "" {
				return false
			}
		default:
			return false
		}
	}
	return hasCustom
}

func parseNamingParts(tmpl string) ([]namingPart, *server.HTTPError) {
	var parts []namingPart
	for i := 0; i < len(tmpl); {
		open := strings.IndexByte(tmpl[i:], '{')
		closeIdx := strings.IndexByte(tmpl[i:], '}')
		if closeIdx >= 0 && (open < 0 || closeIdx < open) {
			return nil, server.BadRequest("naming", "unexpected '}' in naming template")
		}
		if open < 0 {
			parts = append(parts, namingPart{kind: namingLiteral, text: tmpl[i:]})
			break
		}
		if open > 0 {
			parts = append(parts, namingPart{kind: namingLiteral, text: tmpl[i : i+open]})
		}
		tokStart := i + open + 1
		tokEnd := strings.IndexByte(tmpl[tokStart:], '}')
		if tokEnd < 0 {
			return nil, server.BadRequest("naming", "unclosed '{' in naming template")
		}
		tok := tmpl[tokStart : tokStart+tokEnd]
		if strings.ContainsRune(tok, '{') {
			return nil, server.BadRequest("naming", "nested '{' in naming template")
		}
		part, herr := parseNamingToken(tok)
		if herr != nil {
			return nil, herr
		}
		parts = append(parts, part)
		i = tokStart + tokEnd + 1
	}
	return parts, nil
}

func parseNamingToken(tok string) (namingPart, *server.HTTPError) {
	switch tok {
	case "original":
		return namingPart{kind: namingOriginal}, nil
	case "custom":
		return namingPart{kind: namingCustom}, nil
	case "date":
		return namingPart{kind: namingDate}, nil
	case "date:YYYYMMDD":
		return namingPart{kind: namingDateCompact}, nil
	case "seq":
		return namingPart{kind: namingSeq, pad: 0}, nil
	}
	if strings.HasPrefix(tok, "seq:") {
		wStr := tok[4:]
		w, err := strconv.Atoi(wStr)
		if err == nil && w >= minSeqPad && w <= maxSeqPad && strconv.Itoa(w) == wStr {
			return namingPart{kind: namingSeq, pad: w}, nil
		}
		return namingPart{}, server.BadRequest("naming", fmt.Sprintf("invalid sequence token {%s}: padding must be %d to %d", tok, minSeqPad, maxSeqPad))
	}
	return namingPart{}, server.BadRequest("naming", fmt.Sprintf("unknown naming token {%s}; allowed: {original}, {custom}, {date}, {date:YYYYMMDD}, {seq}", tok))
}

func assetDateParts(a catalog.Asset) (dash, compact string) {
	for _, raw := range []string{a.CapturedAt, a.ImportedAt} {
		if len(raw) >= 10 && raw[4] == '-' && raw[7] == '-' &&
			isDigits(raw[0:4]) && isDigits(raw[5:7]) && isDigits(raw[8:10]) {
			d := raw[:10]
			return d, d[0:4] + d[5:7] + d[8:10]
		}
	}
	return "undated", "undated"
}

func isDigits(s string) bool {
	if s == "" {
		return false
	}
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}

func (n *exportNaming) render(a catalog.Asset, seq int, ext, dest string) (string, error) {
	origStem := strings.TrimSuffix(a.Name, path.Ext(a.Name))
	dateDash, dateCompact := assetDateParts(a)

	var b strings.Builder
	for _, p := range n.parts {
		switch p.kind {
		case namingLiteral:
			b.WriteString(p.text)
		case namingOriginal:
			b.WriteString(origStem)
		case namingCustom:
			b.WriteString(n.cfg.CustomText)
		case namingDate:
			b.WriteString(dateDash)
		case namingDateCompact:
			b.WriteString(dateCompact)
		case namingSeq:
			pad := p.pad
			if pad == 0 {
				pad = n.cfg.SeqPad
			}
			fmt.Fprintf(&b, "%0*d", pad, seq)
		}
	}
	stem := strings.TrimSpace(b.String())
	if stem == "" {
		return "", &exportNameError{msg: "naming template rendered an empty filename"}
	}
	if stem == "." || stem == ".." || strings.HasPrefix(stem, ".") {
		return "", &exportNameError{msg: "exported filename must not be '.', '..' or start with '.'"}
	}
	if hasPathSep(stem) {
		return "", &exportNameError{msg: "exported filename must not contain path separators"}
	}
	if hasControlOrNUL(stem) {
		return "", &exportNameError{msg: "exported filename must not contain control characters"}
	}
	name := stem + ext
	if err := validateExportFilename(name, dest); err != nil {
		return "", err
	}
	return name, nil
}

// validateExportFilename enforces that name is a safe single filename inside dest with no path traversal.
func validateExportFilename(name, dest string) error {
	if name == "" || !utf8.ValidString(name) {
		return &exportNameError{msg: "exported filename must be non-empty valid UTF-8"}
	}
	if len(name) > maxFilenameBytes {
		return &exportNameError{msg: fmt.Sprintf("exported filename exceeds %d bytes", maxFilenameBytes)}
	}
	if name == "." || name == ".." || strings.HasPrefix(name, ".") {
		return &exportNameError{msg: "exported filename must not be '.', '..' or start with '.'"}
	}
	if hasPathSep(name) || hasControlOrNUL(name) {
		return &exportNameError{msg: "exported filename contains disallowed characters"}
	}
	if filepath.Base(name) != name || filepath.Clean(name) != name {
		return &exportNameError{msg: "exported filename is not a clean single filename"}
	}
	if dest != "" {
		cleanDest := filepath.Clean(dest)
		joined := filepath.Join(cleanDest, name)
		if filepath.Dir(joined) != cleanDest || !within(joined, cleanDest) {
			return &exportNameError{msg: "exported filename escapes the destination folder"}
		}
	}
	return nil
}

// ---- Export presets CRUD -----------------------------------------------------------------------

// exportPresetJSON is a saved, reusable export preset (never stores photo IDs or filter scopes).
type exportPresetJSON struct {
	ID          int64            `json:"id"`
	Name        string           `json:"name"`
	AskDest     bool             `json:"ask_dest"`
	Dest        string           `json:"dest"`
	Format      string           `json:"format"`
	GPU         bool             `json:"gpu"`
	Reencode    bool             `json:"reencode"`
	Quality     int              `json:"quality"`
	Subsampling string           `json:"subsampling"`
	LongEdge    int              `json:"long_edge"`
	Colorspace  string           `json:"colorspace"`
	Sharpen     string           `json:"sharpen"`
	Metadata    string           `json:"metadata"`
	OnConflict  string           `json:"on_conflict"`
	Naming      exportNamingJSON `json:"naming"`
	CreatedAt   string           `json:"created_at"`
	UpdatedAt   string           `json:"updated_at"`
}

type exportPresetStore struct {
	NextID  int64              `json:"next_id"`
	Presets []exportPresetJSON `json:"presets"`
}

func loadExportPresetStore(conn *sqlite.Conn) (exportPresetStore, error) {
	st := exportPresetStore{NextID: 1, Presets: []exportPresetJSON{}}
	raw, err := conn.QueryText("SELECT value FROM settings WHERE key = ?", settingExportPresets)
	if errors.Is(err, sqlite.ErrNoRows) || raw == "" {
		return st, nil
	}
	if err != nil {
		return st, err
	}
	if err := json.Unmarshal([]byte(raw), &st); err != nil {
		return st, err
	}
	if st.Presets == nil {
		st.Presets = []exportPresetJSON{}
	}
	if st.NextID < 1 {
		st.NextID = 1
	}
	for _, p := range st.Presets {
		if p.ID >= st.NextID {
			st.NextID = p.ID + 1
		}
	}
	return st, nil
}

func saveExportPresetStore(tx *catalog.Tx, st exportPresetStore) error {
	if st.Presets == nil {
		st.Presets = []exportPresetJSON{}
	}
	b, err := json.Marshal(st)
	if err != nil {
		return err
	}
	return tx.SetSettings(map[string]string{settingExportPresets: string(b)})
}

func sortedExportPresets(list []exportPresetJSON) []exportPresetJSON {
	out := make([]exportPresetJSON, len(list))
	copy(out, list)
	sort.Slice(out, func(i, j int) bool {
		fi, fj := catalog.Fold(out[i].Name), catalog.Fold(out[j].Name)
		if fi != fj {
			return fi < fj
		}
		return out[i].ID < out[j].ID
	})
	return out
}

// GET /api/export/presets
func (m *Module) handleListExportPresets(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var out []exportPresetJSON
	err := m.catalogView(r.Context(), func(conn *sqlite.Conn) error {
		st, err := loadExportPresetStore(conn)
		if err != nil {
			return err
		}
		out = sortedExportPresets(st.Presets)
		return nil
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"presets": out})
}

// POST /api/export/presets {"id"?, "name", ...}: create, or replace when id is given.
func (m *Module) handleSaveExportPreset(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		ID          *int64           `json:"id"`
		Name        *string          `json:"name"`
		AskDest     *bool            `json:"ask_dest"`
		Dest        *string          `json:"dest"`
		Format      *string          `json:"format"`
		GPU         *bool            `json:"gpu"`
		Reencode    *bool            `json:"reencode"`
		Quality     *int             `json:"quality"`
		Subsampling *string          `json:"subsampling"`
		LongEdge    *int             `json:"long_edge"`
		Colorspace  *string          `json:"colorspace"`
		Sharpen     *string          `json:"sharpen"`
		Metadata    *string          `json:"metadata"`
		OnConflict  *string          `json:"on_conflict"`
		Naming      *exportNamingReq `json:"naming"`
	}
	if herr := decode(r, &req); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Name == nil {
		server.WriteError(w, server.BadRequest("name", "name must be 1 to 100 characters"))
		return
	}
	name := strings.TrimSpace(*req.Name)
	if name == "" || utf8.RuneCountInString(name) > maxExportPresetName || !utf8.ValidString(name) || hasControlOrNUL(name) {
		server.WriteError(w, server.BadRequest("name", "name must be 1 to 100 characters without control characters"))
		return
	}
	askDest := req.AskDest != nil && *req.AskDest
	dest := ""
	if !askDest {
		if req.Dest == nil || strings.TrimSpace(*req.Dest) == "" {
			server.WriteError(w, server.BadRequest("dest", "dest is required unless ask_dest is true"))
			return
		}
		rawDest := strings.TrimSpace(*req.Dest)
		if !utf8.ValidString(rawDest) || hasControlOrNUL(rawDest) || !filepath.IsAbs(rawDest) {
			server.WriteError(w, server.BadRequest("dest", "dest must be an absolute path"))
			return
		}
		dest = filepath.Clean(rawDest)
		for _, dir := range m.exclude() {
			if within(dest, dir) {
				server.WriteError(w, server.BadRequest("dest", "dest must not be inside a storage root, the state or the cache directory"))
				return
			}
		}
	}
	format, herr := oneOf("format", req.Format, "jpeg", "jpeg", "tiff8", "tiff16")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	ext := map[string]string{"jpeg": ".jpg", "tiff8": ".tif", "tiff16": ".tif"}[format]
	quality := 90
	if req.Quality != nil {
		if *req.Quality < 1 || *req.Quality > 100 {
			server.WriteError(w, server.BadRequest("quality", "quality must be from 1 to 100"))
			return
		}
		quality = *req.Quality
	}
	subsampling, herr := oneOf("subsampling", req.Subsampling, "420", "444", "420")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	longEdge := 0
	if req.LongEdge != nil {
		if *req.LongEdge != 0 && (*req.LongEdge < 16 || *req.LongEdge > 65535) {
			server.WriteError(w, server.BadRequest("long_edge", "long_edge must be 0 or from 16 to 65535"))
			return
		}
		longEdge = *req.LongEdge
	}
	colorspace, herr := oneOf("colorspace", req.Colorspace, "srgb", "srgb")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	sharpen, herr := oneOf("sharpen", req.Sharpen, "screen", "none", "screen", "print")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	metadata, herr := oneOf("metadata", req.Metadata, "all", "all", "no_gps", "none")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	onConflict, herr := oneOf("on_conflict", req.OnConflict, "suffix", "suffix", "skip", "replace")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	namingCfg := defaultExportNaming()
	if req.Naming != nil {
		compiled, herr := parseExportNaming(req.Naming, ext)
		if herr != nil {
			server.WriteError(w, herr)
			return
		}
		namingCfg = compiled.cfg
	}
	gpu := true
	if req.GPU != nil {
		gpu = *req.GPU
	}
	reencode := req.Reencode != nil && *req.Reencode

	var out exportPresetJSON
	err := m.catalogUpdate(r.Context(), func(tx *catalog.Tx) error {
		st, err := loadExportPresetStore(tx.Conn())
		if err != nil {
			return err
		}
		now := catalog.FormatTime(tx.Now())
		fold := catalog.Fold(name)
		var targetIdx = -1
		if req.ID != nil {
			for i, p := range st.Presets {
				if p.ID == *req.ID {
					targetIdx = i
					break
				}
			}
			if targetIdx < 0 {
				return errPresetNotFound()
			}
		}
		for i, p := range st.Presets {
			if i != targetIdx && catalog.Fold(p.Name) == fold {
				return server.NewError(http.StatusConflict, "conflict", "an export preset with this name exists")
			}
		}
		preset := exportPresetJSON{
			Name:        name,
			AskDest:     askDest,
			Dest:        dest,
			Format:      format,
			GPU:         gpu,
			Reencode:    reencode,
			Quality:     quality,
			Subsampling: subsampling,
			LongEdge:    longEdge,
			Colorspace:  colorspace,
			Sharpen:     sharpen,
			Metadata:    metadata,
			OnConflict:  onConflict,
			Naming:      namingCfg,
			CreatedAt:   now,
			UpdatedAt:   now,
		}
		if targetIdx >= 0 {
			preset.ID = st.Presets[targetIdx].ID
			preset.CreatedAt = st.Presets[targetIdx].CreatedAt
			st.Presets[targetIdx] = preset
		} else {
			preset.ID = st.NextID
			st.NextID++
			st.Presets = append(st.Presets, preset)
		}
		out = preset
		return saveExportPresetStore(tx, st)
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"preset": out})
}

// DELETE /api/export/presets/{id}
func (m *Module) handleDeleteExportPreset(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeEmptyBody(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, err := strconv.ParseInt(p["id"], 10, 64)
	if err != nil || id < 1 {
		server.WriteError(w, errPresetNotFound())
		return
	}
	err = m.catalogUpdate(r.Context(), func(tx *catalog.Tx) error {
		st, err := loadExportPresetStore(tx.Conn())
		if err != nil {
			return err
		}
		idx := -1
		for i, pr := range st.Presets {
			if pr.ID == id {
				idx = i
				break
			}
		}
		if idx < 0 {
			return errPresetNotFound()
		}
		st.Presets = append(st.Presets[:idx], st.Presets[idx+1:]...)
		return saveExportPresetStore(tx, st)
	})
	if err != nil {
		server.WriteError(w, catalogError(err))
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]int64{"deleted": 1})
}
