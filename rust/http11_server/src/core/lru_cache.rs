//! Thread-safe bounded LRU response cache + SWR refresh pool.
//!
//! Port of C `src/core/lru_cache.c` + `include/lru_cache.h`:
//! a mutex-guarded doubly-linked-order LRU (head = MRU) of
//! deep-copied response snapshots keyed `METHOD:path:media`
//! (HEAD normalized to GET by the caller), with an optional
//! background refresh pool (bounded ring queue, per-key dedup)
//! that rebuilds stale entries off-thread via a callback.
//!
//! Rust shape: one `Mutex<State>` + `Condvar` guarding everything
//! (C's single `pthread_mutex_t` + two conds). Snapshots are plain
//! owned structs — `put` clones in, `get` clones out, so no
//! aliasing between threads (C's deep-copy discipline, by type).
//! The refresh callback is a boxed `Fn(&str) -> Option<Snapshot>`
//! invoked WITHOUT the lock held (it may touch SQLite).
//!
//! Zero `unsafe` in this module: the ring is a fixed-capacity
//! `Vec<Option<String>>` with head/tail indices, and the worker
//! loop is a plain `std::thread` + condvar wait.

use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::{SystemTime, UNIX_EPOCH};

/// One cached response snapshot (C `lru_entry_snapshot_t`).
///
/// `None` header fields are preserved (e.g. no Last-Modified on an
/// empty collection). `stored_at` is unix seconds (drives the
/// `Age` header); `max_age_sec` / `swr_sec` mirror the emitted
/// Cache-Control and drive SWR scheduling in the cache
/// interceptor (serve stale + background refresh inside the
/// window). Lookup never expires by age — eviction is
/// capacity-only or mutation invalidation (C parity).
#[derive(Debug, Clone)]
pub struct EntrySnapshot {
    pub content_type: Option<String>,
    pub cache_control: Option<String>,
    pub etag: Option<String>,
    pub last_modified: Option<String>,
    pub vary: Option<String>,
    pub body: Vec<u8>,
    pub stored_at: i64,
    pub max_age_sec: i64,
    pub swr_sec: i64,
}

/// Refresh callback: rebuild a fresh snapshot for a cache key.
/// Runs on worker threads, concurrently with request threads;
/// must be thread-safe and must NOT call back into this cache's
/// get/put (the worker puts the result itself, like C).
pub type RefreshFn = Arc<dyn Fn(&str) -> Option<EntrySnapshot> + Send + Sync>;

struct Node {
    key: String,
    data: EntrySnapshot,
    refreshing: bool,
}

struct State {
    /// MRU-first order (front = most recently used).
    nodes: Vec<Node>,
    capacity: usize,
    /// Ring queue of pending refresh keys (index slots).
    queue: Vec<Option<String>>,
    queue_cap: usize,
    queue_head: usize,
    queue_tail: usize,
    queue_len: usize,
    shutting_down: bool,
    refresh_fn: Option<RefreshFn>,
}

/// Thread-safe bounded LRU cache (C `lru_cache_t`).
pub struct LruCache {
    state: Mutex<State>,
    queue_not_empty: Condvar,
    queue_not_full: Condvar,
    workers: Mutex<Vec<JoinHandle<()>>>,
}

impl LruCache {
    /// Initialize a cache (capacity 0 clamps to 1, C parity).
    pub fn new(capacity: usize) -> LruCache {
        LruCache {
            state: Mutex::new(State {
                nodes: Vec::new(),
                capacity: if capacity == 0 { 1 } else { capacity },
                queue: Vec::new(),
                queue_cap: 0,
                queue_head: 0,
                queue_tail: 0,
                queue_len: 0,
                shutting_down: false,
                refresh_fn: None,
            }),
            queue_not_empty: Condvar::new(),
            queue_not_full: Condvar::new(),
            workers: Mutex::new(Vec::new()),
        }
    }

    /// Current entry count (<= capacity).
    pub fn size(&self) -> usize {
        self.state.lock().unwrap().nodes.len()
    }

    /// Maximum retained entries (>= 1).
    pub fn capacity(&self) -> usize {
        self.state.lock().unwrap().capacity
    }

    /// Insert or replace an entry; promotes it to MRU. On a full
    /// cache the LRU (tail) entry is evicted first. The snapshot
    /// is cloned in (deep copy both ways, C parity).
    pub fn put(&self, key: &str, entry: &EntrySnapshot) {
        let mut st = self.state.lock().unwrap();
        if let Some(pos) = st.nodes.iter().position(|n| n.key == key) {
            let node = st.nodes.remove(pos);
            let node = Node {
                data: entry.clone(),
                ..node
            };
            st.nodes.insert(0, node);
            return;
        }
        if st.nodes.len() >= st.capacity {
            st.nodes.pop(); // evict LRU tail
        }
        st.nodes.insert(
            0,
            Node {
                key: key.to_string(),
                data: entry.clone(),
                refreshing: false,
            },
        );
    }

    /// Look up an entry; promotes it to MRU on a hit and returns a
    /// deep copy (mutating it cannot affect the cache).
    pub fn get(&self, key: &str) -> Option<EntrySnapshot> {
        let mut st = self.state.lock().unwrap();
        let pos = st.nodes.iter().position(|n| n.key == key)?;
        let node = st.nodes.remove(pos);
        let out = node.data.clone();
        st.nodes.insert(0, node);
        Some(out)
    }

    /// Remove every entry whose key starts with `prefix`
    /// (mutation invalidation: `GET:/api/todos`, `HEAD:/api/todos`).
    pub fn invalidate_prefix(&self, prefix: &str) {
        let mut st = self.state.lock().unwrap();
        st.nodes.retain(|n| !n.key.starts_with(prefix));
    }

    /// Start the background SWR refresh pool: `worker_count`
    /// threads consuming keys from a `queue_capacity` ring
    /// (0 -> 64, C parity). Returns false on bad args (0 workers
    /// or a pool already running). Spawning happens outside the
    /// lock so a slow spawn can't stall readers; on partial
    /// failure the started workers are signalled and joined.
    pub fn enable_refresh_pool(
        self: &Arc<LruCache>,
        worker_count: usize,
        queue_capacity: usize,
        refresh_fn: RefreshFn,
    ) -> bool {
        if worker_count == 0 {
            return false;
        }
        {
            let mut st = self.state.lock().unwrap();
            if st.refresh_fn.is_some() {
                return false; // one pool per cache, like C's single enable call in main
            }
            let cap = if queue_capacity == 0 {
                64
            } else {
                queue_capacity
            };
            st.queue = vec![None; cap].into_iter().collect();
            st.queue_cap = cap;
            st.queue_head = 0;
            st.queue_tail = 0;
            st.queue_len = 0;
            st.shutting_down = false;
            st.refresh_fn = Some(refresh_fn);
        }
        let mut handles: Vec<JoinHandle<()>> = Vec::new();
        for _ in 0..worker_count {
            let cache = Arc::clone(self);
            match std::thread::Builder::new()
                .name("lru-refresh".into())
                .spawn(move || refresh_worker_main(cache))
            {
                Ok(h) => handles.push(h),
                Err(_) => {
                    // Signal + join the started subset (C parity).
                    {
                        let mut st = self.state.lock().unwrap();
                        st.shutting_down = true;
                    }
                    self.queue_not_empty.notify_all();
                    for h in handles {
                        let _ = h.join();
                    }
                    let mut st = self.state.lock().unwrap();
                    st.refresh_fn = None;
                    st.queue_cap = 0;
                    st.queue.clear();
                    return false;
                }
            }
        }
        let mut wk = self.workers.lock().unwrap();
        wk.extend(handles);
        true
    }

    /// Enqueue an asynchronous SWR refresh for an existing key.
    /// Non-blocking: false when the pool is disabled, shutting
    /// down, the key is unknown, a refresh is already in flight
    /// (dedup), or the bounded queue is full (C parity).
    pub fn schedule_refresh(&self, key: &str) -> bool {
        let mut st = self.state.lock().unwrap();
        if st.shutting_down || st.refresh_fn.is_none() || st.queue_cap == 0 {
            return false;
        }
        let full_or_busy = st.queue_len >= st.queue_cap;
        let Some(node) = st.nodes.iter_mut().find(|n| n.key == key) else {
            return false;
        };
        if node.refreshing || full_or_busy {
            return false;
        }
        node.refreshing = true;
        let tail = st.queue_tail;
        st.queue[tail] = Some(key.to_string());
        st.queue_tail = (tail + 1) % st.queue_cap;
        st.queue_len += 1;
        drop(st);
        self.queue_not_empty.notify_one();
        true
    }

    /// Stop workers, drain the queue, then free everything
    /// (C `lru_cache_destroy`). Must be called only when no
    /// *client* thread is concurrently using the cache (main
    /// shutdown order: drain+join clients first, then this).
    /// Workers exit only on empty queue during shutdown, so
    /// queued jobs are processed before the join returns.
    pub fn destroy(&self) {
        {
            let mut st = self.state.lock().unwrap();
            st.shutting_down = true;
        }
        self.queue_not_empty.notify_all();
        self.queue_not_full.notify_all();
        let handles: Vec<JoinHandle<()>> = std::mem::take(&mut *self.workers.lock().unwrap());
        for h in handles {
            let _ = h.join();
        }
        let mut st = self.state.lock().unwrap();
        for slot in st.queue.iter_mut() {
            *slot = None;
        }
        st.queue.clear();
        st.queue_cap = 0;
        st.refresh_fn = None;
        st.nodes.clear();
    }
}

impl Drop for LruCache {
    /// Safety net mirroring `lru_cache_destroy` semantics: joining
    /// outside `destroy()` still drains + joins workers so a
    /// forgotten handle never leaks threads past the store's life.
    /// (In-tree, main/tests call `destroy()` explicitly in order.)
    fn drop(&mut self) {
        // Can't call &self methods needing Arc here without care:
        // workers hold Arc<LruCache>, so Drop only runs at refcount
        // zero — no worker can still be running beyond this point.
        // Join stragglers defensively via the handle vec.
        let handles: Vec<JoinHandle<()>> = std::mem::take(&mut *self.workers.lock().unwrap());
        for h in handles {
            let _ = h.join();
        }
    }
}

/// SWR refresh worker loop (C `refresh_worker_main`): dequeue a
/// key, run the callback WITHOUT the lock, `put` the fresh
/// snapshot, then clear `refreshing` if the node still exists.
/// Exits only when shutting down AND the ring is drained.
fn refresh_worker_main(cache: Arc<LruCache>) {
    loop {
        let (key, refresh_fn) = {
            let mut st = cache.state.lock().unwrap();
            while !st.shutting_down && st.queue_len == 0 {
                st = cache.queue_not_empty.wait(st).unwrap();
            }
            if st.shutting_down && st.queue_len == 0 {
                return;
            }
            let head = st.queue_head;
            let key = st.queue[head].take();
            st.queue_head = (head + 1) % st.queue_cap;
            st.queue_len -= 1;
            let refresh_fn = st.refresh_fn.clone();
            drop(st);
            cache.queue_not_full.notify_one();
            (key, refresh_fn)
        };
        let Some(key) = key else { continue };
        let fresh = refresh_fn.as_ref().and_then(|f| f(&key));
        if let Some(fresh) = fresh {
            cache.put(&key, &fresh);
        }
        let mut st = cache.state.lock().unwrap();
        if let Some(node) = st.nodes.iter_mut().find(|n| n.key == key) {
            node.refreshing = false;
        }
    }
}

/// Current unix seconds (C `time(NULL)`), for snapshot `stored_at`.
pub fn now_unix_seconds() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_snap(body: &[u8], etag: Option<&str>) -> EntrySnapshot {
        EntrySnapshot {
            content_type: Some("application/json; charset=utf-8".into()),
            cache_control: Some(
                "public, max-age=0, must-revalidate, stale-while-revalidate=30".into(),
            ),
            etag: etag.map(str::to_string),
            last_modified: Some("Wed, 21 Oct 2015 07:28:00 GMT".into()),
            vary: Some("Accept".into()),
            body: body.to_vec(),
            stored_at: 1445412480,
            max_age_sec: 0,
            swr_sec: 30,
        }
    }

    fn fresh_cb(_key: &str) -> Option<EntrySnapshot> {
        let mut s = make_snap(b"fresh", Some("W/\"new\""));
        s.content_type = Some("text/plain".into());
        s.cache_control = Some("public, max-age=0".into());
        s.stored_at = 1445412600;
        Some(s)
    }

    #[test]
    fn put_get_round_trip_deep_copy_both_ways() {
        let cache = LruCache::new(3);
        assert_eq!(cache.capacity(), 3);
        assert!(cache.get("GET:/api/todos:0").is_none());
        let mut body = b"{\"items\":[]}".to_vec();
        let mut etag = "W/\"aaaa\"".to_string();
        let snap = EntrySnapshot {
            body: body.clone(),
            etag: Some(etag.clone()),
            ..make_snap(&[], None)
        };
        cache.put("GET:/api/todos:0", &snap);
        body[2] = b'X';
        etag.replace_range(3..4, "z");
        let out = cache.get("GET:/api/todos:0").expect("hit");
        assert_eq!(out.body, b"{\"items\":[]}", "stored body is a copy");
        assert_eq!(out.etag.as_deref(), Some("W/\"aaaa\""));
        assert_eq!(out.vary.as_deref(), Some("Accept"));
        assert_eq!(out.stored_at, 1445412480);
        assert_eq!(out.swr_sec, 30);
        // Mutating the handed-out copy must not affect the cache.
        let mut out2 = out.clone();
        out2.body[2] = b'Y';
        let again = cache.get("GET:/api/todos:0").unwrap();
        assert_eq!(again.body, b"{\"items\":[]}");
    }

    #[test]
    fn replace_keeps_size_and_promotes() {
        let cache = LruCache::new(3);
        cache.put("GET:/api/todos:0", &make_snap(b"v1", None));
        cache.put(
            "GET:/api/todos:0",
            &make_snap(b"v2-body", Some("W/\"bbbb\"")),
        );
        assert_eq!(cache.size(), 1);
        let out = cache.get("GET:/api/todos:0").unwrap();
        assert_eq!(out.body, b"v2-body");
    }

    #[test]
    fn lru_eviction_promotion_and_prefix_invalidation() {
        let cache = LruCache::new(3);
        let s = make_snap(b"x", None);
        cache.put("GET:/api/todos:0", &make_snap(b"list", None));
        cache.put("GET:/api/todos/1:0", &s);
        cache.put("GET:/api/todos/2:0", &s);
        assert_eq!(cache.size(), 3);
        // Touch the LRU candidate (list) -> /1 becomes LRU.
        assert!(cache.get("GET:/api/todos:0").is_some());
        cache.put("GET:/api/todos/3:0", &s);
        assert_eq!(cache.size(), 3);
        assert!(cache.get("GET:/api/todos/1:0").is_none(), "LRU evicted");
        assert!(cache.get("GET:/api/todos:0").is_some(), "touched survives");
        assert!(cache.get("GET:/api/todos/3:0").is_some());
        // Prefix invalidation drops matches, keeps others.
        cache.put("GET:/other:0", &s);
        cache.invalidate_prefix("GET:/api/todos");
        assert_eq!(cache.size(), 1);
        assert!(cache.get("GET:/other:0").is_some());
        // Capacity 0 clamps to 1 (C parity).
        let c1 = LruCache::new(0);
        assert_eq!(c1.capacity(), 1);
    }

    #[test]
    fn swr_pool_dedup_async_rebuild_and_destroy() {
        let cache = Arc::new(LruCache::new(8));
        cache.put("GET:/k:0", &make_snap(b"stale", Some("W/\"old\"")));
        assert!(!cache.schedule_refresh("GET:/k:0"), "no pool -> false");
        assert!(
            !cache.enable_refresh_pool(0, 4, Arc::new(fresh_cb)),
            "0 workers rejected"
        );
        assert!(
            cache.enable_refresh_pool(1, 4, Arc::new(fresh_cb)),
            "pool enabled"
        );
        assert!(
            !cache.enable_refresh_pool(1, 4, Arc::new(fresh_cb)),
            "double enable refused"
        );
        assert!(cache.schedule_refresh("GET:/k:0"), "queues refresh");
        assert!(!cache.schedule_refresh("GET:/k:0"), "duplicate deduped");
        assert!(!cache.schedule_refresh("GET:/missing:0"), "unknown key");
        // Wait (bounded) for the worker to rebuild off-thread.
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(5);
        let mut refreshed = false;
        while std::time::Instant::now() < deadline {
            if let Some(out) = cache.get("GET:/k:0")
                && out.body == b"fresh"
            {
                refreshed = true;
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(20));
        }
        assert!(refreshed, "worker refreshed entry off-thread");
        // Flag cleared: a second schedule succeeds.
        assert!(
            cache.schedule_refresh("GET:/k:0"),
            "reschedule after refresh"
        );
        std::thread::sleep(std::time::Duration::from_millis(100));
        cache.destroy();
        assert_eq!(cache.size(), 0, "destroy empties + joins");
    }

    #[test]
    fn swr_bounded_queue_refuses_overflow() {
        use std::sync::atomic::{AtomicBool, Ordering};
        let cache = Arc::new(LruCache::new(16));
        let s = make_snap(b"v", None);
        cache.put("GET:/a:0", &s);
        cache.put("GET:/b:0", &s);
        cache.put("GET:/c:0", &s);
        // Barrier callback: `a` is dequeued and the single worker
        // blocks inside the callback, so the ring fills
        // deterministically (b, c) and the next schedule refuses.
        let entered = Arc::new(AtomicBool::new(false));
        let release = Arc::new(AtomicBool::new(false));
        let (entered_cb, release_cb) = (Arc::clone(&entered), Arc::clone(&release));
        let slow: RefreshFn = Arc::new(move |key: &str| {
            entered_cb.store(true, Ordering::SeqCst);
            let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
            while !release_cb.load(Ordering::SeqCst) && std::time::Instant::now() < deadline {
                std::thread::sleep(std::time::Duration::from_millis(1));
            }
            fresh_cb(key)
        });
        assert!(cache.enable_refresh_pool(1, 2, slow));
        assert!(cache.schedule_refresh("GET:/a:0"), "a queued");
        // Wait until the worker has dequeued `a` and is inside the
        // callback (ring empty again, worker busy).
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(5);
        while !entered.load(Ordering::SeqCst) {
            assert!(
                std::time::Instant::now() < deadline,
                "worker never entered callback"
            );
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        assert!(cache.schedule_refresh("GET:/b:0"), "b queued (1/2)");
        assert!(cache.schedule_refresh("GET:/c:0"), "c queued (2/2)");
        assert!(
            !cache.schedule_refresh("GET:/c:0"),
            "dup while queued refused"
        );
        cache.put("GET:/d:0", &s);
        assert!(!cache.schedule_refresh("GET:/d:0"), "queue full -> refused");
        release.store(true, Ordering::SeqCst);
        cache.destroy(); // joins worker; queued jobs drain
        assert_eq!(cache.size(), 0);
    }
}
