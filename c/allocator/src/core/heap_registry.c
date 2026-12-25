/*
 * heap_registry.c — Global heap registry, per-thread heap lifecycle.
 *
 * Every ThreadHeap is mmap'ed (one page) and linked into a global
 * registry under g_registry_lock. The registry answers one question
 * safely: "is this heap pointer still the heap it claims to be, with
 * the generation stamped in the block header?" — the ABA guard for
 * cross-thread frees.
 *
 * Thread exit is handled by a pthread_key_t destructor registered
 * once via pthread_once: it marks the heap exited, drains any
 * quarantined remote frees, unmaps fully-free slabs, and drops the
 * owner reference. Slabs still holding live blocks stay mapped
 * (refcount) until the last remote free releases them, so freeing a
 * pointer after its allocating thread exited can never dereference
 * a destroyed heap.
 *
 * Heap metadata lives in mmap, not in a static _Thread_local struct,
 * precisely so it can outlive its thread: a _Thread_local object
 * vanishes at thread exit while remote blocks may still reference it.
 */

#include "alloc_internal.h"

/** Guards both registries (heaps + slab ranges). See alloc_internal.h. */
pthread_mutex_t g_registry_lock = PTHREAD_MUTEX_INITIALIZER;

/** Head of the live ThreadHeap list (registry_next links). */
ThreadHeap *g_registry_head = NULL;

/** Head of the live SlabRange list (next links). */
SlabRange *g_slab_registry_head = NULL;

/** Monotonic heap generation source (never reuses a value). */
_Atomic uint64_t g_next_heap_gen = 1;

/** ABA rejects with no chargeable heap (acquire failures). */
_Atomic size_t g_global_stale_gen_rejects = 0;

/** Stray-pointer rejects (charged globally: no owner exists). */
_Atomic size_t g_global_stray_ptr_rejects = 0;

/** One-time key creation guard. */
static pthread_once_t g_key_once = PTHREAD_ONCE_INIT;

/** pthread_key whose value is the thread's ThreadHeap*. */
static pthread_key_t g_heap_key;

/** Current thread's heap (NULL until first mem_* call on this thread). */
static _Thread_local ThreadHeap *tl_heap_ptr = NULL;

/**
 * @brief Thread-exit destructor for a ThreadHeap (pthread_key callback).
 *
 * Runs on the exiting thread: mark exited, drain the quarantine,
 * unmap fully-free slabs (live slabs stay refcounted for late remote
 * frees), then release the owner reference — which may finally
 * unregister + unmap the heap object itself. POSIX may invoke key
 * destructors repeatedly (up to PTHREAD_DESTRUCTOR_ITERATIONS); the
 * initialized/exited guards make re-entry a no-op.
 *
 * @param arg ThreadHeap pointer from pthread_setspecific (may be NULL).
 */
static void thread_heap_destructor(void *arg) {
    ThreadHeap *heap = (ThreadHeap *)arg;
    if (!heap || !heap->initialized) {
        return;
    }
    uint64_t gen = heap->heap_gen;
    ThreadHeap *locked = alloc_acquire_registered_heap(heap, gen,
                                                       __FILE__, __LINE__);
    if (!locked) {
        return;
    }
    locked->exited = 1;
    alloc_drain_quarantine_locked(locked);
    /* Only fully-free slabs go back to the OS here; slabs holding
     * live (possibly handed-off) blocks stay refcounted and mapped
     * until the last remote free releases them. */
    alloc_release_free_slabs_locked(locked);
    tl_heap_ptr = NULL;
    alloc_heap_release_ref_locked(locked); /* unlocks heap->lock */
    alloc_unpin_maybe_destroy(locked);     /* drop the acquire pin */
}

/**
 * @brief Create the pthread_key (runs once, via pthread_once).
 *
 * Failure to create the key is non-fatal: heaps still work, but
 * thread-exit cleanup must then be done manually via
 * mem_heap_destroy_current_thread().
 */
static void create_heap_key(void) {
    (void)pthread_key_create(&g_heap_key, thread_heap_destructor);
}

/**
 * @brief Claim heap teardown if all destroy conditions hold. Lock held.
 *
 * Conditions: owner reference dropped (refcount 0), owner exited, no
 * slabs, empty quarantine, and no outstanding registry pins. The
 * `destroying` flag (set under heap->lock) makes this single-winner:
 * exactly one caller proceeds to unlink + unmap; concurrent
 * release paths observe the flag and back off. On success the heap
 * lock is RELEASED (teardown continues unlocked: unlink under
 * g_registry_lock, then munmap the metadata page).
 *
 * @param heap Heap whose lock is held.
 * @return true if teardown was claimed (lock released); false if the
 *         heap lock is still held by the caller.
 */
static int maybe_destroy_heap_locked(ThreadHeap *heap) {
    if (heap->destroying || heap->refcount != 0 || !heap->exited ||
        heap->head != NULL || heap->remote_free_head != NULL ||
        atomic_load(&heap->pin_refs) != 0) {
        return 0;
    }
    heap->destroying = 1;
    uint64_t gen = heap->heap_gen;
    pthread_mutex_unlock(&heap->lock);

    pthread_mutex_lock(&g_registry_lock);
    ThreadHeap **pp = &g_registry_head;
    while (*pp && *pp != heap) {
        pp = &(*pp)->registry_next;
    }
    if (*pp == heap && (*pp)->heap_gen == gen) {
        *pp = heap->registry_next;
    }
    pthread_mutex_unlock(&g_registry_lock);

    pthread_mutex_destroy(&heap->lock);
    munmap(heap, align_up_sz(sizeof(ThreadHeap), PAGE_SIZE));
    return 1;
}

/**
 * @brief Acquire a registered heap: verify, pin, then lock.
 *
 * Three steps, each closing a distinct race:
 *  1. Under g_registry_lock: verify (pointer, generation) is
 *     registered, then pin_refs++ — teardown cannot unlink or unmap
 *     the heap while the pin is held.
 *  2. Release g_registry_lock, then take candidate->lock — the
 *     registry lock is never held while waiting on a heap lock, so
 *     paths that take g_registry_lock under heap->lock (slab
 *     unregister) cannot deadlock against this one.
 *  3. Re-verify generation and !destroying under heap->lock: if a
 *     teardown claimed the heap between steps 1 and 2, fail cleanly.
 * Returns with candidate->lock HELD and one pin held; release via
 * alloc_release_registered_heap().
 *
 * @param candidate Heap pointer from a block header or slab range.
 * @param expected_gen Generation observed next to the pointer.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return Candidate with lock+pin held, or NULL (nothing held).
 */
ThreadHeap *alloc_acquire_registered_heap(ThreadHeap *candidate,
                                          uint64_t expected_gen,
                                          const char *file, int line) {
    if (!candidate || expected_gen == 0) {
        atomic_fetch_add(&g_global_stale_gen_rejects, 1);
        fprintf(stderr, "[ABA GUARD] Null/zero heap generation at %s:%d\n",
                file ? file : "?", line);
        return NULL;
    }

    pthread_mutex_lock(&g_registry_lock);
    int found = 0;
    for (ThreadHeap *h = g_registry_head; h; h = h->registry_next) {
        if (h == candidate && h->heap_gen == expected_gen) {
            found = 1;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&g_registry_lock);
        atomic_fetch_add(&g_global_stale_gen_rejects, 1);
        fprintf(stderr, "[ABA GUARD] Stale heap generation (%llu) at %s:%d\n",
                (unsigned long long)expected_gen, file ? file : "?", line);
        return NULL;
    }
    atomic_fetch_add(&candidate->pin_refs, 1);
    pthread_mutex_unlock(&g_registry_lock);

    pthread_mutex_lock(&candidate->lock);
    if (candidate->heap_gen != expected_gen || candidate->destroying) {
        candidate->stale_gen_rejects++;
        pthread_mutex_unlock(&candidate->lock);
        atomic_fetch_sub(&candidate->pin_refs, 1);
        return NULL;
    }
    return candidate;
}

/**
 * @brief Drop one registry pin; destroy the heap if it was the last hold.
 *
 * The caller does NOT hold heap->lock. Only the thread whose
 * decrement reaches zero attempts teardown (under heap->lock), so
 * exactly one destroyer can win; maybe_destroy_heap_locked()'s
 * `destroying` flag arbitrates against alloc_heap_release_ref_locked.
 *
 * @param heap Heap whose pin is held (lock not held).
 */
void alloc_unpin_maybe_destroy(ThreadHeap *heap) {
    if (atomic_fetch_sub(&heap->pin_refs, 1) != 1) {
        return; /* Other pins remain: heap stays mapped/registered. */
    }
    pthread_mutex_lock(&heap->lock);
    if (!maybe_destroy_heap_locked(heap)) {
        pthread_mutex_unlock(&heap->lock);
    }
    /* On success maybe_destroy_heap_locked already unlocked. */
}

/**
 * @brief Release an acquired heap: unlock, then unpin.
 * @param heap Heap from alloc_acquire_registered_heap() (lock+pin held).
 */
void alloc_release_registered_heap(ThreadHeap *heap) {
    pthread_mutex_unlock(&heap->lock);
    alloc_unpin_maybe_destroy(heap);
}

/**
 * @brief Drop one heap reference; destroy the heap at zero. Lock held in.
 *
 * Final release (owner exited, no slabs, empty queue, no pins)
 * unregisters the heap and unmaps its metadata page. Always unlocks
 * heap->lock before returning. Callers that hold an acquire pin must
 * additionally call alloc_unpin_maybe_destroy() afterwards.
 *
 * @param heap Heap whose lock is held; always unlocked before return.
 */
void alloc_heap_release_ref_locked(ThreadHeap *heap) {
    if (heap->refcount > 0) {
        heap->refcount--;
    }
    if (!maybe_destroy_heap_locked(heap)) {
        pthread_mutex_unlock(&heap->lock);
    }
    /* On success maybe_destroy_heap_locked already unlocked. */
}

/**
 * @brief Return the calling thread's heap, creating it on first use.
 *
 * The heap object is one mmap'ed page (so it can outlive the thread
 * for refcounted late frees), zero-initialized, mutex-initialized,
 * stamped with a fresh generation, linked into the global registry,
 * and stored both in _Thread_local and as pthread_setspecific.
 *
 * @return The thread's heap, or NULL if (once-)setup or mmap failed.
 */
ThreadHeap *alloc_current_heap(void) {
    pthread_once(&g_key_once, create_heap_key);
    if (tl_heap_ptr && tl_heap_ptr->initialized) {
        return tl_heap_ptr;
    }

    size_t meta_sz = align_up_sz(sizeof(ThreadHeap), PAGE_SIZE);
    ThreadHeap *heap = (ThreadHeap *)mmap(NULL, meta_sz,
                                          PROT_READ | PROT_WRITE,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (heap == MAP_FAILED) {
        return NULL;
    }
    memset(heap, 0, sizeof(*heap));
    if (pthread_mutex_init(&heap->lock, NULL) != 0) {
        munmap(heap, meta_sz);
        return NULL;
    }
    heap->heap_gen = atomic_fetch_add(&g_next_heap_gen, 1);
    heap->next_block_gen = 1;
    heap->refcount = 1; /* The owning-thread reference. */
    heap->initialized = 1;

    pthread_mutex_lock(&g_registry_lock);
    heap->registry_next = g_registry_head;
    g_registry_head = heap;
    pthread_mutex_unlock(&g_registry_lock);

    tl_heap_ptr = heap;
    (void)pthread_setspecific(g_heap_key, heap);
    return heap;
}
