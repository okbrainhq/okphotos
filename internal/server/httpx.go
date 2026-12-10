package server

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"mime"
	"net/http"
	"strconv"
	"strings"
)

// MaxJSONBody is the size limit of a JSON request body (docs/API.md 1.4).
const MaxJSONBody = 1 << 20

// CSP is the Content-Security-Policy sent on every response (docs/API.md 1.3).
const CSP = "default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; " +
	"connect-src 'self'; img-src 'self' blob:; form-action 'none'; frame-ancestors 'none'; base-uri 'none'"

// HTTPError is an API error: an HTTP status and the JSON body {"error": Code, "message": Message}
// plus any Extra members (docs/API.md 1.5 and 11).
type HTTPError struct {
	Status  int
	Code    string
	Message string
	Extra   map[string]any
}

func (e *HTTPError) Error() string { return e.Code + ": " + e.Message }

// ErrorCode and ErrorMessage let a job function return an *HTTPError: the job's `error` object
// then carries the same code and message (internal/jobs).
func (e *HTTPError) ErrorCode() string    { return e.Code }
func (e *HTTPError) ErrorMessage() string { return e.Message }

// NewError builds an HTTPError.
func NewError(status int, code, message string) *HTTPError {
	return &HTTPError{Status: status, Code: code, Message: message}
}

// With returns the error with one extra top-level member, for example With("param", "limit").
func (e *HTTPError) With(key string, value any) *HTTPError {
	if e.Extra == nil {
		e.Extra = map[string]any{}
	}
	e.Extra[key] = value
	return e
}

// BadRequest is 400 bad_request naming the offending field or query parameter.
func BadRequest(param, message string) *HTTPError {
	return NewError(http.StatusBadRequest, "bad_request", message).With("param", param)
}

// setBaseHeaders sets the headers every response carries. Handlers override Cache-Control only
// for the immutable image renditions.
func setBaseHeaders(h http.Header) {
	h.Set("Content-Security-Policy", CSP)
	h.Set("X-Content-Type-Options", "nosniff")
	h.Set("Cross-Origin-Opener-Policy", "same-origin")
	h.Set("Cross-Origin-Resource-Policy", "same-origin")
	h.Set("Referrer-Policy", "no-referrer")
	h.Set("Cache-Control", "no-store")
}

// WriteJSON writes a JSON response.
func WriteJSON(w http.ResponseWriter, status int, v any) {
	body, err := json.Marshal(v)
	if err != nil {
		status = http.StatusInternalServerError
		body = []byte(`{"error":"internal_error","message":"cannot encode the response"}`)
	}
	h := w.Header()
	h.Set("Content-Type", "application/json")
	h.Set("Content-Length", strconv.Itoa(len(body)))
	w.WriteHeader(status)
	_, _ = w.Write(body)
}

// WriteError writes an API error. Errors that are not *HTTPError become 500 internal_error and
// their text stays out of the response.
func WriteError(w http.ResponseWriter, err error) {
	var he *HTTPError
	if !errors.As(err, &he) {
		he = NewError(http.StatusInternalServerError, "internal_error", "internal error; see the daemon log")
	}
	body := map[string]any{}
	for k, v := range he.Extra {
		body[k] = v
	}
	body["error"] = he.Code
	body["message"] = he.Message
	WriteJSON(w, he.Status, body)
}

// DecodeJSONBody reads a request body under the rules of docs/API.md 1.4 into v (a pointer to a
// struct): Content-Type application/json, at most 1 MiB, exactly one JSON object, no unknown
// top-level fields. An empty body is accepted when allowEmpty is set and leaves v untouched.
func DecodeJSONBody(r *http.Request, v any, allowEmpty bool) *HTTPError {
	if r.ContentLength > MaxJSONBody {
		return NewError(http.StatusRequestEntityTooLarge, "too_large", "request body is larger than 1 MiB")
	}
	if r.Body == nil {
		r.Body = http.NoBody
	}
	raw, err := io.ReadAll(io.LimitReader(r.Body, MaxJSONBody+1))
	var mbe *http.MaxBytesError
	if errors.As(err, &mbe) {
		return NewError(http.StatusRequestEntityTooLarge, "too_large", "request body is larger than 1 MiB")
	}
	if err != nil {
		return NewError(http.StatusBadRequest, "invalid_json", "cannot read the request body")
	}
	if len(raw) > MaxJSONBody {
		return NewError(http.StatusRequestEntityTooLarge, "too_large", "request body is larger than 1 MiB")
	}
	if len(raw) == 0 && allowEmpty {
		return nil
	}
	mt, _, _ := mime.ParseMediaType(r.Header.Get("Content-Type"))
	if mt != "application/json" {
		return NewError(http.StatusUnsupportedMediaType, "unsupported_media_type", "Content-Type must be application/json")
	}
	trimmed := strings.TrimLeft(string(raw), " \t\r\n")
	if !strings.HasPrefix(trimmed, "{") {
		return NewError(http.StatusBadRequest, "invalid_json", "request body must be a JSON object")
	}
	dec := json.NewDecoder(strings.NewReader(trimmed))
	dec.DisallowUnknownFields()
	if err := dec.Decode(v); err != nil {
		const marker = `json: unknown field "`
		if msg := err.Error(); strings.HasPrefix(msg, marker) {
			name := strings.TrimSuffix(strings.TrimPrefix(msg, marker), `"`)
			return BadRequest(name, fmt.Sprintf("unknown field %q", name))
		}
		var te *json.UnmarshalTypeError
		if errors.As(err, &te) && te.Field != "" {
			return BadRequest(te.Field, fmt.Sprintf("%s has the wrong type", te.Field))
		}
		return NewError(http.StatusBadRequest, "invalid_json", "request body is not valid JSON")
	}
	if _, err := dec.Token(); err != io.EOF {
		return NewError(http.StatusBadRequest, "invalid_json", "request body must be a single JSON object")
	}
	return nil
}

// DecodeEmptyBody accepts a request that has no body or the body {} (docs/API.md: "no body, or
// {}"), under the same rules as DecodeJSONBody.
func DecodeEmptyBody(r *http.Request) *HTTPError {
	var none struct{}
	return DecodeJSONBody(r, &none, true)
}

// CheckQuery rejects query parameters an endpoint does not define (docs/API.md 1.4).
func CheckQuery(r *http.Request, allowed ...string) *HTTPError {
	for name := range r.URL.Query() {
		ok := false
		for _, a := range allowed {
			if a == name {
				ok = true
				break
			}
		}
		if !ok {
			return BadRequest(name, fmt.Sprintf("unknown query parameter %q", name))
		}
	}
	return nil
}

// QueryInt reads an optional integer query parameter in [lo, hi]. A repeated, empty or
// non-numeric value is 400 bad_request naming the parameter.
func QueryInt(r *http.Request, name string, def, lo, hi int) (int, *HTTPError) {
	raw := r.URL.Query()[name]
	if len(raw) == 0 {
		return def, nil
	}
	v, err := strconv.Atoi(raw[0])
	if len(raw) > 1 || err != nil || v < lo || v > hi {
		return 0, BadRequest(name, name+" must be an integer from "+strconv.Itoa(lo)+" to "+strconv.Itoa(hi))
	}
	return v, nil
}

// QueryFloat reads an optional number query parameter in [lo, hi].
func QueryFloat(r *http.Request, name string, def, lo, hi float64) (float64, *HTTPError) {
	raw := r.URL.Query()[name]
	if len(raw) == 0 {
		return def, nil
	}
	v, err := strconv.ParseFloat(raw[0], 64)
	if len(raw) > 1 || err != nil || math.IsNaN(v) || v < lo || v > hi {
		return 0, BadRequest(name, name+" must be a number from "+strconv.FormatFloat(lo, 'g', -1, 64)+
			" to "+strconv.FormatFloat(hi, 'g', -1, 64))
	}
	return v, nil
}

// QueryList reads a comma list that may also be repeated (?state=running,queued or
// ?state=running&state=queued). Every value must be in allowed; empty items are an error.
func QueryList(r *http.Request, name string, allowed []string) ([]string, *HTTPError) {
	var out []string
	for _, raw := range r.URL.Query()[name] {
		for _, v := range strings.Split(raw, ",") {
			ok := false
			for _, a := range allowed {
				if v == a {
					ok = true
					break
				}
			}
			if !ok {
				return nil, BadRequest(name, fmt.Sprintf("%s must be a comma list of %s", name, strings.Join(allowed, ", ")))
			}
			out = append(out, v)
		}
	}
	return out, nil
}
