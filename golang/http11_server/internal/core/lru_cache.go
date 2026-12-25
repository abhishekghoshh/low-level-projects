package core

import (
	"strings"
	"sync"
)

// This file is the thread-safe bounded LRU response cache plus its
// background stale-while-revalidate (SWR) refresh pool: the Go
// translation of C src/core/lru_cache.c + include/lru_cache.h.
//
// C parity notes:
//   - Bounded (default capacity 256 in interceptors' cache_lru_init),
//     mutex-guarded doubly-linked list, head = most-recently-used,
//     tail = least-recently-used. Get/Put promote to head; Put on a
//     full cache evicts the tail. Linear key search is deliberate in
//     C (no hashing dependency at N<=256); Go keeps the linear scan
//     over the linked list for identical eviction order.
//   - Snapshots are DEEP-COPIED on both Put and Get (C copy_snapshot_fields
//     under the lock), so a snapshot handed out (or stored) can never
//     alias the caller's memory. Strings are immutable in Go, so only
//     the Body bytes need an explicit copy (cloneSnapshot).
//   - Lookup never expires an entry by age: eviction is capacity-only
//     or mutation-driven (InvalidatePrefix). Freshness (Age/SWR
//     windows) is the caller's policy, driven by StoredAt/MaxAgeSec/
//     SwrSec in the snapshot.
//   - The SWR pool is a bounded FIFO ring (default 64 deep) + worker
//     goroutines (default 4). ScheduleRefresh is strictly
//     non-blocking: false when the pool is disabled, shutting down,
//     the key is unknown, a refresh is already in flight for it
//     (per-node `refreshing` dedup flag), or the queue is full.
//     Workers run the refresh callback OFF-LOCK, Put the fresh
//     snapshot, then clear the flag. Destroy signals shutdown,
//     drains queued jobs (workers exit only on empty queue during
//     shutdown), joins every worker, then frees all state.
//
// Keys are built by the cache interceptor as "METHOD:path:media"
// (HEAD normalized to GET; media is the negotiated representation).
// This package is domain-free: it stores opaque snapshots and knows
// nothing about todos or HTTP semantics beyond the field set, exactly
// like the C module.

// Snapshot is one cached response (C lru_entry_snapshot_t): the
// stored representation headers + body plus the freshness metadata
// the SWR policy needs. Empty string fields mean "absent" (C NULL):
// e.g. LastModified=="" on an empty collection. Body may be empty.
type Snapshot struct {
	ContentType  string // e.g. "application/json; charset=utf-8"
	CacheControl string // emitted Cache-Control value
	ETag         string // weak validator, e.g. `W/"0123..."`
	LastModified string // IMF-fixdate, "" if none
	Vary         string // e.g. "Accept"
	Body         []byte // exact body bytes (may be empty)

	StoredAt  int64 // unix seconds when stored (Age basis)
	MaxAgeSec int   // max-age from the emitted Cache-Control
	SwrSec    int   // stale-while-revalidate window in seconds
}

// RefreshFn rebuilds a fresh snapshot for a cache key on a worker
// goroutine (C lru_cache_refresh_fn). It must be thread-safe (it runs
// concurrently with request threads) and must NOT call back into the
// same cache's Put/Get (the worker puts the result itself). Returning
// ok=false leaves the stale entry served and merely clears its
// refreshing flag.
type RefreshFn func(key string) (Snapshot, bool)

// cloneSnapshot deep-copies snap (Body bytes copied; strings are
// immutable in Go) — C copy_snapshot_fields.
func cloneSnapshot(s Snapshot) Snapshot {
	if s.Body != nil {
		cp := make([]byte, len(s.Body))
		copy(cp, s.Body)
		s.Body = cp
	}
	return s
}

// lruNode is one doubly-linked list node (head=MRU, tail=LRU).
// refreshing is the per-node SWR dedup flag: set under lock by
// ScheduleRefresh, cleared by the worker after the callback returns.
type lruNode struct {
	key        string
	snap       Snapshot
	refreshing bool
	prev       *lruNode // newer neighbor toward head
	next       *lruNode // older neighbor toward tail
}

// DefaultCacheCapacity is the process-wide cache bound used by the
// cache interceptor (C cache_lru_init capacity 256).
const DefaultCacheCapacity = 256

// DefaultRefreshQueueCapacity is the SWR ring depth when
// EnableRefreshPool is given 0 (C queue_capacity 0 -> 64).
const DefaultRefreshQueueCapacity = 64

// Cache is a thread-safe bounded LRU of response snapshots with an
// optional background SWR refresh pool (C lru_cache_t). Every public
// method takes mu for its whole critical section — including the
// deep copies — so a snapshot can never be mutated under a caller.
type Cache struct {
	mu sync.Mutex

	capacity int
	size     int
	head     *lruNode // most-recently-used
	tail     *lruNode // least-recently-used
	nodes    map[string]*lruNode

	notEmpty     *sync.Cond // signalled on enqueue / shutdown (mu-bound)
	notFull      *sync.Cond // signalled on dequeue (informational)
	shuttingDown bool
	destroyed    bool

	refreshFn RefreshFn
	queue     []string // ring buffer of pending keys (nil = pool disabled)
	queueCap  int
	queueHead int // dequeue index
	queueTail int // enqueue index
	queueLen  int

	workers sync.WaitGroup
}

// NewCache creates an empty cache holding at most capacity entries
// (capacity <= 0 clamps to 1, C lru_cache_init).
func NewCache(capacity int) *Cache {
	if capacity <= 0 {
		capacity = 1
	}
	c := &Cache{
		capacity: capacity,
		nodes:    make(map[string]*lruNode),
	}
	c.notEmpty = sync.NewCond(&c.mu)
	c.notFull = sync.NewCond(&c.mu)
	return c
}

// Capacity returns the maximum retained entries.
func (c *Cache) Capacity() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.capacity
}

// Size returns the current entry count (<= Capacity).
func (c *Cache) Size() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.size
}

// detachLocked unlinks n from the list (caller holds mu; C detach_node).
func (c *Cache) detachLocked(n *lruNode) {
	if n.prev != nil {
		n.prev.next = n.next
	} else {
		c.head = n.next
	}
	if n.next != nil {
		n.next.prev = n.prev
	} else {
		c.tail = n.prev
	}
	n.prev, n.next = nil, nil
}

// pushFrontLocked links n at the head (caller holds mu; C push_front).
func (c *Cache) pushFrontLocked(n *lruNode) {
	n.prev = nil
	n.next = c.head
	if c.head != nil {
		c.head.prev = n
	}
	c.head = n
	if c.tail == nil {
		c.tail = n
	}
}

// Put inserts or replaces an entry and promotes it to MRU (C
// lru_cache_put). The snapshot is deep-copied in. On a full cache the
// LRU (tail) entry is evicted first. No-op after Destroy.
func (c *Cache) Put(key string, snap Snapshot) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.destroyed {
		return
	}
	if existing, ok := c.nodes[key]; ok {
		existing.snap = cloneSnapshot(snap)
		c.detachLocked(existing)
		c.pushFrontLocked(existing)
		return
	}
	if c.size >= c.capacity && c.tail != nil {
		evict := c.tail
		c.detachLocked(evict)
		delete(c.nodes, evict.key)
		c.size--
	}
	n := &lruNode{key: key, snap: cloneSnapshot(snap)}
	c.pushFrontLocked(n)
	c.nodes[key] = n
	c.size++
}

// Get looks up key, promotes it to MRU on a hit, and returns a
// deep-copy snapshot (C lru_cache_get). The second result is false on
// a miss (or after Destroy); lookup never expires by age.
func (c *Cache) Get(key string) (Snapshot, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.destroyed {
		return Snapshot{}, false
	}
	n, ok := c.nodes[key]
	if !ok {
		return Snapshot{}, false
	}
	out := cloneSnapshot(n.snap)
	c.detachLocked(n)
	c.pushFrontLocked(n)
	return out, true
}

// InvalidatePrefix removes every entry whose key starts with prefix
// (C lru_cache_invalidate_prefix) — the write-invalidation path: the
// cache interceptor drops "GET:/api/todos" and "HEAD:/api/todos"
// before dispatching any /api/ mutation.
func (c *Cache) InvalidatePrefix(prefix string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.destroyed || prefix == "" {
		return
	}
	for cur := c.head; cur != nil; {
		next := cur.next
		if strings.HasPrefix(cur.key, prefix) {
			c.detachLocked(cur)
			delete(c.nodes, cur.key)
			c.size--
		}
		cur = next
	}
}

// EnableRefreshPool starts the background SWR refresh pool: worker
// goroutines consuming keys from a bounded FIFO ring (C
// lru_cache_enable_refresh_pool). queueCapacity 0 defaults to 64.
// Intended to be called once, right after NewCache, before serving.
// Returns false on bad args (nil callback, no workers) or when a
// pool is already enabled. Go goroutine creation cannot fail the way
// pthread_create can, so once the arguments pass the pool is up.
func (c *Cache) EnableRefreshPool(workerCount, queueCapacity int, fn RefreshFn) bool {
	if fn == nil || workerCount <= 0 {
		return false
	}
	if queueCapacity <= 0 {
		queueCapacity = DefaultRefreshQueueCapacity
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.destroyed || c.refreshFn != nil {
		return false
	}
	c.queue = make([]string, queueCapacity)
	c.queueCap = queueCapacity
	c.refreshFn = fn
	c.shuttingDown = false
	for i := 0; i < workerCount; i++ {
		c.workers.Add(1)
		go c.refreshWorker()
	}
	return true
}

// ScheduleRefresh enqueues an asynchronous SWR refresh for an
// existing key (C lru_cache_schedule_refresh). Non-blocking: false
// when the pool is disabled, shutting down, the key is unknown, a
// refresh is already in flight for it (dedup), or the bounded queue
// is full. On success a worker invokes RefreshFn off-lock and puts
// the fresh snapshot (the node's refreshing flag survives the Put
// until the worker clears it under lock).
func (c *Cache) ScheduleRefresh(key string) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.destroyed || c.shuttingDown || c.refreshFn == nil || c.queueCap == 0 {
		return false
	}
	n, ok := c.nodes[key]
	if !ok || n.refreshing || c.queueLen >= c.queueCap {
		return false
	}
	n.refreshing = true
	c.queue[c.queueTail] = key
	c.queueTail = (c.queueTail + 1) % c.queueCap
	c.queueLen++
	c.notEmpty.Signal()
	return true
}

// refreshWorker is the SWR loop (C refresh_worker_main): wait for
// jobs (exit only when shutting down AND the ring is drained, so
// Destroy's join lets queued jobs complete), run the callback
// WITHOUT the lock, Put the fresh snapshot, clear the flag.
func (c *Cache) refreshWorker() {
	defer c.workers.Done()
	for {
		c.mu.Lock()
		for !c.shuttingDown && c.queueLen == 0 {
			c.notEmpty.Wait()
		}
		if c.shuttingDown && c.queueLen == 0 {
			c.mu.Unlock()
			return
		}
		key := c.queue[c.queueHead]
		c.queue[c.queueHead] = ""
		c.queueHead = (c.queueHead + 1) % c.queueCap
		c.queueLen--
		c.notFull.Signal()
		fn := c.refreshFn
		c.mu.Unlock()

		if fn != nil && key != "" {
			if fresh, ok := fn(key); ok {
				c.Put(key, fresh)
			}
		}

		c.mu.Lock()
		if n, ok := c.nodes[key]; ok {
			n.refreshing = false
		}
		c.mu.Unlock()
	}
}

// Destroy stops the workers (draining queued jobs first), joins them,
// and frees every node (C lru_cache_destroy). Idempotent. Must be
// called only when no client goroutine is concurrently using the
// cache (in this server: after the server drain+join); workers are
// joined here. Safe without a pool.
func (c *Cache) Destroy() {
	c.mu.Lock()
	if c.destroyed {
		c.mu.Unlock()
		return
	}
	c.destroyed = true
	c.shuttingDown = true
	c.notEmpty.Broadcast()
	c.notFull.Broadcast()
	c.mu.Unlock()

	c.workers.Wait() // queued jobs drain first; workers exit on empty ring

	c.mu.Lock()
	c.nodes = make(map[string]*lruNode)
	c.head, c.tail = nil, nil
	c.size = 0
	c.queue, c.queueCap = nil, 0
	c.queueHead, c.queueTail, c.queueLen = 0, 0, 0
	c.refreshFn = nil
	c.mu.Unlock()
}
