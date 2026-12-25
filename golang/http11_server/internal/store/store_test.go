package store

import (
	"context"
	"errors"
	"path/filepath"
	"testing"
)

func newTestStore(t *testing.T) *Store {
	t.Helper()
	path := filepath.Join(t.TempDir(), "todos.db")
	st, err := Open(path)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { st.Close() })
	return st
}

func mustCreate(t *testing.T, st *Store, in Todo) Todo {
	t.Helper()
	out, err := st.Create(context.Background(), in)
	if err != nil {
		t.Fatalf("Create(%+v): %v", in, err)
	}
	return out
}

func TestCRUD(t *testing.T) {
	st := newTestStore(t)
	ctx := context.Background()

	in := Todo{Title: "ship it", Description: "demo", Priority: 3}
	out := mustCreate(t, st, in)
	if out.ID <= 0 {
		t.Fatalf("id = %d, want > 0", out.ID)
	}
	if out.Title != "ship it" || out.Description != "demo" || out.Priority != 3 {
		t.Errorf("created = %+v", out)
	}
	if out.Done {
		t.Errorf("done = true, want false")
	}
	if out.SortOrder != -1 {
		t.Errorf("sort_order = %d, want -1 (unranked)", out.SortOrder)
	}
	if out.LastModifiedTimestamp <= 0 {
		t.Errorf("timestamp = %d, want > 0", out.LastModifiedTimestamp)
	}

	got, err := st.Get(ctx, out.ID)
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	if got != out {
		t.Errorf("Get = %+v, want %+v", got, out)
	}

	upd := got
	upd.Done = true
	upd.Title = "shipped"
	updated, err := st.Update(ctx, out.ID, upd)
	if err != nil {
		t.Fatalf("Update: %v", err)
	}
	if !updated.Done || updated.Title != "shipped" {
		t.Errorf("updated = %+v", updated)
	}

	if err := st.Delete(ctx, out.ID); err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if _, err := st.Get(ctx, out.ID); !errors.Is(err, ErrNotFound) {
		t.Errorf("Get after delete err = %v, want ErrNotFound", err)
	}
}

func TestNotFound(t *testing.T) {
	st := newTestStore(t)
	ctx := context.Background()
	if _, err := st.Get(ctx, 424242); !errors.Is(err, ErrNotFound) {
		t.Errorf("Get missing err = %v, want ErrNotFound", err)
	}
	if _, err := st.Update(ctx, 424242, Todo{Title: "x"}); !errors.Is(err, ErrNotFound) {
		t.Errorf("Update missing err = %v, want ErrNotFound", err)
	}
	if err := st.Delete(ctx, 424242); !errors.Is(err, ErrNotFound) {
		t.Errorf("Delete missing err = %v, want ErrNotFound", err)
	}
}

func TestListPagePaginationAndSort(t *testing.T) {
	st := newTestStore(t)
	ctx := context.Background()

	// Five todos; ids ascending in creation order.
	for i := 1; i <= 5; i++ {
		mustCreate(t, st, Todo{Title: "t", Priority: 2})
	}

	// Page 1 of 2-per-page: newest first (same-second ties -> id DESC).
	pg, err := st.ListPage(ctx, Filter{DoneFilter: -1, Page: 1, PerPage: 2})
	if err != nil {
		t.Fatalf("ListPage: %v", err)
	}
	if pg.Total != 5 || pg.TotalPages != 3 || pg.Page != 1 || pg.PerPage != 2 {
		t.Errorf("page meta = %+v", pg)
	}
	if len(pg.Items) != 2 || pg.Items[0].ID != 5 || pg.Items[1].ID != 4 {
		t.Errorf("page1 ids = %v, want [5 4]", idsOf(pg.Items))
	}

	pg3, err := st.ListPage(ctx, Filter{DoneFilter: -1, Page: 3, PerPage: 2})
	if err != nil {
		t.Fatalf("ListPage p3: %v", err)
	}
	if len(pg3.Items) != 1 || pg3.Items[0].ID != 1 {
		t.Errorf("page3 ids = %v, want [1]", idsOf(pg3.Items))
	}

	// per_page 0 / absent = all.
	all, err := st.ListPage(ctx, Filter{DoneFilter: -1, Page: 1, PerPage: 0})
	if err != nil {
		t.Fatalf("ListPage all: %v", err)
	}
	if len(all.Items) != 5 || all.TotalPages != 1 {
		t.Errorf("all = %d items, total_pages %d", len(all.Items), all.TotalPages)
	}

	// Out-of-range page -> empty items, meta still sane.
	pg9, err := st.ListPage(ctx, Filter{DoneFilter: -1, Page: 9, PerPage: 2})
	if err != nil {
		t.Fatalf("ListPage p9: %v", err)
	}
	if len(pg9.Items) != 0 || pg9.Total != 5 {
		t.Errorf("page9 = %+v", pg9)
	}
}

func TestListSearchAndDoneFilter(t *testing.T) {
	st := newTestStore(t)
	ctx := context.Background()

	mustCreate(t, st, Todo{Title: "Buy Milk", Description: "oat", Done: false})
	mustCreate(t, st, Todo{Title: "buy bread", Description: "rye", Done: true})
	mustCreate(t, st, Todo{Title: "Call mom", Description: "milk run", Done: false})

	// Case-insensitive substring on title OR description.
	pg, err := st.ListPage(ctx, Filter{Search: "milk", DoneFilter: -1})
	if err != nil {
		t.Fatalf("search: %v", err)
	}
	if pg.Total != 2 {
		t.Errorf("search milk total = %d, want 2 (title hit + description hit)", pg.Total)
	}
	pg, _ = st.ListPage(ctx, Filter{Search: "BUY", DoneFilter: -1})
	if pg.Total != 2 {
		t.Errorf("search BUY total = %d, want 2", pg.Total)
	}
	// % in the term is literal, not a wildcard.
	pg, _ = st.ListPage(ctx, Filter{Search: "%", DoneFilter: -1})
	if pg.Total != 0 {
		t.Errorf("search %% total = %d, want 0 (literal percent)", pg.Total)
	}

	// Done filter.
	pg, _ = st.ListPage(ctx, Filter{DoneFilter: 1})
	if pg.Total != 1 || !pg.Items[0].Done {
		t.Errorf("done=1 page = %+v", pg)
	}
	pg, _ = st.ListPage(ctx, Filter{DoneFilter: 0})
	if pg.Total != 2 {
		t.Errorf("done=0 total = %d, want 2", pg.Total)
	}
	// Combined.
	pg, _ = st.ListPage(ctx, Filter{Search: "buy", DoneFilter: 0})
	if pg.Total != 1 {
		t.Errorf("combined total = %d, want 1", pg.Total)
	}
}

func TestReorderRankAndCrossSection(t *testing.T) {
	st := newTestStore(t)
	ctx := context.Background()

	a := mustCreate(t, st, Todo{Title: "a"})
	b := mustCreate(t, st, Todo{Title: "b"})
	c := mustCreate(t, st, Todo{Title: "c"})

	// Manual rank ASC (unranked last), then modified/id DESC.
	if err := st.Reorder(ctx, []int64{c.ID, a.ID}, true); err != nil {
		t.Fatalf("Reorder: %v", err)
	}
	pg, err := st.ListPage(ctx, Filter{DoneFilter: -1})
	if err != nil {
		t.Fatalf("ListPage: %v", err)
	}
	got := idsOf(pg.Items)
	want := []int64{c.ID, a.ID, b.ID}
	if !equalIDs(got, want) {
		t.Errorf("order = %v, want %v", got, want)
	}
	for _, it := range pg.Items[:2] {
		if !it.Done {
			t.Errorf("reordered-done item %+v not done", it)
		}
	}
	if pg.Items[0].SortOrder != 0 || pg.Items[1].SortOrder != 1024 {
		t.Errorf("ranks = %d,%d want 0,1024", pg.Items[0].SortOrder, pg.Items[1].SortOrder)
	}
	if pg.Items[2].Done {
		t.Errorf("unlisted item b became done")
	}

	// Reopen across sections: reorder back with done=false.
	if err := st.Reorder(ctx, []int64{b.ID}, false); err != nil {
		t.Fatalf("Reorder2: %v", err)
	}
	gotB, err := st.Get(ctx, b.ID)
	if err != nil {
		t.Fatalf("Get b: %v", err)
	}
	if gotB.Done || gotB.SortOrder != 0 {
		t.Errorf("b after reopen = %+v", gotB)
	}

	// Empty reorder is a no-op success (C behavior).
	if err := st.Reorder(ctx, nil, true); err != nil {
		t.Errorf("empty reorder err = %v", err)
	}
}

func TestMigrationFromLegacySchema(t *testing.T) {
	// Pre-existing DB without due_at/sort_order (old C schema) must open
	// and migrate idempotently; reopening must also succeed.
	path := filepath.Join(t.TempDir(), "legacy.db")

	// Build a legacy-schema file directly (no due_at/sort_order columns).
	raw, err := sqlOpen(path)
	if err != nil {
		t.Fatalf("legacy open: %v", err)
	}
	if _, err := raw.Exec(`CREATE TABLE todos (
		id INTEGER PRIMARY KEY AUTOINCREMENT,
		done INTEGER NOT NULL DEFAULT 0,
		title TEXT NOT NULL,
		description TEXT NOT NULL DEFAULT '',
		priority INTEGER NOT NULL DEFAULT 2,
		last_modified_timestamp INTEGER NOT NULL)`); err != nil {
		t.Fatalf("legacy schema: %v", err)
	}
	if _, err := raw.Exec(`INSERT INTO todos (done,title,description,priority,last_modified_timestamp)
		VALUES (0,'legacy','old',1, 1720000000)`); err != nil {
		t.Fatalf("legacy insert: %v", err)
	}
	raw.Close()

	for i := 0; i < 2; i++ { // open twice: second open must tolerate duplicate-column
		st, err := Open(path)
		if err != nil {
			t.Fatalf("Open #%d after migration: %v", i, err)
		}
		pg, err := st.ListPage(context.Background(), Filter{DoneFilter: -1})
		if err != nil {
			t.Fatalf("ListPage #%d: %v", i, err)
		}
		if pg.Total != 1 || pg.Items[0].Title != "legacy" {
			t.Fatalf("migrated rows = %+v", pg)
		}
		if pg.Items[0].DueAt != 0 || pg.Items[0].SortOrder != -1 {
			t.Errorf("migration defaults due_at=%d sort_order=%d, want 0/-1",
				pg.Items[0].DueAt, pg.Items[0].SortOrder)
		}
		st.Close()
	}
}

func idsOf(items []Todo) []int64 {
	ids := make([]int64, len(items))
	for i, t := range items {
		ids[i] = t.ID
	}
	return ids
}

func equalIDs(a, b []int64) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
