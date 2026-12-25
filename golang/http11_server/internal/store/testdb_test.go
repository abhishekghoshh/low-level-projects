package store

import "database/sql"

// sqlOpen opens a raw SQLite handle for test fixtures (legacy schema).
func sqlOpen(path string) (*sql.DB, error) { return sql.Open("sqlite", path) }
