// Package todos implements the /api/todos REST handlers.
//
// It is the Go equivalent of the C server's src/business/todo_handlers.c:
// each handler reads the parsed request from the core.Context (query,
// path params, and the already-read Body bytes), calls the store with
// context.Background() (the C handlers had no cancellation plumbing
// either), and writes JSON into the core.Response. Handlers never
// touch sockets or wire framing — chunked vs Content-Length is the
// Response's Chunked flag, consumed by core.SendResponse.
package todos

import (
	"context"
	"encoding/json"
	"errors"
	"strconv"

	"http11_server/internal/core"
	"http11_server/internal/store"
)

// Handler is the todo API handler set, bound to a store.
type Handler struct {
	Store *store.Store
}

// List handles GET /api/todos: paginated envelope, sent chunked
// (res.Chunked=true, mirroring C handle_list_todos setting
// res->chunked). Query: search, done=true/false, page, per_page.
func (h *Handler) List(ctx *core.Context, res *core.Response) {
	f := store.Filter{DoneFilter: -1, Page: 1, PerPage: 0}
	f.Search = ctx.Request.QueryParam("search")
	switch ctx.Request.QueryParam("done") {
	case "true":
		f.DoneFilter = 1
	case "false":
		f.DoneFilter = 0
	}
	if s, ok := ctx.Request.QueryValue("page"); ok {
		if n, err := strconv.Atoi(s); err == nil {
			f.Page = n
		}
	}
	if s, ok := ctx.Request.QueryValue("per_page"); ok {
		if n, err := strconv.Atoi(s); err == nil {
			f.PerPage = n
		}
	}

	pg, err := h.Store.ListPage(context.Background(), f)
	if err != nil {
		res.SetJSON(500, `{"error":"Database error"}`)
		return
	}
	env, _ := json.Marshal(pg)
	res.SetJSON(200, string(env))
	res.Chunked = true // exercise outgoing chunked framing (curl -i -N)
}

// Get handles GET /api/todos/:id.
func (h *Handler) Get(ctx *core.Context, res *core.Response) {
	id, ok := parseID(ctx, res)
	if !ok {
		return
	}
	t, err := h.Store.Get(context.Background(), id)
	if errors.Is(err, store.ErrNotFound) {
		res.SetJSON(404, `{"error":"TODO not found"}`)
		return
	}
	if err != nil {
		res.SetJSON(500, `{"error":"Database error"}`)
		return
	}
	writeTodo(res, 200, t)
}

// Create handles POST /api/todos.
func (h *Handler) Create(ctx *core.Context, res *core.Response) {
	body, err := decodeBody(ctx.Request.Body)
	if err != nil {
		writeBodyError(res, err)
		return
	}
	in := decodeCreate(body)
	if in.Title == "" {
		res.SetJSON(400, `{"error":"title is required"}`)
		return
	}
	out, err := h.Store.Create(context.Background(), in)
	if err != nil {
		res.SetJSON(500, `{"error":"Failed to create TODO"}`)
		return
	}
	writeTodo(res, 201, out)
}

// Update handles PUT /api/todos/:id (partial update; 404 checked
// before body parsing, as in C handle_update_todo).
func (h *Handler) Update(ctx *core.Context, res *core.Response) {
	id, ok := parseID(ctx, res)
	if !ok {
		return
	}
	existing, err := h.Store.Get(context.Background(), id)
	if errors.Is(err, store.ErrNotFound) {
		res.SetJSON(404, `{"error":"TODO not found"}`)
		return
	}
	if err != nil {
		res.SetJSON(500, `{"error":"Database error"}`)
		return
	}
	body, err := decodeBody(ctx.Request.Body)
	if err != nil {
		writeBodyError(res, err)
		return
	}
	in := applyUpdate(existing, body)
	out, err := h.Store.Update(context.Background(), id, in)
	if errors.Is(err, store.ErrNotFound) {
		res.SetJSON(404, `{"error":"TODO not found"}`)
		return
	}
	if err != nil {
		res.SetJSON(500, `{"error":"Failed to update TODO"}`)
		return
	}
	writeTodo(res, 200, out)
}

// Reorder handles PUT /api/todos/reorder — registered before
// /api/todos/:id so "reorder" is never captured as an id.
func (h *Handler) Reorder(ctx *core.Context, res *core.Response) {
	body, err := decodeBody(ctx.Request.Body)
	if err != nil {
		writeBodyError(res, err)
		return
	}
	rawIDs, ok := body["ids"]
	if !ok {
		res.SetJSON(400, `{"error":"ids array is required"}`)
		return
	}
	var raw []json.RawMessage
	if err := json.Unmarshal(rawIDs, &raw); err != nil {
		res.SetJSON(400, `{"error":"ids array is required"}`)
		return
	}
	done := getBool(body, "done", false)
	ids := make([]int64, 0, len(raw))
	for _, item := range raw {
		var n json.Number
		dec := json.NewDecoder(bytesReader(item))
		dec.UseNumber()
		if err := dec.Decode(&n); err != nil {
			ids = append(ids, 0)
			continue
		}
		if i, err := n.Int64(); err == nil {
			ids = append(ids, i)
		} else if f, err := n.Float64(); err == nil {
			ids = append(ids, int64(f))
		} else {
			ids = append(ids, 0)
		}
	}
	if err := h.Store.Reorder(context.Background(), ids, done); err != nil {
		res.SetJSON(500, `{"error":"Failed to reorder TODOs"}`)
		return
	}
	res.SetJSON(200, `{"reordered":true}`)
}

// Delete handles DELETE /api/todos/:id.
func (h *Handler) Delete(ctx *core.Context, res *core.Response) {
	id, ok := parseID(ctx, res)
	if !ok {
		return
	}
	err := h.Store.Delete(context.Background(), id)
	if errors.Is(err, store.ErrNotFound) {
		res.SetJSON(404, `{"error":"TODO not found"}`)
		return
	}
	if err != nil {
		res.SetJSON(500, `{"error":"Failed to delete TODO"}`)
		return
	}
	res.SetJSON(200, `{"deleted":true}`)
}
