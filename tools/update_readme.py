#!/usr/bin/env python3
"""Copy generated benchmark tables from benchmarks.md into README.md.

benchmarks.md (written by run_experiments) and itch_report.md (written by
`itch_replay --markdown`) are the single sources of truth.
Every block delimited by

    <!-- BENCH:<key>:BEGIN -->
    ...
    <!-- BENCH:<key>:END -->

in README.md is replaced by the block with the same key in a source file.
Never edit the numbers inside those blocks in README.md by hand.

usage: tools/update_readme.py [--bench FILE]... [--readme README.md] [--check]
  --bench   source file(s); default: benchmarks.md and itch_report.md
  --check   exit 1 if README.md is out of date instead of rewriting it (for CI)
"""
import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BLOCK = re.compile(r"<!-- BENCH:(\w+):BEGIN -->\n(.*?)<!-- BENCH:\1:END -->", re.S)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bench", action="append", type=pathlib.Path)
    ap.add_argument("--readme", default=ROOT / "README.md", type=pathlib.Path)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    sources = args.bench or [p for p in (ROOT / "benchmarks.md", ROOT / "itch_report.md") if p.exists()]
    bench = {}
    for src in sources:
        bench.update({m.group(1): m.group(2) for m in BLOCK.finditer(src.read_text())})
    names = ", ".join(p.name for p in sources)
    readme = args.readme.read_text()

    missing = []

    def substitute(m: re.Match) -> str:
        key = m.group(1)
        if key not in bench:
            missing.append(key)
            return m.group(0)
        return f"<!-- BENCH:{key}:BEGIN -->\n{bench[key]}<!-- BENCH:{key}:END -->"

    updated, count = BLOCK.subn(substitute, readme)

    if missing:
        print(f"error: README blocks not found in {names}: {', '.join(missing)}",
              file=sys.stderr)
        return 1
    unused = sorted(set(bench) - {k for k, _ in BLOCK.findall(readme)})
    if unused:
        print(f"note: {names} blocks not shown in README: {', '.join(unused)}")

    if args.check:
        if updated != readme:
            print("README.md is out of date; run tools/update_readme.py", file=sys.stderr)
            return 1
        print(f"README.md up to date ({count} blocks)")
        return 0

    args.readme.write_text(updated)
    print(f"README.md: updated {count} blocks from {names}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
