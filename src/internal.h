/* Shared between the allocator and its heap checker. Not a public header. */
#ifndef COALESCE_INTERNAL_H
#define COALESCE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include "coalesce.h"

/*
 * Every block carries its size in a word at each end - a header before the
 * payload and a footer after it. The footer is what makes coalescing cheap:
 * to find out whether the block physically before this one is free, read the
 * word immediately below our header. Without it, merging backwards would mean
 * walking the heap from the start.
 *
 *   ... | footer of previous | HEADER | payload ... | FOOTER | header of next | ...
 *
 * Sizes are always a multiple of 16, so the low four bits of the word are
 * free to hold flags.
 */

#define CA_ALIGNMENT   16u
#define CA_WORD        ((size_t)sizeof(uint64_t))   /* 8 */
#define CA_MIN_BLOCK   32u   /* header + two list pointers + footer */
#define CA_CLASSES     15
#define CA_CHUNK       (1u << 20)        /* 1 MiB arenas */
#define CA_LARGE       (128u * 1024u)    /* above this, give it its own mapping */

#define CA_FLAG_ALLOC  0x1u
#define CA_FLAG_LARGE  0x2u
#define CA_FLAG_MASK   0xFu

typedef struct ca_node {
    struct ca_node *prev;
    struct ca_node *next;
} ca_node;

typedef struct ca_chunk {
    struct ca_chunk *next;
    size_t bytes;            /* total mapping size */
} ca_chunk;

typedef struct {
    ca_node  *classes[CA_CLASSES];
    ca_chunk *chunks;
    ca_stats  stats;
    int       started;
} ca_heap;

extern ca_heap ca_the_heap;

/* --- word accessors -------------------------------------------------- */

static inline uint64_t *ca_hdr(void *payload) {
    return (uint64_t *)payload - 1;
}
static inline void *ca_payload(uint64_t *h) {
    return (void *)(h + 1);
}
static inline size_t ca_size(const uint64_t *h) {
    return (size_t)(*h & ~(uint64_t)CA_FLAG_MASK);
}
static inline int ca_is_alloc(const uint64_t *h) {
    return (int)(*h & CA_FLAG_ALLOC);
}
static inline int ca_is_large(const uint64_t *h) {
    return (int)((*h & CA_FLAG_LARGE) != 0);
}
static inline uint64_t *ca_ftr(uint64_t *h) {
    return (uint64_t *)((char *)h + ca_size(h) - CA_WORD);
}
static inline void ca_set(uint64_t *h, size_t size, unsigned flags) {
    *h = (uint64_t)size | flags;
    *ca_ftr(h) = (uint64_t)size | flags;
}
static inline uint64_t *ca_next_block(uint64_t *h) {
    return (uint64_t *)((char *)h + ca_size(h));
}
/* Valid only when the preceding word is a real footer, which the chunk's
 * prologue guarantees for every block inside a chunk. */
static inline uint64_t *ca_prev_block(uint64_t *h) {
    uint64_t *prev_footer = h - 1;
    size_t size = (size_t)(*prev_footer & ~(uint64_t)CA_FLAG_MASK);
    return (uint64_t *)((char *)h - size);
}

/* Smallest class whose blocks are all at least `size`, used when inserting;
 * searching starts here and walks upward. */
int ca_size_class(size_t size);

/* Large-allocation bookkeeping, for the checker. */
const void *ca__large_head(void);
const void *ca__large_cached(int i);
size_t ca__large_cached_bytes(void);

#endif /* COALESCE_INTERNAL_H */
