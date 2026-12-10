package server

import (
	"net/http"
	"strconv"
	"strings"
)

// HeaderName is the header every non-GET request must carry with the value "1". A page from
// another origin cannot set it without a CORS preflight, which this server never answers.
const HeaderName = "X-OKPhotos"

// parseHostHeader splits a Host header into a lower-case name and a port string.
func parseHostHeader(raw string) (name, port string) {
	h := strings.TrimSpace(raw)
	if h == "" {
		return "", ""
	}
	if strings.HasPrefix(h, "[") {
		end := strings.IndexByte(h, ']')
		if end < 0 {
			return strings.ToLower(h), ""
		}
		name = strings.ToLower(h[:end+1])
		if rest := h[end+1:]; strings.HasPrefix(rest, ":") {
			return name, rest[1:]
		}
		return name, ""
	}
	if i := strings.LastIndexByte(h, ':'); i >= 0 {
		return strings.ToLower(h[:i]), h[i+1:]
	}
	return strings.ToLower(h), ""
}

// checkGuards applies docs/API.md 1.2 in order: Host, Origin, Sec-Fetch-Site, header.
//
// The Host check defeats DNS rebinding: a page on attacker.example that resolves to 127.0.0.1
// still sends "Host: attacker.example". The Origin and Sec-Fetch-Site checks refuse requests
// that a browser marks as coming from another site. The header check refuses cross-site form
// posts from browsers that send neither.
func (s *Server) checkGuards(r *http.Request) *HTTPError {
	port := strconv.Itoa(s.Port())
	name, hport := parseHostHeader(r.Host)
	if (name != "127.0.0.1" && name != "localhost") || hport != port {
		return NewError(http.StatusMisdirectedRequest, "bad_host",
			"this server must be addressed as 127.0.0.1:"+port+" or localhost:"+port)
	}
	if origins := r.Header.Values("Origin"); len(origins) > 0 {
		for _, o := range origins {
			if o != "http://127.0.0.1:"+port && o != "http://localhost:"+port {
				return NewError(http.StatusForbidden, "origin_not_allowed", "requests from another origin are refused")
			}
		}
	}
	for _, site := range r.Header.Values("Sec-Fetch-Site") {
		if site != "same-origin" && site != "none" {
			return NewError(http.StatusForbidden, "cross_site_request", "cross-site requests are refused")
		}
	}
	if r.Method == http.MethodOptions {
		return NewError(http.StatusMethodNotAllowed, "method_not_allowed", "OPTIONS is not allowed")
	}
	if r.Method != http.MethodGet && r.Method != http.MethodHead {
		if strings.TrimSpace(r.Header.Get(HeaderName)) != "1" {
			return NewError(http.StatusForbidden, "header_required",
				"requests other than GET must send the header '"+HeaderName+": 1'")
		}
	}
	return nil
}
