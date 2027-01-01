# coalesce

A memory allocator written from scratch in C: `malloc`, `free`, `realloc` and
`calloc` on top of nothing but `mmap`. No dependencies, about 450 lines for the
allocator and 150 for the checker that keeps it honest.

Benchmarks against the system allocator are run by CI on every push; results
follow once the first run completes.

## Licence

MIT. Day 15 of a 365-day build streak.
