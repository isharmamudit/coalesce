#!/usr/bin/env python3
"""
Build the fuzzer once per injected bug and confirm that every one is caught.

A fuzzer that never fails proves nothing on its own: it might simply be
unable to see the class of bug it is meant to catch. Each CA_BUG_* guard in
src/coalesce.c reintroduces a mistake a real allocator could make. If the
fuzzer passes with one of them compiled in, that is a hole in the testing,
and this script exits non-zero.
"""
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")

BUGS = [
    ("NO_MERGE_NEXT",   "free never merges with the block after it"),
    ("NO_MERGE_PREV",   "free never merges with the block before it"),
    ("FORGET_FOOTER",   "block size leaves no room for the footer"),
    ("STALE_LIST",      "an allocated block is left on its free list"),
    ("WRONG_CLASS",     "free blocks are filed under the wrong size class"),
    ("GROW_NO_REMOVE",  "in-place realloc swallows a block still on a list"),
    ("SHRINK_NO_MERGE", "shrinking realloc leaves two free blocks adjacent"),
    ("SHORT_COPY",      "a moving realloc copies only half the contents"),
    ("CALLOC_NO_ZERO",  "calloc skips zeroing, relying on fresh pages"),
]

CC = os.environ.get("CC", "cc")
FLAGS = ["-O1", "-g", "-std=c11", "-D_DEFAULT_SOURCE", "-D_DARWIN_C_SOURCE",
         "-I" + os.path.join(ROOT, "include"), "-I" + os.path.join(ROOT, "src")]
SOURCES = [os.path.join(ROOT, f) for f in ("tests/fuzz.c", "src/coalesce.c", "src/check.c")]


def main() -> int:
    os.makedirs(BUILD, exist_ok=True)
    caught = 0
    print(f"{'bug':<17} {'what it breaks':<50} result")
    for name, what in BUGS:
        exe = os.path.join(BUILD, f"fuzz-{name.lower()}")
        subprocess.run([CC, *FLAGS, f"-DCA_BUG_{name}", "-o", exe, *SOURCES], check=True)
        start = time.time()
        try:
            run = subprocess.run([exe, "--seeds", "20", "--ops", "20000", "--quiet"],
                                 capture_output=True, text=True, timeout=120)
            code, detail = run.returncode, (run.stderr.strip().splitlines() or [""])[0]
        except subprocess.TimeoutExpired:
            code, detail = -1, "hung - counted as caught, since a real run would never finish"
        seconds = time.time() - start
        if code != 0:
            caught += 1
            if code < 0 and not detail:
                # A crash is a catch, but it says something broke, not what.
                # Replay the same seed with the heap checked after every
                # single operation, to see whether the checker can name the
                # bug before the allocator trips over it.
                replay = subprocess.run([exe, "--seed", "1", "--ops", "20000",
                                         "--check-every", "1", "--quiet"],
                                        capture_output=True, text=True, timeout=300)
                named = (replay.stderr.strip().splitlines() or [""])[0]
                if replay.returncode > 0 and named:
                    detail = f"crashed with signal {-code}; checked every op: {named}"
                else:
                    detail = f"crashed with signal {-code}, and crashes even when checked every op"
            print(f"{name:<17} {what:<50} caught in {seconds:.1f}s")
            print(f"{'':<17}   {detail[:150]}")
        else:
            print(f"{name:<17} {what:<50} SURVIVED")
    print(f"\n{caught} of {len(BUGS)} injected bugs caught")
    return 0 if caught == len(BUGS) else 1


if __name__ == "__main__":
    sys.exit(main())
