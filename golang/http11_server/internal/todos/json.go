package todos

import (
	"bytes"
	"encoding/json"
	"errors"
	"strconv"
	"strings"

	"http11_server/internal/core"
	"http11_server/internal/store"
)

// MaxBodyBytes is the 4 MiB request-body cap (mirrors C
// HTTP_MAX_BODY_SIZE). NOTE: with the from-scratch parser this cap is
// enforced in core.ParseRequest (ErrOversized -> 400 Payload too large
// + close, before any handler runs) — exactly the C layering. The
// constant is kept here for handler-level diagnostics/tests; decodeBody
// still double-checks the length so oversized bodies passed to
// handlers directly (unit tests) get the same error mapping.
const MaxBodyBytes = 4 * 1024 * 1024

var errPayloadTooLarge = errors.New("payload too large")

// decodeBody decodes already-read request body bytes as a JSON object
// (the parser has de-chunked and size-capped them). Invalid JSON or a
// non-object body -> error mapped to 400 "Invalid JSON body"; over-cap
// (only reachable via direct handler calls) -> "Payload too large".
// Type-mismatched fields are tolerated with defaults (C json_get_*
// accessors with fallbacks).
func decodeBody(body []byte) (map[string]json.RawMessage, error) {
	if len(body) > MaxBodyBytes {
		return nil, errPayloadTooLarge
	}
	return decodeObject(body)
}

// decodeObject requires a JSON object at the top level (C: json_parse
// must yield JSON_OBJECT, else Invalid JSON body).
func decodeObject(body []byte) (map[string]json.RawMessage, error) {
	trimmed := bytes.TrimSpace(body)
	if len(trimmed) == 0 || trimmed[0] != '{' {
		return nil, errors.New("not a JSON object")
	}
	var m map[string]json.RawMessage
	if err := json.Unmarshal(trimmed, &m); err != nil {
		return nil, err
	}
	if m == nil {
		return nil, errors.New("not a JSON object")
	}
	return m, nil
}

// --- Lenient typed accessors (C json_get_string/bool/int equivalents) ---

// getString returns m[key] as a string, or fallback when absent or not
// a JSON string (C json_get_string tolerance).
func getString(m map[string]json.RawMessage, key string, fallback string) string {
	raw, ok := m[key]
	if !ok {
		return fallback
	}
	var s string
	if err := json.Unmarshal(raw, &s); err != nil {
		return fallback
	}
	return s
}

// getBool returns m[key] as a bool, or fallback (C json_get_bool).
func getBool(m map[string]json.RawMessage, key string, fallback bool) bool {
	raw, ok := m[key]
	if !ok {
		return fallback
	}
	var b bool
	if err := json.Unmarshal(raw, &b); err != nil {
		return fallback
	}
	return b
}

// getInt returns m[key] as an int (JSON number truncated), or fallback
// (C json_get_int).
func getInt(m map[string]json.RawMessage, key string, fallback int) int {
	raw, ok := m[key]
	if !ok {
		return fallback
	}
	var n json.Number
	dec := json.NewDecoder(strings.NewReader(string(raw)))
	dec.UseNumber()
	if err := dec.Decode(&n); err != nil {
		return fallback
	}
	if f, err := n.Float64(); err == nil {
		return int(f)
	}
	return fallback
}

// decodeCreate extracts a new todo from a POST body (defaults:
// done=false, priority=2, due_at=0; unknown fields ignored — as in C).
func decodeCreate(body map[string]json.RawMessage) store.Todo {
	return store.Todo{
		Title:       getString(body, "title", ""),
		Description: getString(body, "description", ""),
		Done:        getBool(body, "done", false),
		Priority:    getInt(body, "priority", 2),
		DueAt:       getInt64(body, "due_at", 0),
	}
}

// getInt64 returns m[key] as int64, or fallback (C strtoll-style reads).
func getInt64(m map[string]json.RawMessage, key string, fallback int64) int64 {
	raw, ok := m[key]
	if !ok {
		return fallback
	}
	var n json.Number
	dec := json.NewDecoder(strings.NewReader(string(raw)))
	dec.UseNumber()
	if err := dec.Decode(&n); err != nil {
		return fallback
	}
	if i, err := n.Int64(); err == nil {
		return i
	}
	if f, err := n.Float64(); err == nil {
		return int64(f)
	}
	return fallback
}

// applyUpdate overlays only fields present in the PUT body onto
// existing (mirrors handle_update_todo: explicit due_at 0 clears).
func applyUpdate(existing store.Todo, body map[string]json.RawMessage) store.Todo {
	in := existing
	if _, ok := body["title"]; ok {
		in.Title = getString(body, "title", in.Title)
	}
	if _, ok := body["description"]; ok {
		in.Description = getString(body, "description", in.Description)
	}
	in.Done = getBool(body, "done", existing.Done)
	in.Priority = getInt(body, "priority", existing.Priority)
	if _, ok := body["due_at"]; ok {
		in.DueAt = getInt64(body, "due_at", 0)
	}
	return in
}

// --- Response helpers ---

// writeTodo marshals a todo and sets it as JSON (status text via
// core.SetJSON's map: 200 OK / 201 Created).
func writeTodo(res *core.Response, status int, t store.Todo) {
	b, _ := json.Marshal(t)
	res.SetJSON(status, string(b))
}

// parseID reads the :id path param (C rest_path_param + strtoll).
// Non-numeric ids become 0 (strtoll semantics) and fail lookup with
// 404 TODO not found — identical observable behavior to the old Go
// ParseInt path. Returns ok=false after writing the 404.
func parseID(ctx *core.Context, res *core.Response) (int64, bool) {
	s, _ := ctx.PathParam("id")
	id, err := strconv.ParseInt(s, 10, 64)
	if err != nil {
		// C used strtoll (non-numeric -> 0 -> not found). Keep 404.
		res.SetJSON(404, `{"error":"TODO not found"}`)
		return 0, false
	}
	return id, true
}

// writeBodyError maps a decode failure to the C error responses.
func writeBodyError(res *core.Response, err error) {
	if errors.Is(err, errPayloadTooLarge) {
		res.SetJSON(400, `{"error":"Payload too large"}`)
		return
	}
	res.SetJSON(400, `{"error":"Invalid JSON body"}`)
}
