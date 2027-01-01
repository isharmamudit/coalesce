# coalesce

A memory allocator written from scratch in C: `malloc`, `free`, `realloc` and
`calloc` on top of nothing but `mmap`. No dependencies. About 460 lines of
allocator, and 150 more for a checker whose only job is to prove it wrong.

It is slower than glibc's allocator on six of the seven workloads below. This
README explains where, by how much, and why, because that turned out to be more
interesting than the allocator itself.

<p align="center">
  <img src="docs/bench.svg" alt="Benchmark against glibc malloc: per-operation cost on a log scale, and peak resident memory relative to what was requested" width="100%">
</p>

---

## How it works

Memory comes from the OS in 1 MiB arenas. Inside an arena, blocks sit end to
end, and every block carries its size in a word at **both** ends:

```
... | footer of previous | HEADER | payload ................ | FOOTER | header of next | ...
```

The footer is the whole trick. To find out whether the block physically before
this one is free, read the word just below our header. Without it, merging
backwards would mean walking the arena from the start. (This is Knuth's
boundary tag, from 1968.)

- **Fifteen segregated free lists**, one per power-of-two size class, so a
  search rarely looks at more than a handful of candidates. Within the first
  class it compares up to 16 fits and takes the tightest.
- **Immediate coalescing.** Every `free` merges with free neighbours on the
  spot, which maintains the invariant everything else relies on: no two free
  blocks are ever adjacent.
- **In-place `realloc`.** Growing into a free neighbour, or shrinking and giving
  the tail back, avoids the copy.
- **Large requests** (over 128 KiB) get a mapping of their own. Freed mappings go
  into a small cache, at most 8 entries and 32 MiB, rather than straight back to
  the OS.
- Empty arenas are unmapped, except the last one, so a program that allocates and
  frees a single object does not map and unmap an arena every time.

It is **single-threaded**, and says so in the header. There is no lock anywhere.
Adding a global one would have made the comparison with glibc meaningless,
because glibc's per-thread caches exist precisely so it doesn't need one.

## How it is checked

AddressSanitizer cannot help with an allocator like this. ASan works by
interposing on `malloc`; this memory comes straight from `mmap`, so ASan sees one
large valid mapping and nothing inside it. The allocator needs its own checking.

**`ca_check()`** walks every arena block by block, then every free list node by
node, and cross-checks the two views against each other and against the
statistics: header equals footer, sizes aligned, no adjacent free blocks, every
free block on exactly one list and in the right size class, back pointers
consistent, arena prologues and epilogues intact. It validates that a list
pointer lands inside an arena *before* following it, so a corrupted heap produces
an error message rather than a segfault in the checker.

**The fuzzer** runs random `malloc`/`calloc`/`realloc`/`free` sequences and
fills every block with a byte pattern unique to that allocation. Before any block
is freed or moved, its whole pattern is verified. That catches a block handed out
twice, overwritten by a neighbour, or moved without its contents, even when the
damage misses every header. The heap checker and a direct overlap test run
every 250 operations.

```
200 seeds, 4,000,000 operations, heap checked 16,000 times, no corruption
```

A fuzzer that finds nothing proves nothing until you have seen it find something.
So nine realistic allocator bugs can be compiled in, and `make mutants` builds the
fuzzer once per bug and fails unless every one is caught:

| injected bug | what caught it |
|---|---|
| `free` never merges with the next block | heap check: two free blocks are adjacent (op 750) |
| `free` never merges with the previous block | heap check: two free blocks are adjacent (op 1,250) |
| block size leaves no room for the footer | usable size below the request (op 1) |
| allocated block left on its free list | crash; checked every op: more list entries than free blocks (op 1) |
| free blocks filed under the wrong size class | crash; checked every op: block on the wrong class's list (op 40) |
| in-place `realloc` swallows a block still on a list | crash; checked every op: header and footer disagree (op 948) |
| shrinking `realloc` leaves two free blocks adjacent | heap check: two free blocks are adjacent (op 2,000) |
| moving `realloc` copies only half the contents | pattern check: realloc from 41 to 80 bytes lost byte 24 (op 40) |
| `calloc` skips zeroing, relying on fresh pages | calloc returned a non-zero byte (op 97) |

**9 of 9 caught.** Three were only caught by a crash at the default cadence.
A crash counts, but it says something broke rather than what. All three corrupt a
free list's pointers, and the allocator follows the garbage pointer before the
next scheduled check. So the harness replays every crash with the heap checked
after every single operation. The checker names all three before the crash.

The tests and the fuzzer also run under ASan and UBSan in CI. They can't see
inside the arenas, but they do watch the allocator's own code for misaligned
loads, overflow and bad shifts.

## How fast it is

Run in CI against glibc's allocator on an x86-64 Linux runner, built with gcc 15.2: CPU time, median of seven
interleaved runs. [Raw numbers](docs/bench.json) from
[this run](https://github.com/isharmamudit/coalesce/actions/runs/53157399602).

| workload | glibc own cost | coalesce own cost | peak resident, glibc | peak resident, coalesce | asked for |
|---|--:|--:|--:|--:|--:|
| small-churn: 3M ops, 16–256 B, random order | 6.7 ns | 28.9 ns | 1.2 MiB | 1.3 MiB | 0.7 MiB |
| mixed-churn: 1M ops, 16 B–32 KiB | 60.5 ns | 108.6 ns | 24.7 MiB | 24.8 MiB | 21.8 MiB |
| lifo: allocate 5,000, free in reverse | 12.6 ns | 35.1 ns | 1.7 MiB | 1.8 MiB | 1.3 MiB |
| fifo: a queue of 5,000 | 5.9 ns | 22.1 ns | 1.9 MiB | 1.8 MiB | 1.3 MiB |
| realloc-grow: 64 buffers growing by 24 B | 104.4 ns | **62.4 ns** | 1.0 MiB | 1.0 MiB | 0.5 MiB |
| fragmentation: free every other block, then ask bigger | 37.2 ns | 45.6 ns | 35.1 MiB | 35.1 MiB | 20.8 MiB |
| large: 150 KiB–1 MiB | 575 ns | 1,846 ns | 14.0 MiB | 14.9 MiB | 12.9 MiB |

"Own cost" is total time per operation minus the cost of the benchmark harness
itself (random numbers, the slot array, touching the memory), measured with an
allocator that does no work at all.

**Where it loses, and why.** On small objects glibc is between 2.8 and 4.3
times cheaper. Its fast path is a per-size thread cache: a singly linked list of up to
seven recently freed chunks, pushed and popped with no merging, no footer writes
and no searching. Every `free` here merges with its neighbours, rewrites two
boundary tags and relinks a doubly linked list. Every `malloc` searches and
splits.

**The result I didn't expect.** That work is supposed to buy a smaller heap, and
it doesn't. Peak resident memory is within 0.1 MiB of glibc's on six workloads,
including the one built to fragment the heap. glibc defers much of its merging (its thread
cache and fastbins never merge at all) and gets the same footprint for a fraction
of the time. On these workloads, immediate
coalescing is a cost that doesn't pay for itself.

**On large blocks** the gap is 3×, even though the mapping cache serves 81% of
this workload's large requests without a fresh `mmap`. The likely reason is
documented glibc behaviour that lets it avoid `mmap` almost entirely: when it frees a mapped chunk, it raises its mapping threshold to
that size, so later requests of that size come from the ordinary heap.

**Where it wins.** `realloc-grow` is 40% cheaper, because a buffer growing a
little at a time usually finds a free neighbour to expand into and never gets
copied. This one is noisier than the rest (a 26% spread between runs) but came
out ahead in every CI run.

## Things that went wrong

Almost everything that went wrong today was in the measuring, not the allocator.

**The development machine could not be benchmarked.** The first local run
reported the system allocator at 264 ns per operation on a workload where it had
measured 47 a few minutes earlier, with a spread between runs of over 26,000%.
The load average was 278: a virtual machine was using two full cores. I switched
from wall time to CPU time, which a process does not accumulate while waiting for
a core, but that was still unstable: a contended machine executes each
instruction more slowly, and this one has efficiency cores as well. So every
number above comes from a CI runner, where anyone can rerun it.

**My first floor wasn't a floor.** To subtract the harness's own cost, I first
used a bump allocator that never reuses memory, on the reasoning that nothing
could be faster. It was slower than both real allocators on two workloads,
because never reusing memory means page-faulting fresh memory on every
allocation, and that costs more than reuse. The floor is now a small ring that
was faulted in before timing began.

**Peak RSS read zero.** `getrusage` reports a high-water mark for the whole
process. On the Linux runner, start-up had already set it higher than the small
workloads ever reached, so their footprint read as 0.0 MiB, and one workload
showed 12.5 MiB resident with 21.8 MiB live and every byte written. Footprint is
now sampled every 256 operations, and cross-checked against what each allocator
reports holding from the OS (`mallinfo2`, `malloc_zone_statistics`, or its own
statistics).

**The benchmark was billing glibc for its own bookkeeping.** The harness's slot
arrays came from `calloc`, which put up to 4 MiB of benchmark state on the system
allocator's account in every run. They now live in a mapping of their own.

**A ratio divided by nothing.** I first reported own cost as a ratio, and one
workload came out at 848×. glibc's own cost on that workload is
indistinguishable from the harness, so the ratio was dividing by almost zero.
Comparing two CI runs showed that this part wobbles (glibc's cost on one workload
read 7.1 ns, then 3.6) while coalesce's stayed put (33.8, then 31.8). So the table
gives nanoseconds.

## Running it

```sh
make test        # 22 unit tests, including four that corrupt the heap on purpose
make fuzz        # 200 seeds x 20,000 operations
make sanitize    # both of the above under ASan and UBSan
make mutants     # the nine injected bugs
make bench       # against your system allocator; writes docs/bench.json
python3 tools/chart.py   # redraws docs/bench.svg from docs/bench.json
```

CI builds with gcc and clang under `-Werror`, on Linux and macOS, and runs all
of the above.

## What I'd do next

A per-size cache in front of the free lists, like glibc's, so that most
operations never touch a boundary tag. The footprint numbers suggest this would
cost nothing in memory. After that, `madvise(MADV_FREE)` on cached large mappings,
so the cache stops pinning pages the program has finished with.

## Credit

Boundary tags are Knuth's, from *The Art of Computer Programming*, volume 1.
Segregated free lists and the overall shape are the design taught in Bryant and
O'Hallaron's *Computer Systems: A Programmer's Perspective*, and are the lineage
of Doug Lea's dlmalloc, which glibc's allocator descends from. The comparison is
against the descendant of the design this copies, so it should lose, and it does.

## Licence

MIT. Day 15 of a 365-day build streak.
