package todos

import (
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"

	"http11_server/internal/core"
	"http11_server/internal/store"
)

// dispatch runs one handler directly against a hand-built
// core.Context/Response — unit tests use core types in-process, no
// sockets and no stdlib HTTP machinery.
func dispatch(h *Handler, method, path string, params map[string]string, query map[string][]string, body string) *core.Response {
	req := core.NewRequest()
	req.Method, req.Path = method, path
	for k, vs := range query {
		for _, v := range vs {
			req.Query = append(req.Query, core.KV{Key: k, Value: v})
		}
	}
	if body != "" {
		req.Body = []byte(body)
	}
	ctx := &core.Context{Request: req}
	for k, v := range params {
		ctx.PathParams = append(ctx.PathParams, core.PathParam{Name: k, Value: v})
	}
	res := core.NewResponse()
	switch method + " " + pathKey(path) {
	case "GET /api/todos":
		h.List(ctx, res)
	case "POST /api/todos":
		h.Create(ctx, res)
	default:
		// :id routes dispatched by caller via direct method below.
	}
	return res
}

func pathKey(p string) string {
	if strings.HasPrefix(p, "/api/todos/") {
		// keep :id shape for dispatch switch callers that pass literals
		return p
	}
	return p
}

func newHandler(t *testing.T) (*Handler, *store.Store) {
	t.Helper()
	st, err := store.Open(filepath.Join(t.TempDir(), "todos.db"))
	if err != nil {
		t.Fatalf("store.Open: %v", err)
	}
	t.Cleanup(func() { st.Close() })
	return &Handler{Store: st}, st
}

func TestCreateDefaultsAndTypeTolerance(t *testing.T) {
	h, _ := newHandler(t)
	call := func(body string) *core.Response {
		req := core.NewRequest()
		req.Method, req.Path, req.Body = "POST", "/api/todos", []byte(body)
		res := core.NewResponse()
		h.Create(&core.Context{Request: req}, res)
		return res
	}
	// Missing optional fields -> defaults (done=false, priority=2, due_at=0).
	res := call(`{"title":"x"}`)
	if res.StatusCode != 201 {
		t.Fatalf("code = %d body=%s", res.StatusCode, res.Body)
	}
	var todo store.Todo
	if err := json.Unmarshal(res.Body, &todo); err != nil {
		t.Fatalf("decode: %v", err)
	}
	if todo.Priority != 2 || todo.Done || todo.DueAt != 0 || todo.SortOrder != -1 {
		t.Errorf("defaults: %+v", todo)
	}
	// Type mismatches tolerated with defaults (C json_get_* fallbacks).
	res = call(`{"title":"y","priority":"high","done":"yes"}`)
	if res.StatusCode != 201 {
		t.Fatalf("tolerant code = %d body=%s", res.StatusCode, res.Body)
	}
	if err := json.Unmarshal(res.Body, &todo); err != nil {
		t.Fatalf("decode: %v", err)
	}
	if todo.Priority != 2 || todo.Done {
		t.Errorf("tolerant defaults: %+v", todo)
	}
}

func TestCreateErrors(t *testing.T) {
	h, _ := newHandler(t)
	cases := []struct {
		name string
		body string
		want string
	}{
		{"invalid json", `{not json`, "Invalid JSON body"},
		{"non-object array", `[1,2]`, "Invalid JSON body"},
		{"non-object string", `"hi"`, "Invalid JSON body"},
		{"empty body", ``, "Invalid JSON body"},
		{"empty title", `{}`, "title is required"},
		{"missing title", `{"description":"d"}`, "title is required"},
	}
	for _, tc := range cases {
		req := core.NewRequest()
		req.Method, req.Path, req.Body = "POST", "/api/todos", []byte(tc.body)
		res := core.NewResponse()
		h.Create(&core.Context{Request: req}, res)
		if res.StatusCode != 400 {
			t.Errorf("%s: code = %d, want 400 (body %s)", tc.name, res.StatusCode, res.Body)
			continue
		}
		if !strings.Contains(string(res.Body), tc.want) {
			t.Errorf("%s: body = %s, want contains %q", tc.name, res.Body, tc.want)
		}
		if ct := res.Header("Content-Type"); !strings.HasPrefix(ct, "application/json") {
			t.Errorf("%s: Content-Type = %q", tc.name, ct)
		}
	}
}

func TestPayloadTooLargeDirectHandler(t *testing.T) {
	h, _ := newHandler(t)
	big := `{"title":"` + strings.Repeat("a", MaxBodyBytes) + `"}`
	req := core.NewRequest()
	req.Method, req.Path, req.Body = "POST", "/api/todos", []byte(big)
	res := core.NewResponse()
	h.Create(&core.Context{Request: req}, res)
	if res.StatusCode != 400 {
		t.Fatalf("oversized code = %d, want 400", res.StatusCode)
	}
	if !strings.Contains(string(res.Body), "Payload too large") {
		t.Errorf("oversized body = %s", res.Body)
	}
}

func TestUpdatePartialAndClearDue(t *testing.T) {
	h, st := newHandler(t)
	created, err := st.Create(t.Context(), store.Todo{
		Title: "orig", Description: "d", Priority: 1, DueAt: 1893456000,
	})
	if err != nil {
		t.Fatalf("create: %v", err)
	}
	call := func(id, body string) *core.Response {
		req := core.NewRequest()
		req.Method, req.Path, req.Body = "PUT", "/api/todos/"+id, []byte(body)
		ctx := &core.Context{Request: req}
		ctx.PathParams = append(ctx.PathParams, core.PathParam{Name: "id", Value: id})
		res := core.NewResponse()
		h.Update(ctx, res)
		return res
	}
	// Partial: done only — other fields kept.
	res := call("1", `{"done":true}`)
	if res.StatusCode != 200 {
		t.Fatalf("update code = %d body=%s", res.StatusCode, res.Body)
	}
	var todo store.Todo
	_ = json.Unmarshal(res.Body, &todo)
	if !todo.Done || todo.Title != "orig" || todo.Priority != 1 || todo.DueAt != 1893456000 {
		t.Errorf("partial update = %+v", todo)
	}
	// Explicit due_at 0 clears.
	res = call("1", `{"due_at":0}`)
	_ = json.Unmarshal(res.Body, &todo)
	if todo.DueAt != 0 {
		t.Errorf("due_at after clear = %d, want 0", todo.DueAt)
	}
	// Missing todo -> 404 (checked before body parsing, as in C).
	res = call("9999", `{bad`)
	if res.StatusCode != 404 {
		t.Errorf("update missing code = %d, want 404", res.StatusCode)
	}
	// Invalid body on existing todo -> 400 Invalid JSON body.
	res = call("1", `{bad`)
	if res.StatusCode != 400 || !strings.Contains(string(res.Body), "Invalid JSON body") {
		t.Errorf("update bad body = %d %s", res.StatusCode, res.Body)
	}
	_ = created
}

func TestDecodeHelpers(t *testing.T) {
	body, err := decodeBody([]byte(`{"title":"smile \ud83d\ude00 caf\u00e9"}`))
	if err != nil {
		t.Fatalf("decodeBody: %v", err)
	}
	title := getString(body, "title", "")
	if title != "smile 😀 café" {
		t.Errorf("title = %q", title)
	}
	for _, s := range []string{"", "null", "42", `"str"`, "[1]", "{bad"} {
		if _, err := decodeObject([]byte(s)); err == nil {
			t.Errorf("decodeObject(%q) err = nil, want error", s)
		}
	}
	if _, err := decodeObject([]byte(`{"a":1}`)); err != nil {
		t.Errorf("decodeObject valid err = %v", err)
	}
	// List handler through dispatch helper: chunked flag + envelope.
	h, _ := newHandler(t)
	_ = dispatch // (kept for symmetry with integration helpers)
	req := core.NewRequest()
	req.Method, req.Path = "GET", "/api/todos"
	res := core.NewResponse()
	h.List(&core.Context{Request: req}, res)
	if res.StatusCode != 200 || !res.Chunked {
		t.Errorf("list = %d chunked=%v body=%s", res.StatusCode, res.Chunked, res.Body)
	}
}
