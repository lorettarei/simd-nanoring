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
echo "=== ITCH replay report (writes itch_report.md) ==="
REAL=$(ls data/*.NASDAQ_ITCH50 2>/dev/null | head -1 || true)
if [ -n "$REAL" ]; then
    ./build/itch_replay "$REAL" --verify --pipeline --markdown itch_report.md --label "real NASDAQ TotalView-ITCH 5.0"
else
    SYN=data/synthetic_zipf1.1.itch
    ARGS="--messages 5000000 --symbols 2000 --zipf 1.1 --seed 42"
    mkdir -p data
    [ -f "$SYN" ] || ./build/make_itch "$SYN" $ARGS
    ./build/itch_replay "$SYN" --verify --pipeline --markdown itch_report.md --label "synthetic: make_itch $ARGS"
fi

echo ""
echo "=== Updating README tables from benchmarks.md + itch_report.md ==="
python3 tools/update_readme.py
