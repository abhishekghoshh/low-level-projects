#ifndef ALLOC_INTERNAL_H
#define ALLOC_INTERNAL_H

/**
 * @file alloc_internal.h
 * @brief Private shared types and helpers for the core heap modules.
 *
 * Everything here is file-local to the allocator implementation:
 * the block layout, per-thread heap object, global registries, and
 * the locking/validation helpers shared by heap_registry.c,
 * heap_slab.c, heap_guard.c, heap_alloc.c, and heap_free.c.
 * Tests and demos must use only include/allocator.h.
 *
 * LOCKING DISCIPLINE (load-bearing — read before touching any .c):
 *   1. alloc_acquire_registered_heap() verifies registration under
 *      g_registry_lock, PINS the heap (atomic pin_refs++) while still
 *      under it, releases g_registry_lock, and only then takes
 *      heap->lock. So g_registry_lock is never held while waiting on
 *      a heap lock, and the pin keeps the heap object mapped until
 *      alloc_release_registered_heap() unpins. Other paths may take
 *      g_registry_lock briefly while holding heap->lock (slab
 *      unregister in alloc_unmap_slab_locked) — safe precisely
 *      because acquire never holds the registry lock across heap->lock.
 *   2. Slab-range registry nodes are mmap'ed (never malloc'ed from
 *      the tracked heap) so registry bookkeeping cannot recurse into
 *      the allocator it is guarding. Unregister matches the exact
 *      (base, heap, generation) triple and runs BEFORE munmap, so a
 *      recycled slab address can never alias a stale entry.
 */

#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdatomic.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

/* macOS/BSD spell it MAP_ANON behind __DARWIN_C_SOURCE; Linux/glibc
 * spells it MAP_ANONYMOUS. The Makefile defines both
 * -D_POSIX_C_SOURCE=200809L and -D_DARWIN_C_SOURCE so MAP_ANON is
 * visible on Darwin; on Linux the second define is inert. */
#if defined(__APPLE__) && !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif

#include "allocator.h"

/** Alignment of every payload: alignof(max_align_t) (16 on LP64). */
#define ALIGNMENT (alignof(max_align_t))

/** Default slab size requested from mmap: 1 MiB (page-covering). */
#define DEFAULT_SLAB_SIZE (1024u * 1024u)

/** Magic stamped on a live block header (debug builds validate it). */
#define MAGIC_LIVE 0xA110CA7Eu

/** Magic stamped on a free block header (double-free detection). */
#define MAGIC_FREED 0xDEADBEEFu

/** Fill byte for a freshly allocated payload (debug builds). */
#define POISON_ALLOC 0xCDu

/** Fill byte for a freed payload (debug builds). */
#define POISON_FREE 0xDDu

#if ALLOC_DEBUG
/** Bytes of 0xFE guarding each side of a debug payload. */
#define CANARY_SIZE 16u
/** Canary fill byte. */
#define CANARY_BYTE 0xFEu
#else
/** Canaries compiled out in release builds (layout shrinks by 32 B). */
#define CANARY_SIZE 0u
#define CANARY_BYTE 0x00u
#endif

/** Forward declaration: the per-thread heap object. */
typedef struct ThreadHeap ThreadHeap;

/** Forward declaration: one block in a slab's doubly-linked list. */
typedef struct BlockHeader BlockHeader;

/**
 * @brief Header prepended to every block inside a slab.
 *
 * Layout in memory: [BlockHeader][front canary][payload][rear canary]
 * [slack]. `size` is the whole span after the header (canaries +
 * requested bytes + slack) so split/coalesce arithmetic stays uniform;
 * `requested_size` is the exact caller request, which places the rear
 * canary immediately after the user's last byte.
 */
struct BlockHeader {
    size_t size;            /**< Span after header: canaries+payload+slack. */
    size_t requested_size;  /**< Exact caller-requested bytes (0 when free). */
    int is_free;            /**< 1 if free, 0 if allocated. */
    size_t slab_size;      /**< Non-zero only on the first block of a slab. */
    BlockHeader *next;      /**< Next block in the heap list. */
    BlockHeader *prev;      /**< Previous block in the heap list. */
    ThreadHeap *owner_heap; /**< Heap that owns this slab (cross-thread frees). */
    uint64_t owner_heap_gen;/**< Generation snapshot of owner_heap (ABA guard). */
    uint64_t block_gen;     /**< Per-allocation generation (0 when free). */
    uint32_t magic;         /**< MAGIC_LIVE / MAGIC_FREED guard tag. */
    const char *alloc_file; /**< Allocation site file (debug diagnostics). */
    int alloc_line;         /**< Allocation site line (debug diagnostics). */
};

/** Aligned header size: payload starts on an ALIGNMENT boundary. */
#define HEADER_SIZE (align_up_sz(sizeof(BlockHeader), ALIGNMENT))

/** Smallest remainder worth splitting off (header + one quantum). */
#define MIN_SPLIT_PAYLOAD (HEADER_SIZE + ALIGNMENT)

/** Minimum byte offset of a payload from its block header. */
#define MIN_PAYLOAD_OFFSET (HEADER_SIZE + CANARY_SIZE)

/** Page size used for slab rounding (mmap granularity). */
#define PAGE_SIZE 4096u

/**
 * @brief One quarantined cross-thread free.
 *
 * Stored intrusively in the freed payload itself (first bytes), so
 * enqueueing needs no allocation and cannot recurse. `block_gen` is
 * the generation observed at enqueue time; drain re-validates it.
 */
typedef struct RemoteFreeNode {
    BlockHeader *hdr;        /**< Block being returned to the owner heap. */
    uint64_t block_gen;      /**< Generation at enqueue (ABA check on drain). */
    struct RemoteFreeNode *next; /**< Next quarantined node. */
} RemoteFreeNode;

/**
 * Minimum usable span of any live block.
 *
 * A cross-thread free writes a RemoteFreeNode (24 B on LP64) into the
 * payload. In release builds (no canaries) a 1-byte request would
 * otherwise span only one alignment quantum (8–16 B) and the intrusive
 * node would scribble into the next block's header. Flooring every
 * span at the node size rounded to ALIGNMENT makes the intrusive
 * enqueue safe for every request size in every build flavor.
 * Written with pure constant arithmetic (alignof + sizeof are ICEs)
 * so the static assertion below is a true compile-time check.
 */
#define MIN_BLOCK_SPAN \
    (((sizeof(RemoteFreeNode) + ALIGNMENT - 1u) / ALIGNMENT) * ALIGNMENT)

_Static_assert(MIN_BLOCK_SPAN <= PAGE_SIZE,
               "RemoteFreeNode grew beyond one page; quarantine floor broken");

/**
 * @brief Address range of one mmap'ed slab, for pre-dereference checks.
 *
 * Registered under g_registry_lock so a stray/wild pointer can be
 * rejected by range comparison before any BlockHeader is dereferenced.
 * Nodes are mmap'ed one page each (see heap_slab.c).
 */
typedef struct SlabRange {
    uintptr_t base;            /**< First byte of the slab mapping. */
    uintptr_t end;             /**< One past the last slab byte. */
    ThreadHeap *owner_heap;    /**< Heap owning the slab. */
    uint64_t owner_heap_gen;   /**< Generation of owner_heap (consistency). */
    struct SlabRange *next;    /**< Next range in the global registry. */
} SlabRange;

/**
 * @brief Per-thread heap state (one per thread, mmap'ed, registry-based).
 *
 * The mem_* common path touches only the calling thread's heap, so it
 * takes no global lock. `refcount` = 1 (owner thread) + 1 per live
 * slab; the heap object is unmapped only when refcount reaches 0
 * after the owner exited, which makes post-exit cross-thread frees
 * safe. `exited` is set by the pthread_key destructor.
 *
 * Implemented in heap_registry.c (definition); other modules see the
 * fields through this header.
 */
struct ThreadHeap {
    pthread_mutex_t lock;              /**< Guards every field below. */
    BlockHeader *head;                 /**< First block (slab start) or NULL. */
    RemoteFreeNode *remote_free_head;  /**< Cross-thread frees awaiting drain. */
    uint64_t heap_gen;                 /**< Unique never-reused generation. */
    uint64_t next_block_gen;           /**< Next per-block generation to stamp. */
    size_t quarantined_frees;          /**< Total remote frees ever enqueued. */
    size_t double_frees_caught;        /**< Double frees rejected here. */
    size_t corruptions_caught;         /**< Header corruptions rejected here. */
    size_t overflows_caught;           /**< Canary breaches caught here. */
    size_t stale_gen_rejects;          /**< ABA generation rejects charged here. */
    size_t refcount;                   /**< Owner ref + one per live slab. */
    _Atomic size_t pin_refs;           /**< Registry pins held by acquirers. */
    int initialized;                   /**< Mutex/fields set up. */
    int exited;                        /**< Owner thread has exited. */
    int destroying;                    /**< Teardown claimed (under lock). */
    ThreadHeap *registry_next;         /**< Next heap in the global registry. */
};

/* ---------------- Global registries (heap_registry.c) ---------------- */

/** Global heap registry list lock (see locking discipline above). */
extern pthread_mutex_t g_registry_lock;

/** All live ThreadHeap objects (singly linked via registry_next). */
extern ThreadHeap *g_registry_head;

/** All live slab address ranges (singly linked via next). */
extern SlabRange *g_slab_registry_head;

/** Next heap generation to hand out (starts at 1; 0 means "unknown"). */
extern _Atomic uint64_t g_next_heap_gen;

/** Process-wide ABA rejects not chargeable to a specific heap. */
extern _Atomic size_t g_global_stale_gen_rejects;

/** Process-wide stray-pointer rejects (charged globally: no owner). */
extern _Atomic size_t g_global_stray_ptr_rejects;

/**
 * @brief Round @p value up to a multiple of @p align.
 *
 * A zero or non-power-of-two @p align falls back to ALIGNMENT.
 * Callers must ensure value + align cannot overflow (size guards in
 * mem_malloc_dbg / mem_realloc_dbg handle the user-facing paths).
 *
 * @param value Value to round up.
 * @param align Alignment quantum (power of two preferred).
 * @return Smallest multiple of align that is >= value.
 */
static inline size_t align_up_sz(size_t value, size_t align) {
    if (align == 0 || (align & (align - 1)) != 0) {
        align = ALIGNMENT;
    }
    size_t rem = value % align;
    return rem == 0 ? value : value + (align - rem);
}

/**
 * @brief First byte of a block's span (front canary in debug builds).
 * @param hdr Block header.
 * @return Span start address.
 */
static inline uint8_t *block_span_start(BlockHeader *hdr) {
    return (uint8_t *)hdr + HEADER_SIZE;
}

/**
 * @brief User payload pointer for a block header.
 * @param hdr Block header.
 * @return Payload address (span start + front canary).
 */
static inline uint8_t *payload_from_header(BlockHeader *hdr) {
    return block_span_start(hdr) + CANARY_SIZE;
}

/**
 * @brief Block header for a payload pointer (inverse of above).
 *
 * Only call AFTER lookup_slab_for_payload() has proven the pointer
 * lives inside a registered slab — never on raw user input.
 *
 * @param ptr Payload pointer.
 * @return Corresponding block header address.
 */
static inline BlockHeader *header_from_payload(const void *ptr) {
    return (BlockHeader *)((const uint8_t *)ptr - CANARY_SIZE - HEADER_SIZE);
}

/* ---------------- Cross-module functions ---------------- */

/**
 * @brief Return the calling thread's heap, creating it on first use.
 *
 * Registers the heap in the global registry under g_registry_lock
 * and arms the pthread_key destructor for automatic teardown.
 *
 * @return The thread's heap, or NULL if the metadata mmap failed.
 */
ThreadHeap *alloc_current_heap(void);

/**
 * @brief Verify @p candidate is registered with generation @p expected_gen.
 *
 * Verifies (pointer, generation) under g_registry_lock, pins the heap
 * (pin_refs++) while still under it, releases g_registry_lock, then
 * locks candidate->lock and re-verifies. Returns with candidate->lock
 * HELD and one pin held: the caller owns both and MUST release them
 * via alloc_release_registered_heap() (or, on paths that finish via
 * alloc_heap_release_ref_locked(), alloc_unpin_maybe_destroy()).
 * The pin guarantees the heap object stays mapped across the gap
 * between registry verification and heap->lock acquisition. On
 * failure returns NULL (nothing held) and charges
 * g_global_stale_gen_rejects.
 *
 * @param candidate Heap pointer read from a block header / slab range.
 * @param expected_gen Generation observed alongside the pointer.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return Candidate with lock+pin held, or NULL.
 */
ThreadHeap *alloc_acquire_registered_heap(ThreadHeap *candidate,
                                          uint64_t expected_gen,
                                          const char *file, int line);

/**
 * @brief Release an acquired heap: unlock its lock, drop the pin.
 *
 * If dropping the pin reaches zero on an exited, empty heap, the
 * heap is unregistered and unmapped here.
 *
 * @param heap Heap from alloc_acquire_registered_heap() (lock+pin held).
 */
void alloc_release_registered_heap(ThreadHeap *heap);

/**
 * @brief Drop one pin; destroy the heap if it was the last hold.
 *
 * For paths that already released heap->lock via
 * alloc_heap_release_ref_locked(): drops the acquire pin and, when
 * it reaches zero on an exited, empty heap, performs teardown.
 * Does NOT touch heap->lock (except briefly to claim teardown).
 *
 * @param heap Heap whose pin is held (lock NOT held).
 */
void alloc_unpin_maybe_destroy(ThreadHeap *heap);

/**
 * @brief Drop one heap reference; destroy the heap at zero. Lock held in.
 *
 * When the count reaches zero after the owner exited with no slabs,
 * no pending queue, and no outstanding pins, the heap is
 * unregistered and unmapped. Always unlocks heap->lock before
 * returning.
 *
 * @param heap Heap whose lock is held; always unlocked before return.
 */
void alloc_heap_release_ref_locked(ThreadHeap *heap);

/**
 * @brief Register @p slab's [base, base+size) range. Caller holds
 *        g_registry_lock (heap_slab.c is the usual caller and takes it).
 * @param base Slab mapping start.
 * @param slab_size Slab size in bytes.
 * @param heap Owning heap.
 * @param heap_gen Owner generation snapshot.
 */
void alloc_register_slab_range(uintptr_t base, size_t slab_size,
                               ThreadHeap *heap, uint64_t heap_gen);

/**
 * @brief Remove the exact slab range (@p base, @p heap, @p heap_gen).
 *        Caller holds g_registry_lock.
 *
 * Exact-triple matching is load-bearing: slab addresses are recycled
 * by the kernel, so unregister-by-base alone can delete a NEW slab's
 * entry (registered during the munmap window) and orphan the stale
 * one. Callers unregister BEFORE munmap (see alloc_unmap_slab_locked).
 *
 * @param base Slab mapping start.
 * @param heap Owning heap recorded at registration.
 * @param heap_gen Owner generation recorded at registration.
 */
void alloc_unregister_slab_range(uintptr_t base, ThreadHeap *heap,
                                 uint64_t heap_gen);

/**
 * @brief Validate a payload pointer's slab membership WITHOUT touching
 *        any BlockHeader.
 *
 * Computes the would-be header address (underflow-checked), then
 * scans the slab registry under g_registry_lock. On match, reports
 * the header address plus the slab's owner heap/generation so the
 * caller can acquire_registered_heap() with consistent values.
 * Rejects charge g_global_stray_ptr_rejects and log to stderr.
 *
 * @param ptr Candidate payload pointer (may be wild/stray).
 * @param[out] out_hdr Header address if found (may be NULL out-param).
 * @param[out] out_heap Slab owner heap if found.
 * @param[out] out_gen Slab owner generation if found.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return true iff ptr is inside a registered slab with header room.
 */
bool alloc_lookup_slab_for_payload(const void *ptr, BlockHeader **out_hdr,
                                   ThreadHeap **out_heap, uint64_t *out_gen,
                                   const char *file, int line);

/**
 * @brief mmap a fresh slab of at least @p min_span payload span.
 *
 * Caller must hold heap->lock. Registers the slab range and takes a
 * heap reference (refcount++), released by alloc_unmap_slab_locked()
 * or destroy paths.
 *
 * @param heap Owning heap (lock held).
 * @param min_span Minimum usable span (header excluded).
 * @return Free first block of the new slab, or NULL on mmap failure.
 */
BlockHeader *alloc_request_slab(ThreadHeap *heap, size_t min_span);

/**
 * @brief Unregister then munmap a slab. Caller holds heap->lock.
 *
 * Order is load-bearing: the range entry is removed (exact triple,
 * under g_registry_lock) BEFORE munmap frees the address, so no
 * window exists where a recycled address aliases a stale entry or a
 * new slab's entry can be deleted by mistake. Taking
 * g_registry_lock under heap->lock is safe because
 * alloc_acquire_registered_heap() never holds g_registry_lock while
 * waiting on heap->lock (it pins, releases, then locks).
 *
 * @param heap Owning heap (lock held).
 * @param slab_start First block of the slab (slab_size non-zero).
 */
void alloc_unmap_slab_locked(ThreadHeap *heap, BlockHeader *slab_start);

/**
 * @brief Carve the first @p wanted_span bytes off a free block.
 *
 * Caller holds heap->lock. Splits only when the remainder can hold a
 * header plus one alignment quantum; otherwise the block keeps its
 * (larger) size and the slack is internal fragmentation.
 *
 * @param heap Owning heap (lock held).
 * @param block Free block to split (may shrink).
 * @param wanted_span Span the caller needs.
 */
void alloc_split_block(ThreadHeap *heap, BlockHeader *block, size_t wanted_span);

/**
 * @brief Apply queued cross-thread frees. Caller holds heap->lock.
 *
 * Each entry is re-validated (magic, liveness, owner, generations)
 * before poisoning/coalescing/slab release; stale entries charge
 * stale_gen_rejects and are discarded.
 *
 * @param heap Heap whose queue to drain (lock held).
 */
void alloc_drain_quarantine_locked(ThreadHeap *heap);

/**
 * @brief Validate a block header in the guarded free/realloc paths.
 *
 * Caller holds heap->lock and has already slab-checked the pointer.
 * Distinguishes double free (magic FREED + is_free), corruption
 * (magic neither LIVE nor FREED), and ABA staleness (owner/gen
 * mismatch); each charges the matching counter and logs once.
 *
 * @param heap Owning heap (lock held).
 * @param hdr Block header to validate.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return true iff the block is live, owned, and generation-fresh.
 */
bool alloc_validate_header(ThreadHeap *heap, BlockHeader *hdr,
                           const char *file, int line);

/**
 * @brief Verify front/rear canaries of a live block (debug builds).
 *
 * Caller holds heap->lock. A no-op returning true when ALLOC_DEBUG
 * is 0 or the block is free. Breaches charge overflows_caught.
 *
 * @param heap Owning heap (lock held).
 * @param hdr Block header.
 * @param file Caller file for diagnostics.
 * @param line Caller line for diagnostics.
 * @return true iff canaries are intact (or compiled out).
 */
bool alloc_check_canaries(ThreadHeap *heap, BlockHeader *hdr,
                          const char *file, int line);

/**
 * @brief Poison + coalesce + maybe-unmap one block already marked free.
 *
 * Shared tail of the local-free path (heap_free.c). Caller holds
 * heap->lock; block is already is_free with magic FREED. Merges with
 * an adjacent free next (same slab) and/or free prev, then unmaps
 * the slab if every block in it is now free.
 *
 * @param heap Owning heap (lock held).
 * @param hdr Newly freed block.
 */
void alloc_release_block_locked(ThreadHeap *heap, BlockHeader *hdr);

/**
 * @brief Unmap every slab of @p heap. Caller holds heap->lock.
 *
 * Used by mem_heap_destroy_current_thread() (explicit teardown:
 * live blocks become dangling by design). Leaves heap->head NULL.
 * Thread-exit teardown must use alloc_release_free_slabs_locked()
 * instead, so slabs holding live blocks stay mapped for late
 * cross-thread frees.
 *
 * @param heap Heap to empty (lock held).
 */
void alloc_destroy_heap_slabs_locked(ThreadHeap *heap);

/**
 * @brief Unmap only the slabs of @p heap that are entirely free.
 *
 * Thread-exit teardown path: slabs still holding live blocks stay
 * mapped (refcounted) so a late cross-thread mem_free() of an exited
 * thread's block remains safe. Caller holds heap->lock.
 *
 * @param heap Heap whose free slabs to release (lock held).
 */
void alloc_release_free_slabs_locked(ThreadHeap *heap);

#endif /* ALLOC_INTERNAL_H */
