// Package store is the SQLite persistence layer for todos.
//
// It is the Go equivalent of the C server's src/business/db.c (+ db.h):
// schema creation with idempotent migrations for pre-existing databases,
// prepared/bound queries only (database/sql with ? placeholders), and
// single-writer safety via MaxOpenConns(1) — the FULLMUTEX-equivalent
// serialized access of C's one handle under g_db_lock (a single pooled
// connection serializes every statement, so request goroutines and SWR
// refresh workers share the store race-safely). WAL journaling +
// busy_timeout=5000 + synchronous=NORMAL mirror C's pragmas exactly;
// Close checkpoints the WAL (TRUNCATE) before closing, as C db_close
// does. Row order, pagination metadata, and the transactional reorder
// all mirror the C behavior.
package store

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"strings"
	"time"

	_ "modernc.org/sqlite" // pure-Go SQLite driver (no cgo); registers driver "sqlite"
)

// Todo is one row of the todos table (mirrors C todo_t).
type Todo struct {
	ID                    int64  `json:"id"`
	Done                  bool   `json:"done"`
	Title                 string `json:"title"`
	Description           string `json:"description"`
	Priority              int    `json:"priority"`
	DueAt                 int64  `json:"due_at"`
	SortOrder             int64  `json:"sort_order"`
	LastModifiedTimestamp int64  `json:"last_modified_timestamp"`
}

// FilterDefaultDoneFilter is the "no done filter" sentinel (C's -1).
// Callers must set DoneFilter to this explicitly when they want all rows:
// the Go zero value 0 would mean "open only", which is a footgun.
const FilterDefaultDoneFilter = -1

// Filter selects rows for ListPage (mirrors C todo_filter_t).
type Filter struct {
	Search     string // "" = all; else LIKE substring on title OR description
	DoneFilter int    // -1 (FilterDefaultDoneFilter) = all, 0 = open only, 1 = completed only
	Page       int    // 1-based
	PerPage    int    // <=0 = all matches
}

// Page is one page of list results plus pagination metadata.
type Page struct {
	Items      []Todo `json:"items"`
	Total      int    `json:"total"`
	Page       int    `json:"page"`
	PerPage    int    `json:"per_page"`
	TotalPages int    `json:"total_pages"`
}

// ErrNotFound is returned by Get/Update/Delete when no row matches.
var ErrNotFound = errors.New("todo not found")

const todoColumns = "id, done, title, description, priority, due_at, sort_order, last_modified_timestamp"

// Store wraps a *sql.DB opened on a SQLite file (or ":memory:").
type Store struct {
	db *sql.DB
}

// Open opens (creating if needed) the SQLite store at path and ensures
// the schema, including idempotent migrations for pre-existing DBs that
// lack the due_at / sort_order columns.
func Open(path string) (*Store, error) {
	db, err := sql.Open("sqlite", path)
	if err != nil {
		return nil, fmt.Errorf("open sqlite: %w", err)
	}
	// Single-writer safety (mirrors the C server's single *sqlite3 handle).
	db.SetMaxOpenConns(1)
	db.SetMaxIdleConns(1)

	s := &Store{db: db}
	if err := s.applyPragmas(context.Background()); err != nil {
		db.Close()
		return nil, err
	}
	if err := s.migrate(context.Background()); err != nil {
		db.Close()
		return nil, err
	}
	return s, nil
}

// applyPragmas sets the C db_init pragmas, in C order and through
// the same single connection: journal_mode=WAL, busy_timeout=5000,
// synchronous=NORMAL (C exec_pragma_locked aborts init on any
// failure — WAL/busy/synchronous are load-bearing for concurrent
// request + SWR-worker access, so a silent failure would hide
// exactly the race this module exists to prevent). modernc.org/
// sqlite accepts these via _pragma DSN parameters, but issuing them
// as statements mirrors C's exec path and fails loudly when the
// driver rejects one. journal_mode=WAL on an in-memory database is
// a no-op in SQLite (mode stays "memory") — harmless, matching the
// C open of ":memory:".
func (s *Store) applyPragmas(ctx context.Context) error {
	for _, pragma := range []string{
		"PRAGMA journal_mode=WAL",
		"PRAGMA busy_timeout=5000",
		"PRAGMA synchronous=NORMAL",
	} {
		if _, err := s.db.ExecContext(ctx, pragma); err != nil {
			return fmt.Errorf("pragma %q: %w", pragma, err)
		}
	}
	return nil
}

// Close checkpoints the WAL (TRUNCATE) into the main file, then
// releases the database handle (C db_close). Callers must quiesce
// BOTH user goroutine classes first: request goroutines (server
// drain+join) and LRU refresh workers (cache Destroy joins them) —
// shutdown_app's ordering enforces this. Idempotent-tolerant: a
// checkpoint failure is returned alongside the close error; the
// handle is always closed.
func (s *Store) Close() error {
	_, ckptErr := s.db.ExecContext(context.Background(),
		"PRAGMA wal_checkpoint(TRUNCATE)")
	err := s.db.Close()
	if ckptErr != nil {
		return fmt.Errorf("wal checkpoint: %w", ckptErr)
	}
	return err
}

// MaxTimestamp returns the maximum last_modified_timestamp across
// all todos, or 0 when the table is empty (C db_todo_max_timestamp:
// COALESCE(MAX(...),0)). It drives the list endpoint's
// Last-Modified header (the newest write wins, so the header
// advances exactly when the collection changes). Errors yield 0 —
// "no Last-Modified to emit" — matching C's fail-soft return.
func (s *Store) MaxTimestamp(ctx context.Context) int64 {
	var maxTs int64
	err := s.db.QueryRowContext(ctx,
		"SELECT COALESCE(MAX(last_modified_timestamp), 0) FROM todos").Scan(&maxTs)
	if err != nil {
		return 0
	}
	return maxTs
}

// DB exposes the underlying handle (tests / diagnostics only).
func (s *Store) DB() *sql.DB { return s.db }

func (s *Store) migrate(ctx context.Context) error {
	const schema = `CREATE TABLE IF NOT EXISTS todos (
		id INTEGER PRIMARY KEY AUTOINCREMENT,
		done INTEGER NOT NULL DEFAULT 0,
		title TEXT NOT NULL,
		description TEXT NOT NULL DEFAULT '',
		priority INTEGER NOT NULL DEFAULT 2,
		due_at INTEGER NOT NULL DEFAULT 0,
		sort_order INTEGER NOT NULL DEFAULT -1,
		last_modified_timestamp INTEGER NOT NULL
	);`
	if _, err := s.db.ExecContext(ctx, schema); err != nil {
		return fmt.Errorf("create table: %w", err)
	}
	// Idempotent migrations: add missing columns, tolerating the
	// "duplicate column name" error a migrated DB produces (as in C).
	for _, ddl := range []string{
		"ALTER TABLE todos ADD COLUMN sort_order INTEGER NOT NULL DEFAULT -1",
		"ALTER TABLE todos ADD COLUMN due_at INTEGER NOT NULL DEFAULT 0",
	} {
		if _, err := s.db.ExecContext(ctx, ddl); err != nil {
			if strings.Contains(err.Error(), "duplicate column") {
				continue
			}
			return fmt.Errorf("migrate: %w", err)
		}
	}
	return nil
}

func boolToInt(b bool) int {
	if b {
		return 1
	}
	return 0
}

// scanTodo reads one row in todoColumns order.
func scanTodo(sc interface{ Scan(dest ...any) error }) (Todo, error) {
	var t Todo
	var done int
	err := sc.Scan(&t.ID, &done, &t.Title, &t.Description, &t.Priority,
		&t.DueAt, &t.SortOrder, &t.LastModifiedTimestamp)
	t.Done = done != 0
	return t, err
}

// Create inserts a todo and returns the persisted row
// (id/timestamp assigned; sort_order starts unranked, -1).
func (s *Store) Create(ctx context.Context, in Todo) (Todo, error) {
	now := time.Now().Unix()
	res, err := s.db.ExecContext(ctx,
		"INSERT INTO todos (done, title, description, priority, due_at, sort_order, last_modified_timestamp) VALUES (?, ?, ?, ?, ?, ?, ?)",
		boolToInt(in.Done), in.Title, in.Description, in.Priority, in.DueAt, -1, now)
	if err != nil {
		return Todo{}, err
	}
	id, err := res.LastInsertId()
	if err != nil {
		return Todo{}, err
	}
	return s.Get(ctx, id)
}

// Get fetches one todo by id; ErrNotFound when absent.
func (s *Store) Get(ctx context.Context, id int64) (Todo, error) {
	row := s.db.QueryRowContext(ctx,
		"SELECT "+todoColumns+" FROM todos WHERE id = ?", id)
	t, err := scanTodo(row)
	if errors.Is(err, sql.ErrNoRows) {
		return Todo{}, ErrNotFound
	}
	if err != nil {
		return Todo{}, err
	}
	return t, nil
}

// ListPage returns one page of todos matching f: manual rank ASC
// (unranked -1 last) then last_modified DESC, id DESC.
func (s *Store) ListPage(ctx context.Context, f Filter) (Page, error) {
	page := f.Page
	if page < 1 {
		page = 1
	}
	perPage := f.PerPage
	if perPage < 0 {
		perPage = 0
	}

	// Same WHERE clause for COUNT(*) and the page slice (bound params only).
	var conds []string
	var args []any
	// DoneFilter: -1 = all (FilterDefaultDoneFilter), 0 = open, 1 = completed.
	// Any value other than 0/1 (incl. the zero-value trap being guarded
	// against by callers setting FilterDefaultDoneFilter) means "all"
	// exactly as C checks `done_filter == 0 || done_filter == 1`.
	if f.DoneFilter == 0 || f.DoneFilter == 1 {
		conds = append(conds, "done = ?")
		args = append(args, f.DoneFilter)
	}
	if f.Search != "" {
		like := "%" + escapeLike(f.Search) + "%"
		conds = append(conds, "(title LIKE ? ESCAPE '\\' OR description LIKE ? ESCAPE '\\')")
		args = append(args, like, like)
	}
	where := ""
	if len(conds) > 0 {
		where = "WHERE " + strings.Join(conds, " AND ")
	}

	var total int
	if err := s.db.QueryRowContext(ctx,
		"SELECT COUNT(*) FROM todos "+where, args...).Scan(&total); err != nil {
		return Page{}, err
	}

	totalPages := 1
	if perPage > 0 {
		totalPages = (total + perPage - 1) / perPage
		if totalPages < 1 {
			totalPages = 1
		}
	}

	query := "SELECT " + todoColumns + " FROM todos " + where +
		" ORDER BY (sort_order IS NULL OR sort_order < 0) ASC, sort_order ASC, last_modified_timestamp DESC, id DESC"
	qargs := append([]any{}, args...)
	if perPage > 0 {
		query += " LIMIT ? OFFSET ?"
		qargs = append(qargs, perPage, (page-1)*perPage)
	}
	rows, err := s.db.QueryContext(ctx, query, qargs...)
	if err != nil {
		return Page{}, err
	}
	defer rows.Close()

	items := []Todo{}
	for rows.Next() {
		t, err := scanTodo(rows)
		if err != nil {
			return Page{}, err
		}
		items = append(items, t)
	}
	if err := rows.Err(); err != nil {
		return Page{}, err
	}

	return Page{
		Items:      items,
		Total:      total,
		Page:       page,
		PerPage:    perPage,
		TotalPages: totalPages,
	}, nil
}

// Update replaces a todo's fields (timestamp refreshed) and returns the
// persisted row; ErrNotFound when no row matches.
func (s *Store) Update(ctx context.Context, id int64, in Todo) (Todo, error) {
	now := time.Now().Unix()
	res, err := s.db.ExecContext(ctx,
		"UPDATE todos SET done = ?, title = ?, description = ?, priority = ?, due_at = ?, sort_order = ?, last_modified_timestamp = ? WHERE id = ?",
		boolToInt(in.Done), in.Title, in.Description, in.Priority,
		in.DueAt, in.SortOrder, now, id)
	if err != nil {
		return Todo{}, err
	}
	n, err := res.RowsAffected()
	if err != nil {
		return Todo{}, err
	}
	if n == 0 {
		return Todo{}, ErrNotFound
	}
	return s.Get(ctx, id)
}

// Delete removes a todo; ErrNotFound when no row matches.
func (s *Store) Delete(ctx context.Context, id int64) error {
	res, err := s.db.ExecContext(ctx, "DELETE FROM todos WHERE id = ?", id)
	if err != nil {
		return err
	}
	n, err := res.RowsAffected()
	if err != nil {
		return err
	}
	if n == 0 {
		return ErrNotFound
	}
	return nil
}

// Reorder persists a manual drag order for one done-group: sort_order =
// 0, 1024, 2048, … in list order and done set on each listed id
// (cross-section drops complete/reopen the card). Transactional.
func (s *Store) Reorder(ctx context.Context, ids []int64, done bool) error {
	if len(ids) == 0 {
		return nil
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	stmt, err := tx.PrepareContext(ctx, "UPDATE todos SET sort_order = ?, done = ? WHERE id = ?")
	if err != nil {
		tx.Rollback()
		return err
	}
	defer stmt.Close()

	for i, id := range ids {
		if _, err := stmt.ExecContext(ctx, int64(i)*1024, boolToInt(done), id); err != nil {
			tx.Rollback()
			return err
		}
	}
	return tx.Commit()
}

// escapeLike escapes \, % and _ so the search term matches literally
// under `ESCAPE '\'` (C built "%"+term+"%" without escaping; escaping
// keeps %/_ in user input from acting as wildcards — a safe hardening).
func escapeLike(s string) string {
	r := strings.NewReplacer(`\`, `\\`, `%`, `\%`, `_`, `\_`)
	return r.Replace(s)
}
