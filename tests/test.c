/*
 * Unit tests. Each test starts from an empty heap and ends by asking the
 * heap checker whether it left anything inconsistent behind.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coalesce.h"
#include "internal.h"

static int failures;
static int checks;
static const char *current;

#define EXPECT(cond)                                                          \
    do {                                                                      \
        checks++;                                                             \
        if (!(cond)) {                                                        \
            failures++;                                                       \
            fprintf(stderr, "  FAIL %s (line %d): %s\n", current, __LINE__, #cond); \
        }                                                                     \
    } while (0)

static void heap_ok(void) {
    const char *why = NULL;
    int rc = ca_check(&why);
    checks++;
    if (rc != 0) {
        failures++;
        fprintf(stderr, "  FAIL %s: heap check %d: %s\n", current, rc, why);
    }
}

static ca_stats stats(void) {
    ca_stats s;
    ca_get_stats(&s);
    return s;
}

#define TEST(name) static void name(void)

/* ----------------------------------------------------------------------- */

TEST(returns_aligned_usable_memory) {
    for (size_t size = 1; size <= 4096; size = size * 3 / 2 + 1) {
        unsigned char *p = ca_malloc(size);
        EXPECT(p != NULL);
        EXPECT((uintptr_t)p % 16 == 0);
        EXPECT(ca_usable_size(p) >= size);
        memset(p, 0xAB, size);
        ca_free(p);
    }
    heap_ok();
}

TEST(zero_bytes_gives_distinct_pointers) {
    void *a = ca_malloc(0);
    void *b = ca_malloc(0);
    EXPECT(a != NULL && b != NULL && a != b);
    ca_free(a);
    ca_free(b);
    ca_free(NULL);   /* must be a no-op */
    heap_ok();
}

TEST(live_blocks_never_overlap) {
    enum { N = 500 };
    unsigned char *p[N];
    size_t size[N];
    for (int i = 0; i < N; i++) {
        size[i] = (size_t)(i * 37 % 700) + 1;
        p[i] = ca_malloc(size[i]);
        memset(p[i], i & 0xFF, size[i]);
    }
    for (int i = 0; i < N; i++) {
        for (size_t k = 0; k < size[i]; k++) {
            if (p[i][k] != (unsigned char)(i & 0xFF)) {
                EXPECT(!"a block was overwritten by another");
                goto done;
            }
        }
    }
done:
    for (int i = 0; i < N; i++) ca_free(p[i]);
    heap_ok();
}

TEST(freeing_neighbours_merges_them) {
    void *a = ca_malloc(100);
    void *b = ca_malloc(100);
    void *c = ca_malloc(100);
    void *guard = ca_malloc(100);   /* keeps c's right neighbour allocated */

    size_t before = stats().free_blocks;
    ca_free(a);
    ca_free(c);
    /* Two separate holes: b is still allocated between them, and guard
     * stops c from merging into the arena's free tail. */
    EXPECT(stats().free_blocks == before + 2);
    ca_free(b);
    /* Freeing b bridges the gap, and all three become one block. */
    EXPECT(stats().free_blocks == before + 1);
    heap_ok();

    /* The merged hole must be able to satisfy a request that none of the
     * three pieces could have satisfied alone. */
    void *big = ca_malloc(300);
    EXPECT(big == a);
    ca_free(big);
    ca_free(guard);
    heap_ok();
}

TEST(freed_memory_is_reused) {
    void *a = ca_malloc(200);
    void *keep = ca_malloc(16);
    ca_free(a);
    void *b = ca_malloc(200);
    EXPECT(a == b);
    ca_free(b);
    ca_free(keep);
    heap_ok();
}

TEST(realloc_grows_in_place_into_a_free_neighbour) {
    char *p = ca_malloc(64);
    strcpy(p, "kept across the resize");
    char *q = ca_realloc(p, 4000);
    EXPECT(q == p);   /* nothing after it, so it should not have moved */
    EXPECT(strcmp(q, "kept across the resize") == 0);
    ca_free(q);
    heap_ok();
}

TEST(realloc_preserves_contents_when_it_has_to_move) {
    unsigned char *p = ca_malloc(100);
    void *wall = ca_malloc(100);   /* blocks in-place growth */
    for (int i = 0; i < 100; i++) p[i] = (unsigned char)i;
    unsigned char *q = ca_realloc(p, 5000);
    EXPECT(q != p);
    int intact = 1;
    for (int i = 0; i < 100; i++) intact &= (q[i] == (unsigned char)i);
    EXPECT(intact);
    ca_free(q);
    ca_free(wall);
    heap_ok();
}

TEST(realloc_shrinks_in_place_and_returns_the_tail) {
    void *p = ca_malloc(4000);
    void *wall = ca_malloc(16);
    size_t live = stats().live_bytes;
    void *q = ca_realloc(p, 100);
    EXPECT(q == p);
    EXPECT(stats().live_bytes < live);
    ca_free(q);
    ca_free(wall);
    heap_ok();
}

TEST(realloc_edge_cases_follow_the_standard) {
    void *p = ca_realloc(NULL, 50);    /* same as malloc */
    EXPECT(p != NULL);
    void *q = ca_realloc(p, 0);        /* frees, returns NULL */
    EXPECT(q == NULL);
    EXPECT(stats().live_bytes == 0);
    heap_ok();
}

TEST(calloc_zeroes_memory_that_was_dirty) {
    unsigned char *p = ca_malloc(512);
    void *wall = ca_malloc(16);
    memset(p, 0xFF, 512);
    ca_free(p);
    unsigned char *z = ca_calloc(64, 8);
    EXPECT(z == p);   /* reuse the dirty block, or this test proves nothing */
    int zero = 1;
    for (int i = 0; i < 512; i++) zero &= (z[i] == 0);
    EXPECT(zero);
    ca_free(z);
    ca_free(wall);
    heap_ok();
}

TEST(impossible_requests_fail_cleanly) {
    errno = 0;
    EXPECT(ca_malloc(SIZE_MAX) == NULL);
    EXPECT(errno == ENOMEM);
    errno = 0;
    EXPECT(ca_calloc(SIZE_MAX / 2, 3) == NULL);   /* the multiply overflows */
    EXPECT(errno == ENOMEM);
    errno = 0;
    void *p = ca_malloc(10);
    EXPECT(ca_realloc(p, SIZE_MAX) == NULL);
    EXPECT(errno == ENOMEM);
    ca_free(p);   /* the original must still be valid */
    heap_ok();
}

TEST(large_requests_get_their_own_mapping) {
    size_t heap = stats().heap_bytes;
    unsigned char *p = ca_malloc(1u << 20);   /* 1 MiB, above the 128 KiB cut-off */
    EXPECT(p != NULL);
    EXPECT((uintptr_t)p % 16 == 0);
    EXPECT(stats().large_count == 1);
    memset(p, 7, 1u << 20);
    heap_ok();
    ca_free(p);
    EXPECT(stats().large_count == 0);
    EXPECT(stats().large_cached == 1);    /* held for reuse, not unmapped */
    heap_ok();

    /* A similar request reuses the cached mapping instead of a new one. */
    void *q = ca_malloc(900000);
    EXPECT(q == p);
    EXPECT(stats().large_cached == 0);
    ca_free(q);

    /* A much smaller one must not: it would waste most of the mapping. */
    void *r = ca_malloc(200000);
    EXPECT(r != p);
    ca_free(r);

    ca_reset();
    EXPECT(stats().heap_bytes == 0);
    (void)heap;
    heap_ok();
}

TEST(the_large_cache_is_bounded) {
    enum { N = 20 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = ca_malloc(3u << 20);   /* 3 MiB each */
    for (int i = 0; i < N; i++) ca_free(p[i]);
    ca_stats st = stats();
    EXPECT(st.large_cached <= 8);
    EXPECT(st.heap_bytes <= CA_CHUNK + (32u << 20) + 8 * 4096);
    heap_ok();
}

TEST(realloc_crosses_between_arena_and_large) {
    unsigned char *p = ca_malloc(1000);
    for (int i = 0; i < 1000; i++) p[i] = (unsigned char)(i * 7);
    unsigned char *q = ca_realloc(p, 300000);   /* into a large mapping */
    EXPECT(stats().large_count == 1);
    int intact = 1;
    for (int i = 0; i < 1000; i++) intact &= (q[i] == (unsigned char)(i * 7));
    EXPECT(intact);
    unsigned char *r = ca_realloc(q, 500);      /* and back into an arena */
    EXPECT(stats().large_count == 0);
    for (int i = 0; i < 500; i++) intact &= (r[i] == (unsigned char)(i * 7));
    EXPECT(intact);
    ca_free(r);
    heap_ok();
}

TEST(empty_arenas_go_back_except_the_last) {
    enum { N = 40 };
    void *p[N];
    for (int i = 0; i < N; i++) p[i] = ca_malloc(100000);   /* about 4 MB: several arenas */
    EXPECT(stats().chunk_count >= 3);
    for (int i = 0; i < N; i++) ca_free(p[i]);
    EXPECT(stats().chunk_count == 1);
    EXPECT(stats().heap_bytes == CA_CHUNK);
    heap_ok();
}

TEST(size_classes_are_monotonic) {
    int last = -1, ordered = 1;
    for (size_t s = CA_MIN_BLOCK; s < (1u << 22); s += 16) {
        int c = ca_size_class(s);
        if (c < last || c < 0 || c >= CA_CLASSES) { ordered = 0; break; }
        last = c;
    }
    EXPECT(ordered);
    EXPECT(ca_size_class(32) == 0);
    EXPECT(ca_size_class(63) == 0);
    EXPECT(ca_size_class(64) == 1);
}

/* The class computation was a loop and is now a bit trick. Pin the two as
 * identical for every block size the allocator can produce, and well past. */
static int size_class_by_loop(size_t size) {
    int c = 0;
    size_t s = CA_MIN_BLOCK;
    while (c < CA_CLASSES - 1 && (s << 1) <= size) { s <<= 1; c++; }
    return c;
}

TEST(size_class_matches_its_definition) {
    int same = 1;
    for (size_t s = CA_MIN_BLOCK; s <= (64u << 20); s += (s < 65536 ? 16 : 4096)) {
        if (ca_size_class(s) != size_class_by_loop(s)) { same = 0; break; }
    }
    EXPECT(same);
    EXPECT(ca_size_class(SIZE_MAX) == CA_CLASSES - 1);
}

TEST(statistics_balance) {
    void *p[100];
    for (int i = 0; i < 100; i++) p[i] = ca_malloc((size_t)i * 10 + 1);
    EXPECT(stats().alloc_count == 100);
    EXPECT(stats().live_bytes > 0);
    size_t peak = stats().peak_live;
    for (int i = 0; i < 100; i++) ca_free(p[i]);
    EXPECT(stats().free_count == 100);
    EXPECT(stats().live_bytes == 0);
    EXPECT(stats().peak_live == peak);
    heap_ok();
}

/* --- the checker has to catch things, or the fuzzer proves nothing ---- */

static int check_fails_with(const char *fragment) {
    const char *why = NULL;
    int rc = ca_check(&why);
    if (rc == 0) return 0;
    return strstr(why, fragment) != NULL;
}

TEST(checker_catches_an_overflow_into_the_next_header) {
    unsigned char *a = ca_malloc(40);
    void *b = ca_malloc(40);
    size_t usable = ca_usable_size(a);
    memset(a, 0x41, usable + 8);   /* eight bytes too far: over a's footer */
    EXPECT(check_fails_with("header and footer disagree"));
    (void)b;
    ca_reset();
}

TEST(checker_catches_a_corrupted_free_list) {
    void *a = ca_malloc(100);
    void *guard = ca_malloc(100);
    ca_free(a);
    ((ca_node *)a)->next = (ca_node *)(uintptr_t)0x1000;   /* a use-after-free write */
    EXPECT(check_fails_with("outside every arena"));
    (void)guard;
    ca_reset();
}

TEST(checker_catches_a_missed_merge) {
    void *a = ca_malloc(100);
    void *b = ca_malloc(100);
    void *guard = ca_malloc(100);
    ca_free(a);
    /* Mark b free by hand without merging it, as a broken ca_free would. */
    uint64_t *h = ca_hdr(b);
    ca_set(h, ca_size(h), 0);
    EXPECT(check_fails_with("two free blocks are adjacent"));
    (void)guard;
    ca_reset();
}

TEST(checker_catches_a_double_free) {
    void *a = ca_malloc(100);
    void *b = ca_malloc(100);
    void *guard = ca_malloc(100);
    ca_free(b);
    /* Rewrite b's header as allocated, then free it again: the same block is
     * now threaded onto a list twice. */
    uint64_t *h = ca_hdr(b);
    ca_set(h, ca_size(h), CA_FLAG_ALLOC);
    ca_free(b);
    const char *why = NULL;
    EXPECT(ca_check(&why) != 0);
    (void)a; (void)guard;
    ca_reset();
}

/* ----------------------------------------------------------------------- */

#define RUN(name)                \
    do {                         \
        current = #name;         \
        ca_reset();              \
        name();                  \
    } while (0)

int main(void) {
    RUN(returns_aligned_usable_memory);
    RUN(zero_bytes_gives_distinct_pointers);
    RUN(live_blocks_never_overlap);
    RUN(freeing_neighbours_merges_them);
    RUN(freed_memory_is_reused);
    RUN(realloc_grows_in_place_into_a_free_neighbour);
    RUN(realloc_preserves_contents_when_it_has_to_move);
    RUN(realloc_shrinks_in_place_and_returns_the_tail);
    RUN(realloc_edge_cases_follow_the_standard);
    RUN(calloc_zeroes_memory_that_was_dirty);
    RUN(impossible_requests_fail_cleanly);
    RUN(large_requests_get_their_own_mapping);
    RUN(the_large_cache_is_bounded);
    RUN(realloc_crosses_between_arena_and_large);
    RUN(empty_arenas_go_back_except_the_last);
    RUN(size_classes_are_monotonic);
    RUN(size_class_matches_its_definition);
    RUN(statistics_balance);
    RUN(checker_catches_an_overflow_into_the_next_header);
    RUN(checker_catches_a_corrupted_free_list);
    RUN(checker_catches_a_missed_merge);
    RUN(checker_catches_a_double_free);
    ca_reset();

    if (failures) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("22 tests, %d checks, all passed\n", checks);
    return 0;
}
