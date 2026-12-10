package libraryapi

import (
	"fmt"
	"net/http"
	"net/url"
	"strings"

	"okphotos/internal/catalog"
	"okphotos/internal/server"
)

// parseQuery decodes the query string strictly: a pair that is not valid form encoding is
// 400 (bad_filter for a filter parameter, else bad_request), and parameters other than the
// filter parameters (catalog.IsFilterParam, when filter is set) and extra are rejected
// (docs/API.md 1.4). Both "rating=ge:3&flag=pick,none" and its percent-encoded form
// "rating=ge%3A3&flag=pick%2Cnone" are accepted: they decode to the same values.
func parseQuery(r *http.Request, filter bool, extra ...string) (url.Values, *server.HTTPError) {
	raw := r.URL.RawQuery
	v := url.Values{}
	for _, pair := range strings.Split(raw, "&") {
		if pair == "" {
			continue
		}
		k, val, _ := strings.Cut(pair, "=")
		key, err1 := url.QueryUnescape(k)
		value, err2 := url.QueryUnescape(val)
		if err1 != nil || strings.Contains(k, ";") {
			return nil, server.BadRequest(k, fmt.Sprintf("query parameter %q is not form-encoded", k))
		}
		if err2 != nil || strings.Contains(val, ";") {
			if filter && catalog.IsFilterParam(key) {
				return nil, server.NewError(http.StatusBadRequest, "bad_filter", key+" is not form-encoded").With("param", key)
			}
			return nil, server.BadRequest(key, key+" is not form-encoded")
		}
		v[key] = append(v[key], value)
	}
	for name := range v {
		if filter && catalog.IsFilterParam(name) {
			continue
		}
		known := false
		for _, e := range extra {
			known = known || e == name
		}
		if !known {
			return nil, server.BadRequest(name, fmt.Sprintf("unknown query parameter %q", name))
		}
	}
	return v, nil
}

// single returns the one value of an optional non-filter parameter; a repeat or an empty value
// is 400 bad_request.
func single(v url.Values, name string) (string, bool, *server.HTTPError) {
	vals, ok := v[name]
	if !ok {
		return "", false, nil
	}
	if len(vals) != 1 || vals[0] == "" {
		return "", false, server.BadRequest(name, name+" must be given once, with a value")
	}
	return vals[0], true, nil
}

// limitParam reads limit (docs/API.md 1.7): 1 to 1000, default 200.
func limitParam(v url.Values) (int, *server.HTTPError) {
	s, ok, herr := single(v, "limit")
	if herr != nil || !ok {
		return catalog.DefaultLimit, herr
	}
	n := 0
	for _, ch := range s {
		if ch < '0' || ch > '9' || n > catalog.MaxLimit {
			return 0, server.BadRequest("limit", fmt.Sprintf("limit must be an integer from 1 to %d", catalog.MaxLimit))
		}
		n = n*10 + int(ch-'0')
	}
	if n < 1 || n > catalog.MaxLimit {
		return 0, server.BadRequest("limit", fmt.Sprintf("limit must be an integer from 1 to %d", catalog.MaxLimit))
	}
	return n, nil
}

// GET /api/assets (4.3).
func (a *API) getAssets(w http.ResponseWriter, r *http.Request, _ server.Params) {
	v, herr := parseQuery(r, true, "after", "limit")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	f, err := catalog.ParseFilter(v)
	if err != nil {
		server.WriteError(w, a.apiError(r, err))
		return
	}
	limit, herr := limitParam(v)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	after, _, herr := single(v, "after")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var page catalog.Page
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		page, err = c.ListAssets(r.Context(), f, after, limit)
		return err
	}) {
		return
	}
	body := struct {
		Items   []AssetJSON `json:"items"`
		Next    *string     `json:"next"`
		Matched *int64      `json:"matched"`
		Total   *int64      `json:"total"`
		Query   string      `json:"query"`
	}{Items: assetsJSON(page.Items), Next: strOrNull(page.Next), Query: page.Query}
	if page.Counted {
		body.Matched, body.Total = &page.Matched, &page.Total
	}
	server.WriteJSON(w, http.StatusOK, body)
}

// GET /api/assets/ids (4.3).
func (a *API) getAssetIDs(w http.ResponseWriter, r *http.Request, _ server.Params) {
	v, herr := parseQuery(r, true)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	f, err := catalog.ParseFilter(v)
	if err != nil {
		server.WriteError(w, a.apiError(r, err))
		return
	}
	var list catalog.IDList
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		list, err = c.AssetIDs(r.Context(), f)
		return err
	}) {
		return
	}
	if list.IDs == nil {
		list.IDs = []int64{}
	}
	body := struct {
		IDs       []int64 `json:"ids"`
		Matched   int64   `json:"matched"`
		Total     int64   `json:"total"`
		Query     string  `json:"query"`
		Truncated bool    `json:"truncated,omitempty"`
	}{list.IDs, list.Matched, list.Total, list.Query, list.Truncated}
	server.WriteJSON(w, http.StatusOK, body)
}

// POST /api/assets/batch (4.3).
func (a *API) postAssetsBatch(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var body struct {
		IDs *[]int64 `json:"ids"`
	}
	if herr := server.DecodeJSONBody(r, &body, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if body.IDs == nil {
		server.WriteError(w, server.BadRequest("ids", "ids is required"))
		return
	}
	if herr := checkIDList("ids", *body.IDs, 1, 1000); herr != nil {
		server.WriteError(w, herr)
		return
	}
	var items []catalog.Asset
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		items, err = c.AssetsByIDs(r.Context(), *body.IDs)
		return err
	}) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"items": assetsJSON(items)})
}

// GET /api/assets/{id} (4.3).
func (a *API) getAsset(w http.ResponseWriter, r *http.Request, p server.Params) {
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, herr := pathID(p, "id")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	var d catalog.AssetDetail
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		d, err = c.AssetDetail(r.Context(), id)
		return err
	}) {
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"asset": assetDetailJSON(&d)})
}

// enumFacetValues are the values of the enum facets in the order of the contract's tables.
var enumFacetValues = map[string][]string{
	"rating":  {"0", "1", "2", "3", "4", "5"},
	"flag":    catalog.Flags,
	"label":   catalog.Labels,
	"tier":    catalog.Tiers,
	"kind":    catalog.Kinds,
	"edited":  {"0", "1"},
	"damaged": {"0", "1"},
	"pending": {"0", "1"},
}

// GET /api/assets/facets (4.4).
func (a *API) getFacets(w http.ResponseWriter, r *http.Request, _ server.Params) {
	v, herr := parseQuery(r, true, "fields")
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	f, err := catalog.ParseFilter(v)
	if err != nil {
		server.WriteError(w, a.apiError(r, err))
		return
	}
	var fields []string
	if vals, ok := v["fields"]; ok {
		seen := map[string]bool{}
		for _, raw := range vals {
			for _, name := range strings.Split(raw, ",") {
				known := false
				for _, fn := range catalog.FacetNames {
					known = known || fn == name
				}
				if !known {
					server.WriteError(w, server.BadRequest("fields", "fields must be a comma list of "+strings.Join(catalog.FacetNames, ", ")))
					return
				}
				if !seen[name] {
					seen[name] = true
				}
			}
		}
		for _, fn := range catalog.FacetNames {
			if seen[fn] {
				fields = append(fields, fn)
			}
		}
	}
	var fc catalog.Facets
	if !a.use(w, r, func(c *catalog.Catalog) error {
		var err error
		fc, err = c.Facets(r.Context(), f, fields)
		return err
	}) {
		return
	}
	if fields == nil {
		fields = catalog.FacetNames
	}
	var facets orderedObject
	for _, name := range fields {
		if vals, ok := enumFacetValues[name]; ok {
			var obj orderedObject
			for _, val := range vals {
				obj.add(val, fc.Counts[name][val])
			}
			facets.add(name, obj)
			continue
		}
		type item struct {
			Value any   `json:"value"`
			Count int64 `json:"count"`
		}
		list := []item{}
		for _, fv := range fc.Lists[name] {
			list = append(list, item{fv.Value, fv.Count})
		}
		facets.add(name, list)
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"matched": fc.Matched, "total": fc.Total, "facets": facets})
}
