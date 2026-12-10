package server

import (
	"net/http"
	"strings"
)

// A route is one line of the endpoint index of docs/API.md section 12.
type route struct {
	method       string
	pattern      string   // "/api/assets/{id}/edit"; a {name} segment matches any one segment
	parts        []string // pattern split on "/"
	owner        string   // work package that implements it
	handle       HandlerFunc
	implemented  bool // false while the handler is the 501 placeholder
	needsLibrary bool // 409 no_library before a library exists (docs/API.md 1.5)
}

type router struct {
	routes []*route
}

// add registers a handler. A second registration of the same method and pattern replaces the
// first, which is how a work package takes over a planned (501) endpoint.
func (rt *router) add(method, pattern, owner string, h HandlerFunc) *route {
	for _, existing := range rt.routes {
		if existing.method == method && existing.pattern == pattern {
			existing.owner, existing.handle = owner, h
			return existing
		}
	}
	r := &route{method: method, pattern: pattern, parts: strings.Split(pattern, "/"), owner: owner, handle: h}
	rt.routes = append(rt.routes, r)
	return r
}

// lookup returns the route registered for exactly this method and pattern.
func (rt *router) lookup(method, pattern string) *route {
	for _, r := range rt.routes {
		if r.method == method && r.pattern == pattern {
			return r
		}
	}
	return nil
}

func (r *route) match(parts []string) (Params, bool) {
	if len(parts) != len(r.parts) {
		return nil, false
	}
	var params Params
	for i, want := range r.parts {
		if len(want) > 2 && want[0] == '{' && want[len(want)-1] == '}' {
			if parts[i] == "" {
				return nil, false
			}
			if params == nil {
				params = Params{}
			}
			params[want[1:len(want)-1]] = parts[i]
		} else if parts[i] != want {
			return nil, false
		}
	}
	return params, true
}

// find returns the route for a method and path. When the path exists under another method only,
// pathKnown is true and the caller answers 405. Literal segments win over {name} segments, so
// "/api/assets/facets" is never taken for "/api/assets/{id}". HEAD uses the GET route.
//
// The literal rule holds across methods too: a path that names a literal endpoint of another
// method is that endpoint, so "GET /api/assets/keywords" is 405 (the endpoint is POST only)
// rather than "GET /api/assets/{id}" with id "keywords".
func (rt *router) find(method, path string) (found *route, params Params, pathKnown bool) {
	if method == http.MethodHead {
		method = http.MethodGet
	}
	parts := strings.Split(path, "/")
	bestLiterals, bestAny := -1, -1
	for _, r := range rt.routes {
		p, ok := r.match(parts)
		if !ok {
			continue
		}
		pathKnown = true
		literals := len(r.parts) - len(p)
		if literals > bestAny {
			bestAny = literals
		}
		if r.method != method {
			continue
		}
		if literals > bestLiterals {
			found, params, bestLiterals = r, p, literals
		}
	}
	if found != nil && bestLiterals < bestAny {
		return nil, nil, true
	}
	return found, params, pathKnown
}
