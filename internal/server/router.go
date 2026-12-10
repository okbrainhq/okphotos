package server

import (
	"net/http"
	"strings"
)

// A route is one line of the endpoint index of docs/API.md section 12.
type route struct {
	method  string
	pattern string   // "/api/assets/{id}/edit"; a {name} segment matches any one segment
	parts   []string // pattern split on "/"
	owner   string   // work package that implements it
	handle  func(w http.ResponseWriter, r *http.Request, params map[string]string)
}

type router struct {
	routes []*route
}

// add registers a handler. A second registration of the same method and pattern replaces the
// first, which is how a work package takes over a planned (501) endpoint.
func (rt *router) add(method, pattern, owner string, h func(http.ResponseWriter, *http.Request, map[string]string)) {
	for _, existing := range rt.routes {
		if existing.method == method && existing.pattern == pattern {
			existing.owner, existing.handle = owner, h
			return
		}
	}
	rt.routes = append(rt.routes, &route{
		method: method, pattern: pattern, parts: strings.Split(pattern, "/"), owner: owner, handle: h,
	})
}

func (r *route) match(parts []string) (map[string]string, bool) {
	if len(parts) != len(r.parts) {
		return nil, false
	}
	var params map[string]string
	for i, want := range r.parts {
		if len(want) > 2 && want[0] == '{' && want[len(want)-1] == '}' {
			if parts[i] == "" {
				return nil, false
			}
			if params == nil {
				params = map[string]string{}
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
func (rt *router) find(method, path string) (found *route, params map[string]string, pathKnown bool) {
	if method == http.MethodHead {
		method = http.MethodGet
	}
	parts := strings.Split(path, "/")
	bestLiterals := -1
	for _, r := range rt.routes {
		p, ok := r.match(parts)
		if !ok {
			continue
		}
		pathKnown = true
		if r.method != method {
			continue
		}
		literals := len(r.parts) - len(p)
		if literals > bestLiterals {
			found, params, bestLiterals = r, p, literals
		}
	}
	return found, params, pathKnown
}
