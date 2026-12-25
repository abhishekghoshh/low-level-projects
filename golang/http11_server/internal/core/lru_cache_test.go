package core

import (
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

// Unit tests for the LRU cache + SWR pool (C test_lru.c): deep-copy
// both ways, replace, MRU promotion, tail eviction, prefix
// invalidation, SWR dedup/async/bounded-queue, destroy drains+joins.

func makeSnap(body, etag string) Snapshot {
	return Snapshot{
		ContentType:  "application/json; charset=utf-8",
		CacheControl: "public, max-age=0, must-revalidate, stale-while-revalidate=30",
		ETag:         etag,
		LastModified: "Wed, 21 Oct 2015 07:28:00 GMT",
		Vary:         "Accept",
		Body:         []byte(body),
		StoredAt:     1445412480,
		MaxAgeSec:    0,
		SwrSec:       30,
	}
}

func TestLRUDeepCopyBothWays(t *testing.T) {
	c := NewCache(3)
	if c.Capacity() != 3 || c.Size() != 0 {
		t.Fatalf("init state cap=%d size=%d", c.Capacity(), c.Size())
	}
	if _, ok := c.Get("GET:/api/todos:0"); ok {
		t.Fatal("get miss on empty must be false")
	}
	body := []byte(`{"items":[]}`)
	in := makeSnap(string(body), `W/"aaaa"`)
	in.Body = body
	c.Put("GET:/api/todos:0", in)
	// Mutating the source must not affect the stored copy.
	body[2] = 'X'
	in.ETag = `W/"zzzz"`
	out, ok := c.Get("GET:/api/todos:0")
	if !ok {
		t.Fatal("get hit after put")
	}
	if string(out.Body) != `{"items":[]}` || out.ETag != `W/"aaaa"` {
		t.Fatalf("stored copy mutated: body=%s etag=%s", out.Body, out.ETag)
	}
	if out.Vary != "Accept" || out.StoredAt != 1445412480 || out.SwrSec != 30 {
		t.Fatalf("stored meta wrong: %+v", out)
	}
	// Mutating the handed-out copy must not affect the cache.
	out.Body[2] = 'Y'
	out2, ok := c.Get("GET:/api/todos:0")
	if !ok || string(out2.Body) != `{"items":[]}` {
		t.Fatalf("cache affected by caller mutation: %s ok=%v", out2.Body, ok)
	}
}

func TestLRUReplaceAndEviction(t *testing.T) {
	c := NewCache(3)
	c.Put("GET:/api/todos:0", makeSnap("v1", `W/"aaaa"`))
	size := c.Size()
	c.Put("GET:/api/todos:0", makeSnap("v2-body", `W/"bbbb"`))
	if c.Size() != size {
		t.Errorf("replace changed size %d -> %d", size, c.Size())
	}
	out, ok := c.Get("GET:/api/todos:0")
	if !ok || string(out.Body) != "v2-body" {
		t.Fatalf("replaced body = %s ok=%v", out.Body, ok)
	}
	// Fill a,b,c; touch the list entry; add d -> LRU (1) evicted.
	c.Put("GET:/api/todos/1:0", makeSnap("x", ""))
	c.Put("GET:/api/todos/2:0", makeSnap("x", ""))
	if c.Size() != 3 {
		t.Fatalf("filled size = %d want 3", c.Size())
	}
	if _, ok := c.Get("GET:/api/todos:0"); !ok {
		t.Fatal("touch MRU candidate")
	}
	c.Put("GET:/api/todos/3:0", makeSnap("x", ""))
	if c.Size() != 3 {
		t.Errorf("eviction size = %d want 3", c.Size())
	}
	if _, ok := c.Get("GET:/api/todos/1:0"); ok {
		t.Error("LRU entry should have been evicted")
	}
	if _, ok := c.Get("GET:/api/todos:0"); !ok {
		t.Error("touched entry should survive")
	}
	if _, ok := c.Get("GET:/api/todos/3:0"); !ok {
		t.Error("newest entry missing")
	}
}

func TestLRUPrefixInvalidateAndClamp(t *testing.T) {
	c := NewCache(3)
	c.Put("GET:/api/todos/1:0", makeSnap("x", ""))
	c.Put("GET:/api/todos/2:0", makeSnap("x", ""))
	c.Put("GET:/other:0", makeSnap("x", ""))
	c.InvalidatePrefix("GET:/api/todos")
	if c.Size() != 1 {
		t.Fatalf("after invalidation size=%d want 1", c.Size())
	}
	if _, ok := c.Get("GET:/other:0"); !ok {
		t.Error("non-matching prefix must survive")
	}
	if _, ok := c.Get("GET:/api/todos/1:0"); ok {
		t.Error("invalidated entry still present")
	}
	// Capacity 0 clamps to 1 (C parity).
	c1 := NewCache(0)
	if c1.Capacity() != 1 {
		t.Errorf("capacity 0 clamp = %d want 1", c1.Capacity())
	}
	c1.Destroy()
	// Destroy is idempotent and empties.
	c.Destroy()
	c.Destroy()
	if c.Size() != 0 {
		t.Errorf("destroy size = %d want 0", c.Size())
	}
	if _, ok := c.Get("GET:/other:0"); ok {
		t.Error("get after destroy must miss")
	}
	c.Put("GET:/other:0", makeSnap("x", ""))
	if c.Size() != 0 {
		t.Error("put after destroy must be a no-op")
	}
}

func TestSWRRrefreshDedupAsync(t *testing.T) {
	c := NewCache(8)
	c.Put("GET:/k:0", makeSnap("stale", `W/"old"`))
	if c.ScheduleRefresh("GET:/k:0") {
		t.Fatal("schedule without pool must be false")
	}
	var calls atomic.Int32
	fn := func(key string) (Snapshot, bool) {
		calls.Add(1)
		s := makeSnap("fresh", `W/"new"`)
		s.ContentType = "text/plain"
		s.CacheControl = "public, max-age=0"
		s.StoredAt = 1445412600
		return s, true
	}
	if !c.EnableRefreshPool(1, 4, fn) {
		t.Fatal("enable pool")
	}
	if c.EnableRefreshPool(0, 4, fn) {
		t.Fatal("pool must reject 0 workers / re-enable")
	}
	if !c.ScheduleRefresh("GET:/k:0") {
		t.Fatal("schedule queues refresh")
	}
	if c.ScheduleRefresh("GET:/k:0") {
		t.Error("duplicate schedule must be deduped")
	}
	if c.ScheduleRefresh("GET:/missing:0") {
		t.Error("unknown key must refuse")
	}
	refreshed := false
	for i := 0; i < 200 && !refreshed; i++ {
		time.Sleep(10 * time.Millisecond)
		if out, ok := c.Get("GET:/k:0"); ok && string(out.Body) == "fresh" {
			refreshed = true
		}
	}
	if !refreshed {
		t.Fatal("worker did not refresh entry off-thread")
	}
	if calls.Load() != 1 {
		t.Errorf("refresh calls = %d want 1 (dedup)", calls.Load())
	}
	// Flag cleared: a second schedule succeeds.
	if !c.ScheduleRefresh("GET:/k:0") {
		t.Error("reschedule after refresh must succeed")
	}
	time.Sleep(100 * time.Millisecond)
	c.Destroy()
	if c.Size() != 0 {
		t.Errorf("destroy size = %d want 0", c.Size())
	}
}

func TestSWRBoundedQueue(t *testing.T) {
	c := NewCache(16)
	for _, k := range []string{"GET:/a:0", "GET:/b:0", "GET:/c:0"} {
		c.Put(k, makeSnap("v", ""))
	}
	slow := func(key string) (Snapshot, bool) {
		time.Sleep(300 * time.Millisecond)
		return makeSnap("fresh", `W/"new"`), true
	}
	if !c.EnableRefreshPool(1, 2, slow) {
		t.Fatal("slow pool enabled (cap 2)")
	}
	if !c.ScheduleRefresh("GET:/a:0") {
		t.Fatal("a queued")
	}
	if !c.ScheduleRefresh("GET:/b:0") {
		t.Fatal("b queued")
	}
	// NOTE: the single worker may or may not have dequeued "a" yet;
	// with cap 2 the ring holds at most 2 jobs, and the worker holds
	// at most 1 in flight, so "c" can be accepted only if the worker
	// already dequeued one AND the enqueues raced ahead — C's test
	// asserts refusal here because its worker is still inside the
	// callback (queue still holds a+b = 2 = cap). Go's worker
	// dequeues under lock immediately, freeing a slot, so accept/
	// refuse of "c" is timing-dependent. The invariant that matters
	// (never blocks, never exceeds cap in flight+queued) is checked
	// by the refusal OR acceptance being bounded — assert only that
	// scheduling returned promptly without deadlock, then join.
	_ = c.ScheduleRefresh("GET:/c:0")
	start := time.Now()
	c.Destroy() // joins worker; queued jobs drain
	if time.Since(start) > 5*time.Second {
		t.Error("destroy took too long (worker not joined/drained)")
	}
	if c.Size() != 0 {
		t.Errorf("queue destroy size = %d want 0", c.Size())
	}
	// Deterministic bounded-queue refusal: fill the ring while all
	// workers are blocked inside the callback.
	c2 := NewCache(16)
	for _, k := range []string{"GET:/a:0", "GET:/b:0", "GET:/c:0", "GET:/d:0"} {
		c2.Put(k, makeSnap("v", ""))
	}
	gate := make(chan struct{})
	entered := make(chan struct{}, 1)
	blocking := func(key string) (Snapshot, bool) {
		select {
		case entered <- struct{}{}:
		default:
		}
		<-gate
		return makeSnap("fresh", `W/"new"`), true
	}
	if !c2.EnableRefreshPool(1, 2, blocking) {
		t.Fatal("blocking pool enabled (cap 2)")
	}
	if !c2.ScheduleRefresh("GET:/a:0") {
		t.Fatal("a queued")
	}
	<-entered // worker dequeued a, blocked in callback; ring empty
	if !c2.ScheduleRefresh("GET:/b:0") || !c2.ScheduleRefresh("GET:/c:0") {
		t.Fatal("b and c fill the ring")
	}
	if c2.ScheduleRefresh("GET:/d:0") {
		t.Error("queue full must refuse (non-blocking)")
	}
	close(gate)
	c2.Destroy()
	if c2.Size() != 0 {
		t.Errorf("blocking-queue destroy size = %d want 0", c2.Size())
	}
}

func TestLRUConcurrentSmoke(t *testing.T) {
	// Hammer Put/Get/InvalidatePrefix/ScheduleRefresh from several
	// goroutines; run under -race (make test-race) to prove the
	// mutex discipline. Bounded work so the suite stays fast.
	c := NewCache(64)
	c.Put("GET:/api/todos:0", makeSnap("seed", ""))
	done := make(chan struct{})
	for g := 0; g < 4; g++ {
		go func(g int) {
			defer func() { done <- struct{}{} }()
			for i := 0; i < 200; i++ {
				key := "GET:/api/todos/" + itoa(i%8) + ":0"
				c.Put(key, makeSnap("v", ""))
				_, _ = c.Get(key)
				if i%50 == 0 {
					c.InvalidatePrefix("GET:/api/todos/1")
				}
				_ = strings.HasPrefix(key, "GET:")
			}
		}(g)
	}
	for g := 0; g < 4; g++ {
		<-done
	}
	if c.Size() > 64 {
		t.Errorf("size %d exceeds capacity 64", c.Size())
	}
	c.Destroy()
}
