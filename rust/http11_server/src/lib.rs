//! http11_server library — everything except `src/main.rs` wiring.
//!
//! Mirrors the C `LIB_OBJS`-except-main testability split: the binary
//! is a thin wiring layer (see `src/main.rs`), while all behaviour
//! is reachable through this library for integration tests
//! (`tests/*.rs` link against it like the C unit tests link
//! `LIB_OBJS`).
//!
//! Segment mapping to the C layout (module-for-module):
//! * `src/core/socket.rs` ← socket syscalls in C `http.c` (`libc` FFI)
//! * `src/core/http.rs` ← C `src/core/http.c` + `include/http.h`
//! * `src/core/rest.rs` ← C `src/core/rest.c` + `include/rest.h`
//! * `src/core/server.rs` ← C `http_server_*` in `http.c`
//! * `src/core/plain.rs` ← `json_to_plain_text` in C `interceptors.c`
//! * `src/business/` ← C `src/business/` (`db.c`, `todo_handlers.c`,
//!   `interceptors.c`)
//! * `src/main.rs` (wiring only) ← C `src/main.c`
//!
//! No framework, no async runtime: TCP is driven by direct `libc`
//! syscalls and `std::thread` (one thread per connection, like the
//! C pthread-per-client model).

pub mod business;
pub mod core;

// Re-exports used by tests / main wiring.
pub use business::db::{NewTodo, StoreError, Todo, TodoFilter, TodoPage, TodoStore};
pub use business::todo_handlers;
pub use core::rest::{MediaType, negotiate_accept};
