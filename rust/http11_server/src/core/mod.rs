//! Generic framework segment (C `src/core/` + `include/`): the
//! hand-rolled HTTP wire code, router/interceptor multiplexor, and
//! listening-socket server. No todo-domain knowledge lives here.
//!
//! * [`socket`] — raw fd RAII + every socket syscall (libc).
//! * [`http`] — request parsing, response framing, MIME, static files
//!   (C `http.c`/`http.h`, incl. the size limits).
//! * [`rest`] — router, interceptor chain, Accept negotiation
//!   (C `rest.c`/`rest.h`).
//! * [`server`] — accept loop, thread-per-connection, graceful drain
//!   (C `http_server_*` in `http.c`).
//! * [`plain`] — JSON→plain-text transcoding (C `interceptors.c`).
//! * [`lru_cache`] — thread-safe bounded LRU response cache + SWR
//!   refresh pool (C `src/core/lru_cache.c`).

pub mod http;
pub mod lru_cache;
pub mod plain;
pub mod rest;
pub mod server;
pub mod socket;

// Re-exports used by tests / main wiring.
pub use http::{MAX_BODY_SIZE, Request, Response, SHUTDOWN_DRAIN_SECONDS};
pub use lru_cache::{EntrySnapshot, LruCache};
pub use rest::{App, Context, MediaType, negotiate_accept};
