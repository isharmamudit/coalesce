/*
 * The allocator.
 *
 * Memory comes from the operating system in 1 MiB arenas obtained with mmap.
 * Inside an arena, blocks sit end to end, each with a boundary tag at both
 * ends. Free blocks are threaded onto one of fifteen doubly linked lists,
 * segregated by size, so finding a fit rarely means looking at more than a
 * handful of candidates.
 *
 * Freeing a block merges it with any free neighbour immediately. That keeps
 * one invariant that everything else leans on: no two free blocks are ever
 * adjacent. ca_check() verifies it.
 *
 * Requests above 128 KiB bypass all of this and get a mapping of their own.
 * Freed mappings are kept in a small cache rather than unmapped at once,
 * because mmap, the page faults on first touch, and munmap together cost
 * microseconds - and a program that frees a large buffer usually asks for
 * another one soon after.
 *
 * The CA_BUG_* guards scattered below are never defined in a normal build.
 * Each one reintroduces a realistic allocator bug, and tools/mutants.py
 * builds the fuzzer once per bug to prove the fuzzer would have caught it.
 */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "internal.h"

ca_heap ca_the_heap;
#define H ca_the_heap

/* How many fitting candidates to compare in the first list before settling
 * for the best one seen. Pure first fit splits large blocks needlessly;
 * exhaustive best fit is O(n). This is the usual compromise. */
#define CA_SCAN 16

/* Large mappings keep list links in a 32-byte prefix so ca_reset and
 * ca_check can find them. The header lands at offset 24, putting the payload
 * at 32, which keeps it 16-byte aligned. */
typedef struct ca_large {
    struct ca_large *next;
    struct ca_large *prev;
    uint64_t bytes;          /* size of the whole mapping */
    uint64_t header;
} ca_large;

static ca_large *large_list;

/* Recently freed large mappings, kept for reuse. Bounded in count and in
 * bytes so the cache cannot quietly hold on to a large slice of memory. */
#define CA_LARGE_CACHE       8
#define CA_LARGE_CACHE_BYTES (32u << 20)
static ca_large *large_cache[CA_LARGE_CACHE];
static int       large_cached;
static size_t    large_cached_bytes;

static size_t align_up(size_t n, size_t a) { return (n + a - 1) & ~(a - 1); }

static size_t page_size(void) {
    static size_t cached;
    if (!cached) cached = (size_t)sysconf(_SC_PAGESIZE);
    return cached;
}

/* Block size needed to hold `size` bytes of payload, or 0 on overflow. */
static size_t block_for(size_t size) {
    if (size > SIZE_MAX - 2 * CA_WORD - CA_ALIGNMENT) return 0;
#ifdef CA_BUG_FORGET_FOOTER
    size_t need = align_up(size + CA_WORD, CA_ALIGNMENT);
#else
    size_t need = align_up(size + 2 * CA_WORD, CA_ALIGNMENT);
#endif
    return need < CA_MIN_BLOCK ? CA_MIN_BLOCK : need;
}

/* Class c holds blocks in [32 << c, 64 << c), so the class is the position
 * of the highest set bit, less five. This runs on every malloc and every
 * free; it used to be a loop over the classes, and is now one instruction. */
int ca_size_class(size_t size) {
    if (size < CA_MIN_BLOCK) return 0;
    int c = 63 - __builtin_clzll((unsigned long long)size) - 5;
    return c < CA_CLASSES - 1 ? c : CA_CLASSES - 1;
}

/* --- statistics ------------------------------------------------------ */

static void note_live(size_t add, size_t sub) {
    H.stats.live_bytes = H.stats.live_bytes + add - sub;
    if (H.stats.live_bytes > H.stats.peak_live) H.stats.peak_live = H.stats.live_bytes;
}

static void note_heap(size_t add, size_t sub) {
    H.stats.heap_bytes = H.stats.heap_bytes + add - sub;
    if (H.stats.heap_bytes > H.stats.peak_heap) H.stats.peak_heap = H.stats.heap_bytes;
}

/* --- free lists ------------------------------------------------------ */

/* The class is recomputed from the size, so a block must be removed before
 * its size changes and inserted only after. Getting that order wrong puts a
 * block on a list it cannot be found on. */
static void list_insert(uint64_t *h) {
    int c = ca_size_class(ca_size(h));
#ifdef CA_BUG_WRONG_CLASS
    if (c + 1 < CA_CLASSES) c++;
#endif
    ca_node *n = (ca_node *)ca_payload(h);
    n->prev = NULL;
    n->next = H.classes[c];
    if (H.classes[c]) H.classes[c]->prev = n;
    H.classes[c] = n;
    H.stats.free_blocks++;
}

static void list_remove(uint64_t *h) {
    int c = ca_size_class(ca_size(h));
    ca_node *n = (ca_node *)ca_payload(h);
    if (n->prev) n->prev->next = n->next;
    else H.classes[c] = n->next;
    if (n->next) n->next->prev = n->prev;
    H.stats.free_blocks--;
}

/* --- arenas ---------------------------------------------------------- */

/*
 *   0   ca_chunk { next, bytes }
 *   16  prologue footer: size 0, allocated - stops backward merging
 *   24  first block header  (payload at 32, 16-byte aligned)
 *   ... blocks ...
 *   end-8  epilogue header: size 0, allocated - stops forward merging
 */
#define CA_FIRST_OFFSET 24u

static uint64_t *new_chunk(void) {
    void *mem = mmap(NULL, CA_CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) return NULL;

    ca_chunk *chunk = (ca_chunk *)mem;
    chunk->next = H.chunks;
    chunk->bytes = CA_CHUNK;
    H.chunks = chunk;

    *(uint64_t *)((char *)mem + 16) = CA_FLAG_ALLOC;
    uint64_t *first = (uint64_t *)((char *)mem + CA_FIRST_OFFSET);
    ca_set(first, CA_CHUNK - CA_FIRST_OFFSET - CA_WORD, 0);
    *(uint64_t *)((char *)mem + CA_CHUNK - CA_WORD) = CA_FLAG_ALLOC;

    H.stats.chunk_count++;
    note_heap(CA_CHUNK, 0);
    return first;
}

/* A block that spans its entire arena means the arena is empty. */
static int spans_chunk(const uint64_t *h) {
    return h[-1] == CA_FLAG_ALLOC &&
           *(const uint64_t *)((const char *)h + ca_size(h)) == CA_FLAG_ALLOC &&
           ca_size(h) == CA_CHUNK - CA_FIRST_OFFSET - CA_WORD;
}

static void release_chunk(uint64_t *first) {
    ca_chunk *chunk = (ca_chunk *)((char *)first - CA_FIRST_OFFSET);
    ca_chunk **link = &H.chunks;
    while (*link && *link != chunk) link = &(*link)->next;
    if (*link) *link = chunk->next;
    munmap(chunk, CA_CHUNK);
    H.stats.chunk_count--;
    note_heap(0, CA_CHUNK);
}

/* --- placing and merging --------------------------------------------- */

/* `h` is free and on no list. Mark `need` bytes of it allocated and return
 * the remainder to a list if it is big enough to be a block of its own. */
static void place(uint64_t *h, size_t need) {
    size_t total = ca_size(h);
    if (total - need >= CA_MIN_BLOCK) {
        ca_set(h, need, CA_FLAG_ALLOC);
        uint64_t *rest = ca_next_block(h);
        ca_set(rest, total - need, 0);
        /* No merge needed: `h` was free, so by the invariant whatever
         * followed it was allocated. */
        list_insert(rest);
    } else {
        ca_set(h, total, CA_FLAG_ALLOC);
    }
}

/* `h` is free and on no list. Merge it with free neighbours and return the
 * header of the combined block, still on no list. */
static uint64_t *merge(uint64_t *h) {
    uint64_t *next = ca_next_block(h);
#ifndef CA_BUG_NO_MERGE_NEXT
    if (!ca_is_alloc(next)) {
        list_remove(next);
        ca_set(h, ca_size(h) + ca_size(next), 0);
    }
#else
    (void)next;
#endif
#ifndef CA_BUG_NO_MERGE_PREV
    if (!(h[-1] & CA_FLAG_ALLOC)) {
        uint64_t *prev = ca_prev_block(h);
        list_remove(prev);
        ca_set(prev, ca_size(prev) + ca_size(h), 0);
        h = prev;
    }
#endif
    return h;
}

static uint64_t *find_fit(size_t need) {
    int c = ca_size_class(need);

    /* The first class can hold blocks smaller than `need`, so it has to be
     * searched. Compare up to CA_SCAN fits and keep the tightest. */
    uint64_t *best = NULL;
    size_t best_size = SIZE_MAX;
    int compared = 0;
    for (ca_node *n = H.classes[c]; n; n = n->next) {
        uint64_t *h = ca_hdr(n);
        size_t s = ca_size(h);
        if (s >= need) {
            if (s == need) return h;
            if (s < best_size) { best = h; best_size = s; }
            if (++compared >= CA_SCAN) break;
        }
    }
    if (best) return best;

    /* Every block in a higher class is at least twice the first class's
     * lower bound, which is more than `need`. The head will do. */
    for (c = c + 1; c < CA_CLASSES; c++) {
        if (H.classes[c]) return ca_hdr(H.classes[c]);
    }
    return NULL;
}

/* --- large allocations ----------------------------------------------- */

static size_t large_mapping(size_t block) {
    return align_up(block + offsetof(ca_large, header), page_size());
}

/* The smallest cached mapping that fits without wasting more than half of
 * itself, removed from the cache; or NULL. */
static ca_large *take_cached(size_t bytes) {
    int best = -1;
    for (int i = 0; i < large_cached; i++) {
        size_t have = (size_t)large_cache[i]->bytes;
        if (have >= bytes && have <= 2 * bytes &&
            (best < 0 || have < (size_t)large_cache[best]->bytes))
            best = i;
    }
    if (best < 0) return NULL;
    ca_large *l = large_cache[best];
    large_cache[best] = large_cache[--large_cached];
    large_cached_bytes -= (size_t)l->bytes;
    return l;
}

static void *large_alloc(size_t need) {
    size_t bytes = large_mapping(need);
    ca_large *large = take_cached(bytes);
    if (!large) {
        void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mem == MAP_FAILED) return NULL;
        large = (ca_large *)mem;
        large->bytes = bytes;
        note_heap(bytes, 0);
    }

    large->prev = NULL;
    large->next = large_list;
    if (large_list) large_list->prev = large;
    large_list = large;

    uint64_t *h = &large->header;
    ca_set(h, need, CA_FLAG_ALLOC | CA_FLAG_LARGE);

    H.stats.large_count++;
    note_live(need - 2 * CA_WORD, 0);
    H.stats.alloc_count++;
    return ca_payload(h);
}

static void large_free(uint64_t *h) {
    ca_large *large = (ca_large *)((char *)h - offsetof(ca_large, header));
    if (large->prev) large->prev->next = large->next;
    else large_list = large->next;
    if (large->next) large->next->prev = large->prev;

    size_t bytes = (size_t)large->bytes;
    note_live(0, ca_size(h) - 2 * CA_WORD);
    H.stats.large_count--;
    H.stats.free_count++;

    if (large_cached < CA_LARGE_CACHE && large_cached_bytes + bytes <= CA_LARGE_CACHE_BYTES) {
        *h = CA_FLAG_LARGE;   /* cached: large, not allocated */
        large_cache[large_cached++] = large;
        large_cached_bytes += bytes;
        return;
    }
    note_heap(0, bytes);
    munmap(large, bytes);
}

/* --- the interface --------------------------------------------------- */

void *ca_malloc(size_t size) {
    if (size == 0) size = 1;   /* a unique pointer, as most allocators do */
    size_t need = block_for(size);
    if (!need) { errno = ENOMEM; return NULL; }
    if (need > CA_LARGE) {
        void *p = large_alloc(need);
        if (!p) errno = ENOMEM;
        return p;
    }

    uint64_t *h = find_fit(need);
    if (h) {
#ifndef CA_BUG_STALE_LIST
        list_remove(h);
#endif
    } else {
        h = new_chunk();
        if (!h) { errno = ENOMEM; return NULL; }
    }
    place(h, need);

    note_live(ca_size(h) - 2 * CA_WORD, 0);
    H.stats.alloc_count++;
    return ca_payload(h);
}

void ca_free(void *ptr) {
    if (!ptr) return;
    uint64_t *h = ca_hdr(ptr);
    if (ca_is_large(h)) { large_free(h); return; }

    size_t size = ca_size(h);
    note_live(0, size - 2 * CA_WORD);
    H.stats.free_count++;

    ca_set(h, size, 0);
    h = merge(h);

    /* An arena that is now entirely free goes back to the OS - but keep the
     * last one, or a program that repeatedly allocates and frees a single
     * object would map and unmap an arena every time. */
    if (spans_chunk(h) && H.stats.chunk_count > 1) {
        release_chunk(h);
        return;
    }
    list_insert(h);
}

size_t ca_usable_size(const void *ptr) {
    if (!ptr) return 0;
    return ca_size((const uint64_t *)ptr - 1) - 2 * CA_WORD;
}

void *ca_realloc(void *ptr, size_t size) {
    if (!ptr) return ca_malloc(size);
    if (size == 0) { ca_free(ptr); return NULL; }

    size_t need = block_for(size);
    if (!need) { errno = ENOMEM; return NULL; }

    uint64_t *h = ca_hdr(ptr);
    size_t cur = ca_size(h);

    if (!ca_is_large(h) && need <= CA_LARGE) {
        if (need <= cur) {
            /* Shrinking: give the tail back if it makes a whole block. */
            if (cur - need >= CA_MIN_BLOCK) {
                ca_set(h, need, CA_FLAG_ALLOC);
                uint64_t *rest = ca_next_block(h);
                ca_set(rest, cur - need, 0);
#ifdef CA_BUG_SHRINK_NO_MERGE
                list_insert(rest);
#else
                list_insert(merge(rest));
#endif
                note_live(0, cur - need);
            }
            return ptr;
        }
        /* Growing into a free neighbour avoids the copy entirely, which is
         * what makes a loop of appends cheap. */
        uint64_t *next = ca_next_block(h);
        if (!ca_is_alloc(next) && cur + ca_size(next) >= need) {
#ifndef CA_BUG_GROW_NO_REMOVE
            list_remove(next);
#endif
            size_t total = cur + ca_size(next);
            if (total - need >= CA_MIN_BLOCK) {
                ca_set(h, need, CA_FLAG_ALLOC);
                uint64_t *rest = ca_next_block(h);
                ca_set(rest, total - need, 0);
                list_insert(rest);
                note_live(need - cur, 0);
            } else {
                ca_set(h, total, CA_FLAG_ALLOC);
                note_live(total - cur, 0);
            }
            return ptr;
        }
    }

    size_t keep = cur - 2 * CA_WORD;
#ifdef CA_BUG_SHORT_COPY
    keep /= 2;
#endif
    void *fresh = ca_malloc(size);
    if (!fresh) return NULL;   /* the original stays valid, as the standard requires */
    memcpy(fresh, ptr, keep < size ? keep : size);
    ca_free(ptr);
    return fresh;
}

void *ca_calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) { errno = ENOMEM; return NULL; }
    size_t bytes = count * size;
    void *p = ca_malloc(bytes);
#ifndef CA_BUG_CALLOC_NO_ZERO
    if (p) memset(p, 0, bytes);
#endif
    return p;
}

void ca_reset(void) {
    while (H.chunks) {
        ca_chunk *next = H.chunks->next;
        munmap(H.chunks, H.chunks->bytes);
        H.chunks = next;
    }
    while (large_list) {
        ca_large *next = large_list->next;
        munmap(large_list, (size_t)large_list->bytes);
        large_list = next;
    }
    while (large_cached) {
        ca_large *l = large_cache[--large_cached];
        munmap(l, (size_t)l->bytes);
    }
    large_cached_bytes = 0;
    memset(&H, 0, sizeof H);
}

void ca_get_stats(ca_stats *out) {
    *out = H.stats;
    out->large_cached = (size_t)large_cached;
}

/* Exposed to check.c without widening the public header. */
const void *ca__large_head(void) { return large_list; }
const void *ca__large_cached(int i) { return i < large_cached ? large_cache[i] : NULL; }
size_t ca__large_cached_bytes(void) { return large_cached_bytes; }
