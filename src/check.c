/*
 * The heap checker.
 *
 * Walks every arena block by block, then every free list node by node, and
 * cross-checks the two views against each other and against the statistics.
 * It is slow - linear in the size of the heap - and meant to be called from
 * tests and the fuzzer, not from production code.
 *
 * The order of the checks matters. Free-list pointers are only dereferenced
 * after confirming they point inside an arena, so a corrupted list produces
 * an error message instead of a segfault in the checker itself.
 */
#include <stdint.h>

#include "internal.h"

#define H ca_the_heap

typedef struct ca_large_view {
    const struct ca_large_view *next;
    const struct ca_large_view *prev;
    uint64_t bytes;
    uint64_t header;
} ca_large_view;

#define FAIL(code, message)          \
    do {                             \
        if (why) *why = (message);   \
        return (code);               \
    } while (0)

static int inside_an_arena(const void *p) {
    for (const ca_chunk *c = H.chunks; c; c = c->next) {
        const char *lo = (const char *)c + 32;             /* first payload */
        const char *hi = (const char *)c + c->bytes - 8;   /* epilogue */
        if ((const char *)p >= lo && (const char *)p < hi) return 1;
    }
    return 0;
}

int ca_check(const char **why) {
    /* --- the physical view: every block in every arena, in address order */
    size_t free_in_heap = 0;
    size_t arenas = 0;

    for (const ca_chunk *c = H.chunks; c; c = c->next) {
        if (++arenas > H.stats.chunk_count)
            FAIL(-1, "there are more arenas than the statistics record: the arena list has a cycle");
        if (c->bytes != CA_CHUNK)
            FAIL(-2, "an arena records the wrong size");
        if (*(const uint64_t *)((const char *)c + 16) != CA_FLAG_ALLOC)
            FAIL(-3, "an arena's prologue was overwritten");

        const char *end = (const char *)c + c->bytes - CA_WORD;
        uint64_t *h = (uint64_t *)((char *)c + 24);
        int previous_free = 0;

        while ((const char *)h < end) {
            size_t size = ca_size(h);
            if (size < CA_MIN_BLOCK)
                FAIL(-4, "a block is smaller than the minimum block size");
            if (size % CA_ALIGNMENT)
                FAIL(-5, "a block's size is not a multiple of 16");
            if ((const char *)h + size > end)
                FAIL(-6, "a block runs past the end of its arena");
            if (*h != *ca_ftr(h))
                FAIL(-7, "a block's header and footer disagree");
            if ((uintptr_t)ca_payload(h) % CA_ALIGNMENT)
                FAIL(-8, "a payload is not 16-byte aligned");
            if (ca_is_large(h))
                FAIL(-9, "a block inside an arena is flagged as a large mapping");

            int is_free = !ca_is_alloc(h);
            if (is_free && previous_free)
                FAIL(-10, "two free blocks are adjacent: a merge was missed");
            free_in_heap += (size_t)is_free;
            previous_free = is_free;
            h = ca_next_block(h);
        }
        if ((const char *)h != end)
            FAIL(-11, "walking the blocks did not land exactly on the epilogue");
        if (*h != CA_FLAG_ALLOC)
            FAIL(-12, "an arena's epilogue was overwritten");
    }
    if (arenas != H.stats.chunk_count)
        FAIL(-13, "the number of arenas disagrees with the statistics");

    /* --- the logical view: every node on every free list */
    size_t on_lists = 0;
    for (int c = 0; c < CA_CLASSES; c++) {
        const ca_node *previous = NULL;
        for (const ca_node *n = H.classes[c]; n; n = n->next) {
            if (++on_lists > free_in_heap)
                FAIL(-14, "the free lists hold more entries than there are free blocks: a cycle or a stale entry");
            if (!inside_an_arena(n))
                FAIL(-15, "a free list points outside every arena");
            uint64_t *h = ca_hdr((void *)n);
            if (ca_is_alloc(h))
                FAIL(-16, "an allocated block is still on a free list");
            if (ca_size_class(ca_size(h)) != c)
                FAIL(-17, "a free block is on the wrong size class's list");
            if (n->prev != previous)
                FAIL(-18, "a free list's back pointer is wrong");
            previous = n;
        }
    }
    if (on_lists != free_in_heap)
        FAIL(-19, "a free block is missing from every free list and can never be reused");
    if (on_lists != H.stats.free_blocks)
        FAIL(-20, "the count of free blocks disagrees with the statistics");

    /* --- large mappings */
    size_t large = 0;
    const ca_large_view *previous = NULL;
    for (const ca_large_view *l = ca__large_head(); l; l = l->next) {
        if (++large > H.stats.large_count)
            FAIL(-21, "the large-allocation list has a cycle or a stale entry");
        if (l->prev != previous)
            FAIL(-22, "a large allocation's back pointer is wrong");
        uint64_t *h = (uint64_t *)&l->header;
        if ((*h & (CA_FLAG_ALLOC | CA_FLAG_LARGE)) != (CA_FLAG_ALLOC | CA_FLAG_LARGE))
            FAIL(-23, "a large allocation has lost its flags");
        if (*h != *ca_ftr(h))
            FAIL(-24, "a large allocation's header and footer disagree");
        previous = l;
    }
    if (large != H.stats.large_count)
        FAIL(-25, "the number of large allocations disagrees with the statistics");

    /* --- the cache of freed large mappings */
    size_t cached_bytes = 0;
    for (int i = 0; ca__large_cached(i); i++) {
        const ca_large_view *l = ca__large_cached(i);
        if (l->header != CA_FLAG_LARGE)
            FAIL(-26, "a cached large mapping is marked allocated, or was written to after free");
        if (l->bytes % 4096)
            FAIL(-27, "a cached large mapping has a size that is not a whole number of pages");
        for (const ca_large_view *live = ca__large_head(); live; live = live->next)
            if (live == l) FAIL(-28, "a large mapping is both live and cached");
        cached_bytes += (size_t)l->bytes;
    }
    if (cached_bytes != ca__large_cached_bytes())
        FAIL(-29, "the cached byte count disagrees with the cache's contents");

    if (why) *why = "consistent";
    return 0;
}
