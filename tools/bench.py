#!/usr/bin/env python3
"""
Drive build/bench: every workload, every allocator, repeated, medians taken.

Timing runs touch only the ends of each block so the allocator's work is not
buried under memset. Footprint runs touch every byte, so the resident set
reflects what each allocator actually had to hold.
"""
import json
import os
import platform
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BENCH = os.path.join(ROOT, "build", "bench")
REPEATS = int(os.environ.get("REPEATS", "7"))


def run(alloc, workload, full=False):
    cmd = [BENCH, "--alloc", alloc, "--workload", workload] + (["--full-touch"] if full else [])
    return json.loads(subprocess.run(cmd, check=True, capture_output=True, text=True).stdout)


def machine():
    cc = subprocess.run(["cc", "--version"], capture_output=True, text=True).stdout.splitlines()[0]
    cpu = platform.machine()
    if sys.platform == "darwin":
        cpu = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"],
                             capture_output=True, text=True).stdout.strip() or cpu
    return {"os": f"{platform.system()} {platform.release()}", "cpu": cpu, "compiler": cc}


def main():
    workloads = subprocess.run([BENCH, "--list"], check=True, capture_output=True, text=True).stdout.split()
    results = []
    allocs = ["system", "coalesce", "harness"]
    for w in workloads:
        row = {"workload": w}
        for a in allocs:               # warm-up, discarded
            run(a, w)
        samples = {a: [] for a in allocs}
        # Interleaved, so drift - thermal, or landing on an efficiency core -
        # lands on every allocator alike instead of on whichever ran last.
        for _ in range(REPEATS):
            for a in allocs:
                r = run(a, w)
                samples[a].append(r["ns_per_op"])
                row["ops"] = r["ops"]
        for a in allocs:
            row[a] = statistics.median(samples[a])
            row[a + "_spread"] = (max(samples[a]) - min(samples[a])) / row[a]
        for a in ("system", "coalesce"):
            f = run(a, w, full=True)
            row[f"{a}_rss"] = f["rss_peak"]
            row[f"{a}_held"] = f["held_peak"]
            row["requested_peak"] = f["requested_peak"]
        results.append(row)
        print(f"  measured {w}", file=sys.stderr)

    mib = lambda b: b / (1 << 20)
    # Own cost is reported in nanoseconds, not as a ratio. Where glibc's own
    # cost is indistinguishable from the harness, a ratio divides by nearly
    # zero - the first run reported coalesce as 848 times slower on fifo.
    print(f"\n{'workload':<15}{'total ns/op':>20}{'harness':>9}{'own cost, ns/op':>20}  {'worst':>6}   {'peak resident, MiB':>26}")
    print(f"{'':<15}{'system':>10}{'coalesce':>10}{'':>9}{'system':>10}{'coalesce':>10}  {'spread':>6}   {'asked   system  coalesce':>26}")
    for r in results:
        r["system_own"] = max(0.0, r["system"] - r["harness"])
        r["coalesce_own"] = max(0.0, r["coalesce"] - r["harness"])
        spread = max(r["system_spread"], r["coalesce_spread"], r["harness_spread"])
        print(f"{r['workload']:<15}{r['system']:>10.1f}{r['coalesce']:>10.1f}{r['harness']:>9.1f}"
              f"{r['system_own']:>10.1f}{r['coalesce_own']:>10.1f}  {spread:>5.0%}   "
              f"{mib(r['requested_peak']):>9.1f}{mib(r['system_rss']):>9.1f}{mib(r['coalesce_rss']):>10.1f}")

    os.makedirs(os.path.join(ROOT, "docs"), exist_ok=True)
    with open(os.path.join(ROOT, "docs", "bench.json"), "w") as f:
        json.dump({"machine": machine(), "repeats": REPEATS, "results": results}, f, indent=2)
        f.write("\n")
    print(f"\n{machine()['cpu']}, {machine()['os']}; median of {REPEATS}", file=sys.stderr)


if __name__ == "__main__":
    main()
