# Example commands & usage

[← Back to README](../README.md)

Runnable demos first, then minimal embedding patterns (arena, general heap, threads) mirroring `src/business/demo.c`.

---

## 1. CLI demos

```sh
$ ./build/allocator
arena demo — chain built in one arena (offset=126/65536):
  node value=40 text=delta
  node value=30 text=gamma
  node value=20 text=beta
  node value=10 text=alpha
after arena_reset: offset=16, first alloc at buffer start: yes
  nums[0]=42
heap demo — calloc zeroed: yes
heap demo — realloc grew preserved a[9]=81 (canary ok)
heap demo — stats: live_blocks=0 free_bytes=0 quarantined=0 double_frees=0 corruptions=0 overflows=0
threads demo — hand-off block after owner exit: allocated on worker, freed on main (canary ok)
threads demo — main heap: live_blocks=0 quarantined_frees=0 double=0 corrupt=0 overflow=0 stale=0 stray=0

$ ./build/allocator arena     # just the bump arena
$ ./build/allocator heap      # just the mem_* heap demo
$ ./build/allocator threads   # thread churn + cross-thread hand-off
$ ./build/allocator --help    # usage
$ ./build/allocator bogus; echo $?   # → 1 (usage error)
```

Output is deterministic across runs (the integration suite byte-compares consecutive full runs).

## 2. Arena: request-scoped scratch

```c
#include "allocator.h"

Arena arena;
if (arena_init(&arena, 64 * 1024) != 0) { /* handle OOM */ }

Node *root = arena_alloc(&arena, sizeof(Node));       // aligned bump
char *text = arena_alloc(&arena, strlen(input) + 1);  // string pool
/* ... use freely; NO per-object free exists ... */
arena_reset(&arena);          // next request: offset back to 0, O(1)
arena_destroy(&arena);        // munmaps (owned) / no-op (user buffer)
```

Caller-buffer variant (e.g. a stack array or a fixed arena inside a larger slab): `arena_init_from_buffer(&arena, buf, sizeof buf)` — destroy never munmaps the caller's memory.

## 3. General heap: malloc/calloc/realloc/free

```c
#include "allocator.h"

int *a = mem_malloc(10 * sizeof(int));          // file/line captured
unsigned char *b = mem_calloc(64, 1);           // zero-filled, overflow-checked
if (!a || !b) { /* handle OOM */ }

a = mem_realloc(a, 32 * sizeof(int));           // content preserved
if (mem_check_canary(a)) { /* healthy */ }      // debug guard check

mem_free(b);
mem_free(a);                                     // coalescing happens here

AllocStats st = mem_heap_stats_current_thread();
printf("live=%zu quarantined=%zu double=%zu corrupt=%zu over=%zu "
       "stale=%zu stray=%zu\n",
       st.live_blocks, st.quarantined_frees, st.double_frees_caught,
       st.corruptions_caught, st.overflows_caught,
       st.stale_gen_rejects, st.stray_ptr_rejects);
```

Semantics mirror libc: `mem_malloc(0)` → NULL; `mem_free(NULL)` → no-op; `mem_realloc(NULL, n)` → malloc; `mem_realloc(p, 0)` → free + NULL; failed realloc grow leaves the original block valid. Unlike libc, every misuse (double free, wild pointer, overflow past the request) is a counted, logged reject — see [00 · Architecture](./00-architecture.md) §6.

## 4. Threads: hand-off across lifetimes

```c
/* worker allocates, publishes, EXITS (destructor keeps slab mapped) */
void *worker(void *arg) {
    char *msg = mem_malloc(64);
    snprintf(msg, 64, "allocated on worker, freed on main");
    publish(msg);            /* mutex/cond hand-off */
    return NULL;             /* no destroy call needed */
}

/* main, after pthread_join (owner gone): */
mem_free(msg);               /* quarantine → drain → slab unmapped */
```

No global registry ceremony: the slab-range registry + generations route the free to the (exited) owner's heap safely. Workers that stay alive drain remote frees on their next allocation/stats call (or call `mem_heap_drain_quarantine()` explicitly).

## 5. Guard trip tour (what the diagnostics look like)

Deliberate misuse in a debug build prints one line each and keeps running:

```text
$ ./build/test_canaries
[CANARY GUARD] Buffer overflow at tests/test_canaries.c:76 (alloc tests/test_canaries.c:73, req=16)
[ALLOC GUARD] Header corruption at tests/test_canaries.c:95 (magic=0xbad0bad0, ptr=0x...)
test_canaries: 12 checks, 0 failed
```

`[SLAB GUARD]` = stray pointer rejected pre-dereference; `[ABA GUARD]` = stale generation; `[ALLOC GUARD]` = double free or corruption. All counters surface via `AllocStats`.
