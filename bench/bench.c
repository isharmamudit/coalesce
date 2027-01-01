/*
 * One benchmark run: one allocator, one workload, one process.
 *
 * Each run is a separate process so the peak resident set belongs to that
 * run alone. tools/bench.py drives it, repeats each configuration, and takes
 * medians. Both allocators see exactly the same sequence of requests: the
 * random stream is seeded identically and never depends on the addresses
 * that come back.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>

#include "coalesce.h"

typedef struct {
    const char *name;
    void *(*alloc)(size_t);
    void (*release)(void *);
    void *(*resize)(void *, size_t);
} allocator;

/*
 * The harness floor. It hands out slots from a small ring that was faulted
 * in before timing began, wrapping around when it runs out - so blocks
 * overlap, which is fine, because the harness only ever writes one byte at
 * each end. It does no bookkeeping and never touches a cold page, so its
 * time per operation is what the benchmark loop itself costs: random
 * numbers, the slot array, the writes.
 *
 * My first floor was a bump allocator that never reused anything. It was
 * slower than both real allocators on two workloads, because never reusing
 * memory means page-faulting fresh memory on every allocation. Reuse is
 * cheaper than that, so it was not a floor at all.
 */
#define RING_BYTES (4u << 20)
static char *ring, *ring_at;
static void ring_init(void) {
    ring = mmap(NULL, RING_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ring == MAP_FAILED) { perror("mmap"); exit(1); }
    memset(ring, 0, RING_BYTES);
    ring_at = ring;
}
static void *ring_alloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (n > RING_BYTES) return NULL;
    if ((size_t)(ring + RING_BYTES - ring_at) < n) ring_at = ring;
    void *p = ring_at;
    ring_at += n;
    return p;
}
static void ring_free(void *p) { (void)p; }
static void *ring_realloc(void *p, size_t n) { (void)p; return ring_alloc(n); }

static const allocator SYSTEM   = { "system",   malloc,     free,      realloc };
static const allocator COALESCE = { "coalesce", ca_malloc,  ca_free,   ca_realloc };
static const allocator HARNESS  = { "harness",  ring_alloc, ring_free, ring_realloc };

static const allocator *A;
static int full_touch;
static uint64_t rng = 0x5eed;
static size_t requested_live, requested_peak;
static unsigned long long ops;

static uint64_t next_random(void) {
    uint64_t z = (rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static size_t between(size_t lo, size_t hi) { return lo + (size_t)(next_random() % (hi - lo + 1)); }

/* Sizes spread evenly across orders of magnitude, as real programs tend to. */
static size_t log_uniform(size_t lo, size_t hi) {
    double a = (double)lo, b = (double)hi;
    double u = (double)(next_random() >> 11) / (double)(1ull << 53);
    return (size_t)(a * __builtin_pow(b / a, u));
}

/* Touch the memory, or the OS never backs it and the resident set says
 * nothing. Timing runs touch the ends; footprint runs touch every byte. */
static void touch(void *p, size_t n) {
    if (full_touch) memset(p, 0x5A, n);
    else { ((volatile char *)p)[0] = 1; ((volatile char *)p)[n - 1] = 1; }
}

static void *get(size_t n) {
    void *p = A->alloc(n);
    if (!p) { fprintf(stderr, "allocation failed\n"); exit(1); }
    touch(p, n);
    requested_live += n;
    if (requested_live > requested_peak) requested_peak = requested_live;
    ops++;
    return p;
}
static void put(void *p, size_t n) {
    A->release(p);
    requested_live -= n;
    ops++;
}

/* --- workloads ----------------------------------------------------- */

typedef struct { void *p; size_t n; } obj;

static void churn(size_t slots, unsigned long long steps, size_t lo, size_t hi, int logscale) {
    obj *o = calloc(slots, sizeof *o);
    for (unsigned long long i = 0; i < steps; i++) {
        obj *s = &o[next_random() % slots];
        if (s->p) { put(s->p, s->n); s->p = NULL; }
        else { s->n = logscale ? log_uniform(lo, hi) : between(lo, hi); s->p = get(s->n); }
    }
    for (size_t i = 0; i < slots; i++) if (o[i].p) put(o[i].p, o[i].n);
    free(o);
}

static void small_churn(void) { churn(10000, 3000000, 16, 256, 0); }
static void mixed_churn(void) { churn(10000, 1000000, 16, 32768, 1); }

static void lifo(void) {
    enum { N = 5000, ROUNDS = 300 };
    obj *o = calloc(N, sizeof *o);
    for (int r = 0; r < ROUNDS; r++) {
        for (int i = 0; i < N; i++) { o[i].n = between(16, 512); o[i].p = get(o[i].n); }
        for (int i = N - 1; i >= 0; i--) put(o[i].p, o[i].n);
    }
    free(o);
}

static void fifo(void) {
    enum { N = 5000 };
    obj *o = calloc(N, sizeof *o);
    for (int i = 0; i < N; i++) { o[i].n = between(16, 512); o[i].p = get(o[i].n); }
    for (unsigned long long i = 0; i < 1500000; i++) {
        obj *s = &o[i % N];   /* the oldest */
        put(s->p, s->n);
        s->n = between(16, 512);
        s->p = get(s->n);
    }
    for (int i = 0; i < N; i++) put(o[i].p, o[i].n);
    free(o);
}

/* Many buffers growing a little at a time, interleaved, so in-place growth
 * is possible only when the allocator has left room. */
static void realloc_grow(void) {
    enum { LIVE = 64, ROUNDS = 400, STEP = 24, MAX = 8192 };
    for (int r = 0; r < ROUNDS; r++) {
        obj b[LIVE] = {{0}};
        for (size_t len = STEP; len <= MAX; len += STEP) {
            for (int i = 0; i < LIVE; i++) {
                void *q = A->resize(b[i].p, len);
                if (!q) { fprintf(stderr, "realloc failed\n"); exit(1); }
                ((volatile char *)q)[len - 1] = 1;
                requested_live += len - b[i].n;
                if (requested_live > requested_peak) requested_peak = requested_live;
                b[i].p = q; b[i].n = len;
                ops++;
            }
        }
        for (int i = 0; i < LIVE; i++) put(b[i].p, b[i].n);
    }
}

/* The textbook fragmentation trap: fill memory with small blocks, free every
 * other one, then ask for blocks too large to fit in any of the holes. */
static void fragmentation(void) {
    enum { SMALL = 200000, LARGE = 60000 };
    obj *s = calloc(SMALL, sizeof *s), *l = calloc(LARGE, sizeof *l);
    for (int i = 0; i < SMALL; i++) { s[i].n = 64; s[i].p = get(64); }
    for (int i = 0; i < SMALL; i += 2) { put(s[i].p, 64); s[i].p = NULL; }
    for (int i = 0; i < LARGE; i++) { l[i].n = 256; l[i].p = get(256); }
    for (int i = 1; i < SMALL; i += 2) put(s[i].p, 64);
    for (int i = 0; i < LARGE; i++) put(l[i].p, 256);
    free(s); free(l);
}

static void large(void) { churn(32, 40000, 150000, 1000000, 1); }

static const struct { const char *name; void (*run)(void); } WORKLOADS[] = {
    { "small-churn",   small_churn },
    { "mixed-churn",   mixed_churn },
    { "lifo",          lifo },
    { "fifo",          fifo },
    { "realloc-grow",  realloc_grow },
    { "fragmentation", fragmentation },
    { "large",         large },
};

static size_t peak_rss(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
#ifdef __APPLE__
    return (size_t)u.ru_maxrss;            /* bytes on macOS */
#else
    return (size_t)u.ru_maxrss * 1024;     /* kilobytes on Linux */
#endif
}

int main(int argc, char **argv) {
    const char *alloc = NULL, *workload = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--alloc") && i + 1 < argc) alloc = argv[++i];
        else if (!strcmp(argv[i], "--workload") && i + 1 < argc) workload = argv[++i];
        else if (!strcmp(argv[i], "--full-touch")) full_touch = 1;
        else if (!strcmp(argv[i], "--list")) {
            for (size_t k = 0; k < sizeof WORKLOADS / sizeof WORKLOADS[0]; k++) puts(WORKLOADS[k].name);
            return 0;
        }
    }
    if (!alloc || !workload) {
        fprintf(stderr, "usage: bench --alloc system|coalesce|harness --workload NAME [--full-touch] | --list\n");
        return 2;
    }
    if (!strcmp(alloc, "system")) A = &SYSTEM;
    else if (!strcmp(alloc, "coalesce")) A = &COALESCE;
    else if (!strcmp(alloc, "harness")) { A = &HARNESS; ring_init(); }
    else { fprintf(stderr, "unknown allocator %s\n", alloc); return 2; }

    for (size_t k = 0; k < sizeof WORKLOADS / sizeof WORKLOADS[0]; k++) {
        if (strcmp(WORKLOADS[k].name, workload)) continue;
        size_t baseline = peak_rss();
        /* CPU time, not wall time: on a busy machine a process spends much
         * of its wall time waiting for a core, and that wait says nothing
         * about the allocator. CPU time counts only work this process did,
         * in user space and in the kernel (so mmap and page faults count). */
        struct timespec t0, t1;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t0);
        WORKLOADS[k].run();
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t1);
        double seconds = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        ca_stats st;
        ca_get_stats(&st);
        printf("{\"workload\":\"%s\",\"alloc\":\"%s\",\"ops\":%llu,\"seconds\":%.6f,"
               "\"ns_per_op\":%.2f,\"rss_added\":%zu,\"requested_peak\":%zu,\"heap_peak\":%zu}\n",
               workload, A->name, ops, seconds, seconds * 1e9 / (double)ops,
               peak_rss() > baseline ? peak_rss() - baseline : 0,
               requested_peak, A == &COALESCE ? st.peak_heap : 0);
        return 0;
    }
    fprintf(stderr, "no workload named %s\n", workload);
    return 2;
}
