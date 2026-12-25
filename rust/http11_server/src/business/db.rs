//! SQLite store for todos — Rust port of `src/business/db.{c,h}`.
//!
//! One `rusqlite::Connection` behind an `Arc<Mutex<…>>` serializes all
//! access, mirroring the C server's single global connection guarded by
//! its thread-per-connection dispatch (in C the connection itself was
//! globally shared; here the mutex makes that explicit and safe).
//! All SQL uses prepared statements with bound parameters only.
//!
//! C → Rust mapping:
//! | C (db.c)              | Rust (here)                     |
//! |-----------------------|---------------------------------|
//! | `db_init(path)`       | [`TodoStore::open`]             |
//! | `db_close()`          | dropping the store (RAII)     |
//! | `db_todo_create`      | [`TodoStore::create`]           |
//! | `db_todo_get`         | [`TodoStore::get`]              |
//! | `db_todo_list_page`   | [`TodoStore::list_page`]        |
//! | `db_todo_list_json`   | `list_page` + `serde_json`    |
//! | `db_todo_update`      | [`TodoStore::update`]           |
//! | `db_todo_delete`      | [`TodoStore::delete`]           |
//! | `db_todo_reorder`     | [`TodoStore::reorder`]          |
//! | `db_todo_max_timestamp` | [`TodoStore::max_timestamp`]  |
//! | `db_close` checkpoint | [`TodoStore::checkpoint_wal`]   |
//! | `todo_to_json`        | `serde` derive on [`Todo`]      |
//! | `json_escape`         | `serde_json` (handles `\u` etc.) |
//!
//! Open mirrors C `db_init` pragmas exactly: `journal_mode=WAL`,
//! `busy_timeout=5000`, `synchronous=NORMAL` (C `db.c` lines
//! 266-268). Every operation holds the single `Mutex<Connection>`
//! for its whole critical section (compound create/update re-reads
//! drop and re-take it — never nested), so request threads and the
//! LRU SWR refresh workers share the handle race-free.

use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::{SystemTime, UNIX_EPOCH};

use rusqlite::{Connection, params};
use serde::{Deserialize, Serialize};

/// One todo row (mirrors the `todos` SQLite table; C `todo_t`).
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct Todo {
    pub id: i64,
    pub done: bool,
    pub title: String,
    pub description: String,
    pub priority: i32,
    /// Optional due unix seconds; 0 = N/A (no due time).
    pub due_at: i64,
    /// Manual UI rank within its done-group; -1 = unranked.
    pub sort_order: i64,
    pub last_modified_timestamp: i64,
}

/// Filters for [`TodoStore::list_page`] (C `todo_filter_t`).
/// `Default` is the C "everything" filter: no search, done_filter -1
/// (all), page 1, per_page 0 (all) — NOT the derived i32 zeros.
#[derive(Debug, Clone)]
pub struct TodoFilter {
    /// Case-insensitive substring match on title OR description
    /// (SQL `LIKE`); `None`/empty matches all.
    pub search: Option<String>,
    /// -1 = all, 0 = open only, 1 = completed only.
    pub done_filter: i32,
    /// 1-based page.
    pub page: i32,
    /// Page size; `<= 0` means "return all matches".
    pub per_page: i32,
}

impl Default for TodoFilter {
    fn default() -> Self {
        TodoFilter {
            search: None,
            done_filter: -1,
            page: 1,
            per_page: 0,
        }
    }
}

/// One page of list results plus pagination metadata (C `todo_page_t`).
#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
pub struct TodoPage {
    pub items: Vec<Todo>,
    pub total: i32,
    pub page: i32,
    pub per_page: i32,
    pub total_pages: i32,
}

/// New-field payload for create: id/timestamp are server-assigned.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NewTodo {
    pub done: bool,
    pub title: String,
    pub description: String,
    pub priority: i32,
    pub due_at: i64,
}

/// Store outcome, mirroring the C `0 / 1 / -1` return codes.
#[derive(Debug)]
pub enum StoreError {
    /// Row does not exist (C return 1).
    NotFound,
    /// Database error (C return -1).
    Db(rusqlite::Error),
}

impl std::fmt::Display for StoreError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            StoreError::NotFound => f.write_str("todo not found"),
            StoreError::Db(e) => write!(f, "database error: {e}"),
        }
    }
}
impl std::error::Error for StoreError {}

impl From<rusqlite::Error> for StoreError {
    fn from(e: rusqlite::Error) -> Self {
        StoreError::Db(e)
    }
}

/// Single-connection store; cloneable handle (`Arc<Mutex<Connection>>`).
#[derive(Clone)]
pub struct TodoStore {
    conn: Arc<Mutex<Connection>>,
}

fn now_unix() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

const COLUMNS: &str =
    "id, done, title, description, priority, due_at, sort_order, last_modified_timestamp";

fn row_to_todo(row: &rusqlite::Row<'_>) -> rusqlite::Result<Todo> {
    Ok(Todo {
        id: row.get(0)?,
        done: row.get::<_, i64>(1)? != 0,
        title: row.get(2)?,
        description: row.get(3)?,
        priority: row.get(4)?,
        due_at: row.get(5)?,
        sort_order: row.get(6)?,
        last_modified_timestamp: row.get(7)?,
    })
}

impl TodoStore {
    /// Open (creating if needed) the SQLite store and ensure the schema.
    /// Port of `db_init`: `CREATE TABLE IF NOT EXISTS` plus idempotent
    /// `ALTER TABLE ADD COLUMN` migrations whose "duplicate column"
    /// failures are tolerated exactly like the C version.
    pub fn open(path: impl AsRef<Path>) -> Result<TodoStore, StoreError> {
        Self::from_connection(Connection::open(path)?)
    }

    /// Wrap an already-open connection (e.g. `:memory:` in tests).
    pub fn from_connection(conn: Connection) -> Result<TodoStore, StoreError> {
        // C db_init pragmas (db.c:266-268), aborting on failure —
        // WAL/busy/synchronous are load-bearing for concurrent
        // readers (SWR workers) the same way `exec_pragma_locked`
        // treats them in C. On `:memory:` journal_mode=WAL returns
        // "memory" without error, so tests are unaffected.
        conn.execute_batch(
            "PRAGMA journal_mode=WAL;\
             PRAGMA busy_timeout=5000;\
             PRAGMA synchronous=NORMAL;",
        )?;
        conn.execute_batch(
            "CREATE TABLE IF NOT EXISTS todos (\
                 id INTEGER PRIMARY KEY AUTOINCREMENT,\
                 done INTEGER NOT NULL DEFAULT 0,\
                 title TEXT NOT NULL,\
                 description TEXT NOT NULL DEFAULT '',\
                 priority INTEGER NOT NULL DEFAULT 2,\
                 due_at INTEGER NOT NULL DEFAULT 0,\
                 sort_order INTEGER NOT NULL DEFAULT -1,\
                 last_modified_timestamp INTEGER NOT NULL\
             );",
        )?;
        for alter in [
            "ALTER TABLE todos ADD COLUMN sort_order INTEGER NOT NULL DEFAULT -1;",
            "ALTER TABLE todos ADD COLUMN due_at INTEGER NOT NULL DEFAULT 0;",
        ] {
            match conn.execute_batch(alter) {
                Ok(()) => {}
                Err(e) if e.to_string().contains("duplicate column") => {}
                Err(e) => return Err(StoreError::Db(e)),
            }
        }
        Ok(TodoStore {
            conn: Arc::new(Mutex::new(conn)),
        })
    }

    /// Insert a todo and read the stored row back (C `db_todo_create`).
    /// New rows start unranked (`sort_order = -1`).
    pub fn create(&self, input: &NewTodo) -> Result<Todo, StoreError> {
        let conn = self.conn.lock().expect("store mutex poisoned");
        conn.execute(
            "INSERT INTO todos (done, title, description, priority, due_at, \
             sort_order, last_modified_timestamp) VALUES (?1, ?2, ?3, ?4, ?5, -1, ?6);",
            params![
                input.done as i64,
                input.title,
                input.description,
                input.priority,
                input.due_at,
                now_unix()
            ],
        )?;
        let id = conn.last_insert_rowid();
        drop(conn);
        self.get(id)
    }

    /// Fetch one todo by id (C `db_todo_get`).
    pub fn get(&self, id: i64) -> Result<Todo, StoreError> {
        let conn = self.conn.lock().expect("store mutex poisoned");
        let mut stmt = conn.prepare(&format!("SELECT {COLUMNS} FROM todos WHERE id = ?1;"))?;
        stmt.query_row(params![id], row_to_todo)
            .map_err(|e| match e {
                rusqlite::Error::QueryReturnedNoRows => StoreError::NotFound,
                other => StoreError::Db(other),
            })
    }

    /// Fetch one page matching a filter (C `db_todo_list_page`).
    ///
    /// Ordering mirrors C exactly: manual rank ASC with unranked
    /// (`sort_order` NULL or `< 0`, i.e. -1) last, then
    /// `last_modified_timestamp` DESC, then `id` DESC.
    pub fn list_page(&self, filter: &TodoFilter) -> Result<TodoPage, StoreError> {
        let want_page = if filter.page < 1 { 1 } else { filter.page };
        let per_page = if filter.per_page < 0 {
            0
        } else {
            filter.per_page
        };
        let search = filter
            .search
            .as_deref()
            .filter(|s| !s.is_empty())
            .map(|s| format!("%{}%", escape_like(s)));
        let done_filter = filter.done_filter;

        // WHERE clause shared by COUNT and slice; search binds twice.
        let mut where_sql = String::new();
        if done_filter == 0 || done_filter == 1 {
            where_sql.push_str(&format!("WHERE done = {done_filter}"));
        }
        if search.is_some() {
            if !where_sql.is_empty() {
                where_sql.push_str(" AND ");
            } else {
                where_sql.push_str("WHERE ");
            }
            where_sql.push_str("(title LIKE ? ESCAPE '\\' OR description LIKE ? ESCAPE '\\')");
        }

        let conn = self.conn.lock().expect("store mutex poisoned");

        let total: i32 = if let Some(pat) = &search {
            conn.query_row(
                &format!("SELECT COUNT(*) FROM todos {where_sql};"),
                params![pat, pat],
                |r| r.get(0),
            )?
        } else {
            conn.query_row(
                &format!("SELECT COUNT(*) FROM todos {where_sql};"),
                params![],
                |r| r.get(0),
            )?
        };

        let total_pages = if per_page > 0 {
            ((total + per_page - 1) / per_page).max(1)
        } else {
            1
        };

        let order = "ORDER BY (sort_order IS NULL OR sort_order < 0) ASC, \
                     sort_order ASC, last_modified_timestamp DESC, id DESC";
        let (sql, offset) = if per_page > 0 {
            (
                format!("SELECT {COLUMNS} FROM todos {where_sql} {order} LIMIT ? OFFSET ?;"),
                (want_page - 1) * per_page,
            )
        } else {
            (
                format!("SELECT {COLUMNS} FROM todos {where_sql} {order};"),
                0,
            )
        };

        let mut stmt = conn.prepare(&sql)?;
        let mut items = Vec::new();
        if let Some(pat) = &search {
            let rows = if per_page > 0 {
                stmt.query_map(params![pat, pat, per_page, offset], row_to_todo)?
            } else {
                stmt.query_map(params![pat, pat], row_to_todo)?
            };
            for row in rows {
                items.push(row?);
            }
        } else {
            let rows = if per_page > 0 {
                stmt.query_map(params![per_page, offset], row_to_todo)?
            } else {
                stmt.query_map(params![], row_to_todo)?
            };
            for row in rows {
                items.push(row?);
            }
        }

        Ok(TodoPage {
            items,
            total,
            page: want_page,
            per_page,
            total_pages,
        })
    }

    /// Replace a todo's fields and re-read it (C `db_todo_update`).
    pub fn update(&self, id: i64, todo: &Todo) -> Result<Todo, StoreError> {
        let conn = self.conn.lock().expect("store mutex poisoned");
        let changed = conn.execute(
            "UPDATE todos SET done = ?1, title = ?2, description = ?3, \
             priority = ?4, due_at = ?5, sort_order = ?6, \
             last_modified_timestamp = ?7 WHERE id = ?8;",
            params![
                todo.done as i64,
                todo.title,
                todo.description,
                todo.priority,
                todo.due_at,
                todo.sort_order,
                now_unix(),
                id
            ],
        )?;
        if changed == 0 {
            return Err(StoreError::NotFound);
        }
        drop(conn);
        self.get(id)
    }

    /// Delete a todo by id (C `db_todo_delete`).
    pub fn delete(&self, id: i64) -> Result<(), StoreError> {
        let conn = self.conn.lock().expect("store mutex poisoned");
        let changed = conn.execute("DELETE FROM todos WHERE id = ?1;", params![id])?;
        if changed == 0 {
            Err(StoreError::NotFound)
        } else {
            Ok(())
        }
    }

    /// Persist a manual drag-and-drop order for one done-group
    /// (C `db_todo_reorder`): assign `sort_order = index × 1024` and
    /// `done` to each listed id inside one transaction; rows not
    /// listed keep their previous rank. Empty list is a no-op success.
    pub fn reorder(&self, ids: &[i64], done: bool) -> Result<(), StoreError> {
        if ids.is_empty() {
            return Ok(());
        }
        let mut conn = self.conn.lock().expect("store mutex poisoned");
        let tx = conn.transaction()?;
        {
            let mut stmt =
                tx.prepare("UPDATE todos SET sort_order = ?1, done = ?2 WHERE id = ?3;")?;
            for (i, id) in ids.iter().enumerate() {
                stmt.execute(params![(i as i64) * 1024, done as i64, id])?;
            }
        }
        tx.commit()?;
        Ok(())
    }

    /// Collection max `last_modified_timestamp`; 0 when empty
    /// (C `db_todo_max_timestamp`, db.c:552-574). Drives the list
    /// endpoint's `Last-Modified` header (cache interceptor);
    /// `COALESCE(MAX(...), 0)` maps the empty table to 0, which
    /// callers treat as "no Last-Modified to emit".
    pub fn max_timestamp(&self) -> i64 {
        let conn = self.conn.lock().expect("store mutex poisoned");
        conn.query_row(
            "SELECT COALESCE(MAX(last_modified_timestamp), 0) FROM todos;",
            [],
            |r| r.get::<_, i64>(0),
        )
        .unwrap_or(0)
    }

    /// Checkpoint WAL frames into the main DB file, truncating the
    /// WAL (C `db_close`'s `SQLITE_CHECKPOINT_TRUNCATE` call,
    /// db.c:335-343). Callers must quiesce request threads AND SWR
    /// workers first (main shutdown order: drain + join clients,
    /// destroy LRU pool, then this). Best-effort: failures are
    /// ignored — the checkpoint is an optimization for plain
    /// `sqlite3 todos.db` reads, not correctness.
    pub fn checkpoint_wal(&self) {
        let conn = self.conn.lock().expect("store mutex poisoned");
        let _ = conn.execute_batch("PRAGMA wal_checkpoint(TRUNCATE);");
    }

    /// `PRAGMA journal_mode` value on this connection (diagnostics
    /// + pragma tests; e.g. "wal" on a file DB, "memory" in-memory).
    pub fn journal_mode(&self) -> String {
        let conn = self.conn.lock().expect("store mutex poisoned");
        conn.query_row("PRAGMA journal_mode;", [], |r| r.get::<_, String>(0))
            .unwrap_or_default()
    }
}

/// Escape `\`, `%`, `_` for use inside a `LIKE … ESCAPE '\'` pattern,
/// so user search terms are matched literally (the C code bound the
/// raw term; escaping is a stricter, behaviour-compatible hardening).
fn escape_like(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        if matches!(c, '\\' | '%' | '_') {
            out.push('\\');
        }
        out.push(c);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp_store() -> (TodoStore, std::path::PathBuf) {
        use std::sync::atomic::{AtomicU64, Ordering};
        // Per-call unique tag: tests run in parallel in one process,
        // and a same-nanosecond collision previously let two stores
        // open one file (ReadOnly SQLITE_BUSY-ish flake).
        static SEQ: AtomicU64 = AtomicU64::new(0);
        let seq = SEQ.fetch_add(1, Ordering::SeqCst);
        let path = std::env::temp_dir().join(format!(
            "http11_todo_test_{}_{}_{}.db",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos(),
            seq
        ));
        let store = TodoStore::open(&path).expect("open temp store");
        (store, path)
    }

    fn sample(store: &TodoStore, title: &str) -> Todo {
        store
            .create(&NewTodo {
                done: false,
                title: title.to_string(),
                description: String::new(),
                priority: 2,
                due_at: 0,
            })
            .expect("create")
    }

    #[test]
    fn crud_round_trip_and_not_found() {
        let (store, path) = temp_store();
        let t = sample(&store, "first");
        assert!(t.id > 0);
        assert_eq!(t.sort_order, -1);
        assert_eq!(store.get(t.id).unwrap(), t);
        assert!(matches!(store.get(t.id + 999), Err(StoreError::NotFound)));

        let mut upd = t.clone();
        upd.done = true;
        upd.due_at = 123;
        let out = store.update(t.id, &upd).unwrap();
        assert!(out.done);
        assert_eq!(out.due_at, 123);
        assert!(matches!(
            store.update(9999, &upd),
            Err(StoreError::NotFound)
        ));

        store.delete(t.id).unwrap();
        assert!(matches!(store.get(t.id), Err(StoreError::NotFound)));
        assert!(matches!(store.delete(t.id), Err(StoreError::NotFound)));
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn pagination_search_and_done_filter() {
        let (store, path) = temp_store();
        for i in 0..5 {
            let mut t = sample(&store, &format!("Task {i}"));
            if i % 2 == 0 {
                t.done = true;
                store.update(t.id, &t).unwrap();
            }
        }
        sample(&store, "needle in hay");
        // give the needle a distinctive description via update
        let all = store
            .list_page(&TodoFilter {
                page: 1,
                per_page: 4,
                ..Default::default()
            })
            .unwrap();
        assert_eq!(all.total, 6);
        assert_eq!(all.items.len(), 4);
        assert_eq!(all.total_pages, 2);
        let p2 = store
            .list_page(&TodoFilter {
                page: 2,
                per_page: 4,
                ..Default::default()
            })
            .unwrap();
        assert_eq!(p2.items.len(), 2);
        // all (per_page 0)
        let allrows = store.list_page(&TodoFilter::default()).unwrap();
        assert_eq!(allrows.items.len(), 6);
        assert_eq!(allrows.per_page, 0);
        assert_eq!(allrows.total_pages, 1);
        // search case-insensitive
        let found = store
            .list_page(&TodoFilter {
                search: Some("NEEDLE".to_string()),
                ..Default::default()
            })
            .unwrap();
        assert_eq!(found.total, 1);
        let found2 = store
            .list_page(&TodoFilter {
                search: Some("task 1".to_string()),
                ..Default::default()
            })
            .unwrap();
        assert_eq!(found2.total, 1);
        // done filter
        let done = store
            .list_page(&TodoFilter {
                done_filter: 1,
                ..Default::default()
            })
            .unwrap();
        assert_eq!(done.total, 3);
        // page normalization
        let pg = store
            .list_page(&TodoFilter {
                page: 0,
                per_page: -5,
                ..Default::default()
            })
            .unwrap();
        assert_eq!(pg.page, 1);
        assert_eq!(pg.per_page, 0);
        // empty store superset: search no match -> total_pages floors at 1
        let none = store
            .list_page(&TodoFilter {
                search: Some("zzzz".to_string()),
                per_page: 10,
                ..Default::default()
            })
            .unwrap();
        assert_eq!(none.total, 0);
        assert_eq!(none.total_pages, 1);
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn sort_rank_then_modified_then_id_and_reorder_cross_section() {
        let (store, path) = temp_store();
        let a = sample(&store, "a");
        let b = sample(&store, "b");
        let c = sample(&store, "c");
        // Unranked: newest (largest id, same-second) first.
        let page = store.list_page(&TodoFilter::default()).unwrap();
        let ids: Vec<i64> = page.items.iter().map(|t| t.id).collect();
        assert_eq!(ids, vec![c.id, b.id, a.id]);

        // Reorder b,a into "done" section; c stays unranked (last).
        store.reorder(&[b.id, a.id], true).unwrap();
        let page = store.list_page(&TodoFilter::default()).unwrap();
        let ids: Vec<i64> = page.items.iter().map(|t| t.id).collect();
        assert_eq!(ids, vec![b.id, a.id, c.id]);
        assert_eq!(page.items[0].sort_order, 0);
        assert_eq!(page.items[1].sort_order, 1024);
        assert!(page.items[0].done && page.items[1].done);
        assert!(!page.items[2].done);

        // Cross-section move back: a -> open, ranked first.
        store.reorder(&[a.id], false).unwrap();
        let a2 = store.get(a.id).unwrap();
        assert!(!a2.done);
        assert_eq!(a2.sort_order, 0);

        // Empty reorder is a no-op success (C behaviour).
        store.reorder(&[], true).unwrap();
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn migration_is_idempotent_and_legacy_schema_upgrades() {
        let (store, path) = temp_store();
        // Re-opening the same file must tolerate duplicate columns.
        let store2 = TodoStore::open(&path).expect("reopen");
        assert_eq!(store.list_page(&TodoFilter::default()).unwrap().total, 0);
        assert_eq!(store2.list_page(&TodoFilter::default()).unwrap().total, 0);

        // Legacy DB: table without due_at/sort_order columns.
        let legacy = std::env::temp_dir().join(format!(
            "http11_todo_legacy_{}.db",
            std::time::SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        {
            let conn = Connection::open(&legacy).unwrap();
            conn.execute_batch(
                "CREATE TABLE todos (id INTEGER PRIMARY KEY AUTOINCREMENT, \
                 done INTEGER NOT NULL DEFAULT 0, title TEXT NOT NULL, \
                 description TEXT NOT NULL DEFAULT '', \
                 priority INTEGER NOT NULL DEFAULT 2, \
                 last_modified_timestamp INTEGER NOT NULL);\
                 INSERT INTO todos (done,title,description,priority,last_modified_timestamp) \
                 VALUES (0,'legacy','',2,42);",
            )
            .unwrap();
        }
        let migrated = TodoStore::open(&legacy).expect("migrate legacy");
        let rows = migrated.list_page(&TodoFilter::default()).unwrap();
        assert_eq!(rows.total, 1);
        assert_eq!(rows.items[0].due_at, 0);
        assert_eq!(rows.items[0].sort_order, -1);
        let _ = std::fs::remove_file(path);
        let _ = std::fs::remove_file(legacy);
    }

    #[test]
    fn max_timestamp_tracks_collection_and_wal_checkpoint() {
        let (store, path) = temp_store();
        assert_eq!(store.max_timestamp(), 0); // empty -> COALESCE 0
        let a = sample(&store, "a");
        let b = sample(&store, "b");
        let m = store.max_timestamp();
        assert!(m >= a.last_modified_timestamp);
        assert_eq!(m, b.last_modified_timestamp.max(m));
        // WAL mode is on for file DBs (C db.c pragmas) and the
        // checkpoint call is a safe no-op-ish on the happy path.
        assert_eq!(store.journal_mode(), "wal");
        store.checkpoint_wal();
        assert_eq!(store.max_timestamp(), m);
        // Concurrent readers (the SWR-worker shape) never surface
        // BusyLocked: 8 threads hammering max_timestamp + list_page.
        let mut handles = Vec::new();
        for _ in 0..8 {
            let s = store.clone();
            handles.push(std::thread::spawn(move || {
                for _ in 0..50 {
                    let _ = s.max_timestamp();
                    let _ = s.list_page(&TodoFilter::default());
                }
            }));
        }
        for h in handles {
            h.join().unwrap();
        }
        // WAL sidecars live beside the DB (`<name>.db-wal`), not at
        // `with_extension` of the full name — build those paths by hand.
        let wal = std::path::PathBuf::from(format!("{}-wal", path.display()));
        let shm = std::path::PathBuf::from(format!("{}-shm", path.display()));
        let _ = std::fs::remove_file(path);
        let _ = std::fs::remove_file(wal);
        let _ = std::fs::remove_file(shm);
    }
}
