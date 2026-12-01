#!/bin/bash
set -e
cd "$(dirname "$0")"

echo "=== Building SIMD NanoRing ==="
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)"

echo ""
echo "=== Running Pipeline Demo ==="
./build/simd_nanoring 4 20000000

echo ""
echo "=== Running Experiment Suite (writes benchmarks.md) ==="
./build/run_experiments "$@"

echo ""
echo "=== Updating README tables from benchmarks.md ==="
python3 tools/update_readme.py
