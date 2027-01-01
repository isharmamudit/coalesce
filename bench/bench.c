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

#include <fcntl.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

#include "coalesce.h"

typedef struct {
    const char *name;
    void *(*alloc)(size_t);
    void (*release)(void *);
    void *(*resize)(void *, size_t);
} allocator;

static const allocator *A;
static int full_touch;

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

/* --- footprint ------------------------------------------------------
 *
 * Peak RSS from getrusage looked like the obvious measure and was wrong:
 * it is a high-water mark for the whole process, and when start-up had
 * already touched more memory than a small workload ever does, the
 * workload's own peak vanished under it and read as zero. So footprint is
 * sampled instead, two ways: the resident set as it is right now, and the
 * bytes each allocator says it is holding from the operating system.
 */
static size_t current_rss(void) {
#ifdef __APPLE__
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return (size_t)info.resident_size;
#else
    static int fd = -1;
    char buf[128];
    if (fd < 0) fd = open("/proc/self/statm", O_RDONLY);
    ssize_t k = fd < 0 ? -1 : pread(fd, buf, sizeof buf - 1, 0);
    if (k <= 0) return 0;
    buf[k] = 0;
    unsigned long total = 0, resident = 0;
    if (sscanf(buf, "%lu %lu", &total, &resident) != 2) return 0;
    return (size_t)resident * (size_t)sysconf(_SC_PAGESIZE);
#endif
}

static int is_coalesce;
static int is_system;

static size_t held_from_os(void) {
    if (is_coalesce) {
        ca_stats st;
        ca_get_stats(&st);
        return st.heap_bytes;
    }
    if (is_system) {
#ifdef __APPLE__
        malloc_statistics_t ms;
        malloc_zone_statistics(NULL, &ms);
        return ms.size_allocated;
#elif defined(__GLIBC__)
        struct mallinfo2 mi = mallinfo2();
        return mi.arena + mi.hblkhd;
#endif
    }
    return 0;
}

static size_t rss_base, rss_peak, held_base, held_peak;

static void sample(void) {
    size_t r = current_rss(), h = held_from_os();
    if (r > rss_peak) rss_peak = r;
    if (h > held_peak) held_peak = h;
}

static void *get(size_t n) {
    void *p = A->alloc(n);
    if (!p) { fprintf(stderr, "allocation failed\n"); exit(1); }
    touch(p, n);
    requested_live += n;
    if (requested_live > requested_peak) requested_peak = requested_live;
    if (full_touch && (++ops & 255) == 0) sample();
    else if (!full_touch) ops++;
    return p;
}
static void put(void *p, size_t n) {
    if (full_touch && (ops & 255) == 0) sample();   /* just before the free, at the local peak */
    A->release(p);
    requested_live -= n;
    ops++;
}

/* --- workloads ----------------------------------------------------- */

typedef struct { void *p; size_t n; } obj;

/* The harness's own bookkeeping lives in a mapping of its own, so neither
 * allocator is charged for it. It used to come from calloc, which put four
 * megabytes of slot arrays on the system allocator's bill in every run. */
static obj *scratch(size_t count) {
    void *m = mmap(NULL, count * sizeof(obj), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) { perror("mmap"); exit(1); }
    return m;
}
static void unscratch(obj *o, size_t count) { munmap(o, count * sizeof(obj)); }

static void churn(size_t slots, unsigned long long steps, size_t lo, size_t hi, int logscale) {
    obj *o = scratch(slots);
    for (unsigned long long i = 0; i < steps; i++) {
        obj *s = &o[next_random() % slots];
        if (s->p) { put(s->p, s->n); s->p = NULL; }
        else { s->n = logscale ? log_uniform(lo, hi) : between(lo, hi); s->p = get(s->n); }
    }
    for (size_t i = 0; i < slots; i++) if (o[i].p) put(o[i].p, o[i].n);
    unscratch(o, slots);
}

static void small_churn(void) { churn(10000, 3000000, 16, 256, 0); }
static void mixed_churn(void) { churn(10000, 1000000, 16, 32768, 1); }

static void lifo(void) {
    enum { N = 5000, ROUNDS = 300 };
    obj *o = scratch(N);
    for (int r = 0; r < ROUNDS; r++) {
        for (int i = 0; i < N; i++) { o[i].n = between(16, 512); o[i].p = get(o[i].n); }
        for (int i = N - 1; i >= 0; i--) put(o[i].p, o[i].n);
    }
    unscratch(o, N);
}

static void fifo(void) {
    enum { N = 5000 };
    obj *o = scratch(N);
    for (int i = 0; i < N; i++) { o[i].n = between(16, 512); o[i].p = get(o[i].n); }
    for (unsigned long long i = 0; i < 1500000; i++) {
        obj *s = &o[i % N];   /* the oldest */
        put(s->p, s->n);
        s->n = between(16, 512);
        s->p = get(s->n);
    }
    for (int i = 0; i < N; i++) put(o[i].p, o[i].n);
    unscratch(o, N);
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
                if ((++ops & 255) == 0 && full_touch) sample();
            }
        }
        for (int i = 0; i < LIVE; i++) put(b[i].p, b[i].n);
    }
}

/* The textbook fragmentation trap: fill memory with small blocks, free every
 * other one, then ask for blocks too large to fit in any of the holes. */
static void fragmentation(void) {
    enum { SMALL = 200000, LARGE = 60000 };
    obj *s = scratch(SMALL), *l = scratch(LARGE);
    for (int i = 0; i < SMALL; i++) { s[i].n = 64; s[i].p = get(64); }
    for (int i = 0; i < SMALL; i += 2) { put(s[i].p, 64); s[i].p = NULL; }
    for (int i = 0; i < LARGE; i++) { l[i].n = 256; l[i].p = get(256); }
    for (int i = 1; i < SMALL; i += 2) put(s[i].p, 64);
    for (int i = 0; i < LARGE; i++) put(l[i].p, 256);
    unscratch(s, SMALL); unscratch(l, LARGE);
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
    if (!strcmp(alloc, "system")) { A = &SYSTEM; is_system = 1; }
    else if (!strcmp(alloc, "coalesce")) { A = &COALESCE; is_coalesce = 1; }
    else if (!strcmp(alloc, "harness")) { A = &HARNESS; ring_init(); }
    else { fprintf(stderr, "unknown allocator %s\n", alloc); return 2; }

    for (size_t k = 0; k < sizeof WORKLOADS / sizeof WORKLOADS[0]; k++) {
        if (strcmp(WORKLOADS[k].name, workload)) continue;
        size_t baseline = peak_rss();
        rss_base = current_rss();
        held_base = held_from_os();
        rss_peak = rss_base;
        held_peak = held_base;
        /* CPU time, not wall time: on a busy machine a process spends much
         * of its wall time waiting for a core, and that wait says nothing
         * about the allocator. CPU time counts only work this process did,
         * in user space and in the kernel (so mmap and page faults count). */
        struct timespec t0, t1;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t0);
        WORKLOADS[k].run();
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t1);
        if (full_touch) sample();
        double seconds = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        ca_stats st;
        ca_get_stats(&st);
        printf("{\"workload\":\"%s\",\"alloc\":\"%s\",\"ops\":%llu,\"seconds\":%.6f,"
               "\"ns_per_op\":%.2f,\"maxrss_added\":%zu,\"rss_peak\":%zu,\"held_peak\":%zu,"
               "\"requested_peak\":%zu,\"heap_peak\":%zu}\n",
               workload, A->name, ops, seconds, seconds * 1e9 / (double)ops,
               peak_rss() > baseline ? peak_rss() - baseline : 0,
               rss_peak - rss_base, held_peak - held_base,
               requested_peak, A == &COALESCE ? st.peak_heap : 0);
        return 0;
    }
    fprintf(stderr, "no workload named %s\n", workload);
    return 2;
}
