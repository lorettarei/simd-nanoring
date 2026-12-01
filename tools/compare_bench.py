#!/usr/bin/env python3
"""Compare the median times of two benchmarks.md files, row by row.

Used to check run-to-run reproducibility: run run_experiments twice with
--out a.md / --out b.md, then

    tools/compare_bench.py a.md b.md --threshold 5

exits 1 if any configuration's median differs by more than the threshold (%).
"""
import argparse
import re
import sys

BLOCK = re.compile(r"<!-- BENCH:(\w+):BEGIN -->\n(.*?)<!-- BENCH:\1:END -->", re.S)


def medians(path):
    """{(section, config): median_ms} for every table with a 'Median (ms)' column."""
    out = {}
    for key, body in BLOCK.findall(open(path).read()):
        lines = [l for l in body.splitlines() if l.startswith("|")]
        if not lines:
            continue
        header = [c.strip() for c in lines[0].strip("|").split("|")]
        if "Median (ms)" in header:
            col = header.index("Median (ms)")
        elif key == "latency":
            col = header.index("Median of runs (ns)")
        else:
            continue
        for row in lines[2:]:
            cells = [c.strip() for c in row.strip("|").split("|")]
            out[(key, cells[0])] = float(cells[col].replace(",", ""))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--threshold", type=float, default=5.0, help="max allowed |diff| in %%")
    ap.add_argument("--include-latency", action="store_true",
                    help="also check latency percentiles (tails are noisy; off by default)")
    args = ap.parse_args()

    a, b = medians(args.a), medians(args.b)
    worst = 0.0
    failed = []
    print(f"{'section':<10} {'configuration':<42} {'A':>10} {'B':>10} {'diff':>8}")
    for k in a:
        if k not in b:
            continue
        va, vb = a[k], b[k]
        d = 100.0 * (vb - va) / va if va else 0.0
        checked = k[0] != "latency" or args.include_latency
        flag = ""
        if checked and abs(d) > args.threshold:
            flag = "  <-- over"
            failed.append(k)
        if checked:
            worst = max(worst, abs(d))
        print(f"{k[0]:<10} {k[1]:<42} {va:>10.2f} {vb:>10.2f} {d:>+7.1f}%{flag}"
              + ("" if checked else "  (not checked)"))

    print(f"\nworst |diff| = {worst:.1f}%  (threshold {args.threshold}%), "
          f"{len(failed)} configuration(s) over")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
