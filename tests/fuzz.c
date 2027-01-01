/*
 * The fuzzer.
 *
 * Runs random sequences of malloc, calloc, realloc and free. Every block is
 * filled with a byte pattern derived from its slot and a generation counter,
 * so a block that was handed out twice, overwritten by a neighbour, or moved
 * without its contents shows up as a pattern mismatch - not just a crash,
 * and not just when the damage happens to land on a header.
 *
 * Alongside the patterns, the heap checker and a direct overlap test run
 * every few hundred operations. Each failure names its seed and operation
 * number, so it can be replayed exactly with --seed.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coalesce.h"

enum { SLOTS = 1500 };

static unsigned long long check_every = 250;

typedef struct {
    unsigned char *ptr;
    size_t size;
    uint32_t tag;
} slot;

static slot slots[SLOTS];
static uint64_t rng;
static uint32_t generation;

static uint64_t next_random(void) {
    uint64_t z = (rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static size_t below(size_t n) { return (size_t)(next_random() % n); }

/* Mostly small, with a long tail: the mix real programs produce. */
static size_t random_size(void) {
    size_t roll = below(100);
    if (roll < 60) return below(128) + 1;
    if (roll < 85) return below(4096) + 1;
    if (roll < 97) return below(100000) + 1;
    return below(500000) + 128 * 1024;   /* the large-mapping path */
}

static unsigned char pattern(uint32_t tag, size_t k) {
    return (unsigned char)((tag * 2654435761u) >> 24) ^ (unsigned char)(k * 31);
}

static void fill(slot *s) {
    for (size_t k = 0; k < s->size; k++) s->ptr[k] = pattern(s->tag, k);
}

/* First byte that does not match, or SIZE_MAX if the block is intact. */
static size_t damaged(const slot *s, size_t upto) {
    for (size_t k = 0; k < upto; k++) {
        if (s->ptr[k] != pattern(s->tag, k)) return k;
    }
    return SIZE_MAX;
}

typedef struct { uintptr_t lo, hi; } span;

static int by_address(const void *a, const void *b) {
    uintptr_t x = ((const span *)a)->lo, y = ((const span *)b)->lo;
    return (x > y) - (x < y);
}

static int overlapping(void) {
    static span spans[SLOTS];
    int n = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (slots[i].ptr) {
            spans[n].lo = (uintptr_t)slots[i].ptr;
            spans[n].hi = spans[n].lo + slots[i].size;
            n++;
        }
    }
    qsort(spans, (size_t)n, sizeof spans[0], by_address);
    for (int i = 1; i < n; i++) {
        if (spans[i].lo < spans[i - 1].hi) return 1;
    }
    return 0;
}

typedef struct {
    unsigned long long ops, allocs, reallocs, frees, checks;
    size_t peak_heap, peak_live;
} totals;

#define FAIL(...)                                                            \
    do {                                                                     \
        fprintf(stderr, "seed %llu, op %llu: ", (unsigned long long)seed, op); \
        fprintf(stderr, __VA_ARGS__);                                        \
        fprintf(stderr, "\n");                                               \
        return 1;                                                            \
    } while (0)

static int run(uint64_t seed, unsigned long long ops, totals *t) {
    ca_reset();
    memset(slots, 0, sizeof slots);
    rng = seed;
    generation = (uint32_t)seed;

    unsigned long long op;
    for (op = 0; op < ops; op++) {
        slot *s = &slots[below(SLOTS)];
        t->ops++;

        if (!s->ptr) {
            s->size = random_size();
            s->tag = ++generation;
            int zeroed = below(8) == 0;
            s->ptr = zeroed ? ca_calloc(1, s->size) : ca_malloc(s->size);
            if (!s->ptr) FAIL("allocation of %zu bytes failed", s->size);
            if ((uintptr_t)s->ptr % 16) FAIL("misaligned pointer %p", (void *)s->ptr);
            if (ca_usable_size(s->ptr) < s->size) FAIL("usable size below the request");
            if (zeroed) {
                for (size_t k = 0; k < s->size; k++)
                    if (s->ptr[k]) FAIL("calloc returned a non-zero byte at %zu of %zu", k, s->size);
            }
            fill(s);
            t->allocs++;
        } else {
            size_t bad = damaged(s, s->size);
            if (bad != SIZE_MAX) FAIL("block of %zu bytes corrupted at byte %zu", s->size, bad);

            if (below(10) < 3) {
                size_t fresh = random_size();
                unsigned char *moved = ca_realloc(s->ptr, fresh);
                if (!moved) FAIL("realloc to %zu bytes failed", fresh);
                s->ptr = moved;
                size_t kept = fresh < s->size ? fresh : s->size;
                bad = damaged(s, kept);
                if (bad != SIZE_MAX)
                    FAIL("realloc from %zu to %zu lost byte %zu", s->size, fresh, bad);
                s->size = fresh;
                s->tag = ++generation;
                fill(s);
                t->reallocs++;
            } else {
                ca_free(s->ptr);
                s->ptr = NULL;
                t->frees++;
            }
        }

        if (op % check_every == 0) {
            const char *why = NULL;
            if (ca_check(&why) != 0) FAIL("heap check: %s", why);
            if (overlapping()) FAIL("two live blocks overlap");
            t->checks++;
        }
    }

    /* Everything back, and the heap must return to a single empty arena. */
    for (int i = 0; i < SLOTS; i++) {
        if (slots[i].ptr) {
            size_t bad = damaged(&slots[i], slots[i].size);
            if (bad != SIZE_MAX) FAIL("block corrupted at byte %zu during teardown", bad);
            ca_free(slots[i].ptr);
            slots[i].ptr = NULL;
        }
    }
    ca_stats st;
    ca_get_stats(&st);
    const char *why = NULL;
    if (ca_check(&why) != 0) FAIL("heap check after teardown: %s", why);
    if (st.live_bytes != 0) FAIL("%zu bytes still counted live after freeing everything", st.live_bytes);
    if (st.large_count != 0) FAIL("%zu large mappings leaked", st.large_count);
    if (st.chunk_count > 1) FAIL("%zu arenas left after freeing everything", st.chunk_count);
    if (st.free_blocks != st.chunk_count) FAIL("an empty arena is not one single free block");

    if (st.peak_heap > t->peak_heap) t->peak_heap = st.peak_heap;
    if (st.peak_live > t->peak_live) t->peak_live = st.peak_live;
    return 0;
}

int main(int argc, char **argv) {
    unsigned long long seeds = 50, ops = 20000;
    long long only = -1;
    int quiet = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seeds") && i + 1 < argc) seeds = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ops") && i + 1 < argc) ops = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) only = strtoll(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--check-every") && i + 1 < argc) check_every = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else {
            fprintf(stderr, "usage: fuzz [--seeds N] [--ops N] [--seed S] [--check-every N] [--quiet]\n");
            return 2;
        }
    }

    if (check_every == 0) check_every = 1;
    totals t = {0};
    unsigned long long first = only >= 0 ? (unsigned long long)only : 1;
    unsigned long long last = only >= 0 ? first : seeds;
    for (unsigned long long seed = first; seed <= last; seed++) {
        if (run(seed, ops, &t)) return 1;
    }
    ca_reset();
    if (!quiet) {
        printf("%llu seeds, %llu operations: %llu allocations, %llu reallocs, %llu frees\n",
               last - first + 1, t.ops, t.allocs, t.reallocs, t.frees);
        printf("heap checked %llu times, every block's contents verified before each free or move\n",
               t.checks);
        printf("largest heap %.1f MiB, largest live set %.1f MiB, no corruption found\n",
               (double)t.peak_heap / (1 << 20), (double)t.peak_live / (1 << 20));
    }
    return 0;
}
