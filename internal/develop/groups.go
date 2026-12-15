package develop

import (
	"encoding/json"
	"strings"

	"okphotos/internal/imaging"
	"okphotos/internal/server"
)

// groupOrder lists the parameter groups of API.md 6.5 in their documented order.
var groupOrder = []string{"profile", "wb", "tone", "curve", "presence", "color", "hsl", "crop", "lens", "sharpen"}

// groupFields maps each group to its top-level PARAMS.md keys. Every global key but "v" is in
// exactly one group (TestGroupsCoverParams); "layers" is photo-local and belongs to no group, so
// paste/sync/presets never copy or store it and always preserve a target's own layers.
var groupFields = map[string][]string{
	"profile":  {"profile", "look"},
	"wb":       {"wb"},
	"tone":     {"exposure", "contrast", "highlights", "shadows", "whites", "blacks"},
	"curve":    {"curve"},
	"presence": {"texture", "clarity", "dehaze"},
	"color":    {"vibrance", "saturation"},
	"hsl":      {"hsl"},
	"crop":     {"crop", "rotate", "flip_h"},
	"lens":     {"lens"},
	"sharpen":  {"sharpen"},
}

// parseGroups validates a groups list: non-empty names of groupOrder, or exactly ["all"]. It
// returns the groups in documented order without duplicates (["all"] stays ["all"]).
func parseGroups(list []string) ([]string, *server.HTTPError) {
	bad := server.BadRequest("groups", "groups must be a non-empty list of "+strings.Join(groupOrder, ", ")+`, or ["all"]`)
	if len(list) == 0 {
		return nil, bad
	}
	if len(list) == 1 && list[0] == "all" {
		return []string{"all"}, nil
	}
	seen := map[string]bool{}
	for _, g := range list {
		if _, ok := groupFields[g]; !ok {
			return nil, bad
		}
		seen[g] = true
	}
	var out []string
	for _, g := range groupOrder {
		if seen[g] {
			out = append(out, g)
		}
	}
	return out, nil
}

// fieldsOf returns the set of top-level keys the groups cover.
func fieldsOf(groups []string) map[string]bool {
	out := map[string]bool{}
	for _, g := range groups {
		if g == "all" {
			for _, fs := range groupFields {
				for _, f := range fs {
					out[f] = true
				}
			}
			continue
		}
		for _, f := range groupFields[g] {
			out[f] = true
		}
	}
	return out
}

// mergeGroups copies every field of the groups from source over target (both full params
// documents, OKP_PARAMS_JSON_FULL) and returns the canonical result. Because the source is
// full, a field it would omit counts as its generic default: a group is always copied whole.
// Photo-local fields outside every group (such as "layers") are never copied from source and
// are preserved untouched on target.
func mergeGroups(target, source []byte, fields map[string]bool) ([]byte, error) {
	var t, s map[string]json.RawMessage
	if err := json.Unmarshal(target, &t); err != nil {
		return nil, err
	}
	if err := json.Unmarshal(source, &s); err != nil {
		return nil, err
	}
	// The embedded JPEG is asset-specific. Don't install an unusable source via a
	// preset or a paste over a different RAW file. Leave its profile and look alone.
	if string(s["profile"]) == `"leica-original"` && string(t["profile"]) != `"leica-original"` {
		delete(s, "profile")
		delete(s, "look")
	}
	for f := range fields {
		if v, ok := s[f]; ok {
			t[f] = v
		}
	}
	doc, err := json.Marshal(t)
	if err != nil {
		return nil, err
	}
	return imaging.CanonicalParams(doc, false)
}

// stripLayers removes the photo-local "layers" key from a full params JSON document so bulk
// pastes do not re-scan source brush strokes on every target.
func stripLayers(full []byte) ([]byte, error) {
	var m map[string]json.RawMessage
	if err := json.Unmarshal(full, &m); err != nil {
		return nil, err
	}
	if _, ok := m["layers"]; !ok {
		return full, nil
	}
	delete(m, "layers")
	return json.Marshal(m)
}

// onlyGroups keeps the fields of the groups (and "v") of a canonical params document and
// returns the canonical result (presets store only their groups).
func onlyGroups(canonical []byte, fields map[string]bool) ([]byte, error) {
	var m map[string]json.RawMessage
	if err := json.Unmarshal(canonical, &m); err != nil {
		return nil, err
	}
	for k := range m {
		if k != "v" && !fields[k] {
			delete(m, k)
		}
	}
	doc, err := json.Marshal(m)
	if err != nil {
		return nil, err
	}
	return imaging.CanonicalParams(doc, false)
}
