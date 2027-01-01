/*
 * coalesce - a memory allocator written from scratch.
 *
 * Single-threaded by design. There is no lock anywhere in here, so calling
 * into it from two threads at once will corrupt the heap. That is a real
 * limitation and not an oversight: adding a global lock would have made the
 * benchmarks against the system allocator meaningless, because the system
 * allocator's per-thread caches exist precisely to avoid that lock.
 */
#ifndef COALESCE_H
#define COALESCE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The allocation interface. Semantics follow the C standard's malloc family. */
void *ca_malloc(size_t size);
void  ca_free(void *ptr);
void *ca_realloc(void *ptr, size_t size);
void *ca_calloc(size_t count, size_t size);

/* The usable size of a block, which may exceed what was asked for. */
size_t ca_usable_size(const void *ptr);

/* Return every chunk to the operating system. Invalidates all live pointers. */
void ca_reset(void);

typedef struct {
    size_t live_bytes;    /* payload currently handed out */
    size_t heap_bytes;    /* total obtained from the OS */
    size_t peak_live;
    size_t peak_heap;
    size_t alloc_count;
    size_t free_count;
    size_t chunk_count;   /* mmap'd arenas */
    size_t large_count;   /* allocations served by their own mapping */
    size_t large_cached;  /* freed large mappings held for reuse */
    size_t free_blocks;   /* blocks currently on a free list */
} ca_stats;

void ca_get_stats(ca_stats *out);

/*
 * Walk the entire heap and verify every invariant. Returns 0 if the heap is
 * consistent, and otherwise a negative code; pass a non-NULL `why` to receive
 * a description of the first problem found.
 *
 * This is the allocator's own conscience. AddressSanitizer cannot help here:
 * it works by interposing on malloc, and the memory this allocator hands out
 * comes straight from mmap, so ASan sees one enormous valid mapping and
 * nothing inside it.
 */
int ca_check(const char **why);

#ifdef __cplusplus
}
#endif

#endif /* COALESCE_H */
