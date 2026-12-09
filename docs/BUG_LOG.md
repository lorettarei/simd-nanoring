# Bug Log

Every bug found while adding verification, with how it was found and how it was fixed. Each fix has a test that fails on the old code.

## Correctness bugs (found by the test suite)

### 1. Price levels silently dropped beyond 256 per side

- **Symptom:** On a deep book, orders past the 256th distinct price were stored in the order map but missing from the levels, so depth and BBO were wrong once the top levels emptied.
- **Cause:** Levels were a fixed `std::array<PriceLevel, 256>`, and `add_to_levels` did `if (count >= MAX_LEVELS) return;`. The BBO was still updated from the incoming price, so BBO and levels could disagree.
- **Found by:** `book_deeper_than_fixed_level_array` (1,000 bid levels → only 256 present). The `deep` fuzz scenario reaches more than 1,000 levels.
- **Fix:** Levels are a sorted `std::vector` with 256 reserved; deeper books grow instead of dropping data.

### 2. Partial executions decremented the level's order count

- **Symptom:** After a partial fill, a level reported one order fewer than it had. In the `crowded` scenario the count underflowed to 4,294,967,289.
- **Cause:** `remove_from_levels` always did `order_count--` when shares remained, even though the partially filled order was still resting.
- **Found by:** differential fuzz (`typical`, first full compare: `orders=1` vs reference `orders=2`), then pinned by `book_partial_execute_keeps_order_count`.
- **Fix:** Callers pass `order_done` (full fill, delete, replace). The count drops only when an order leaves, and the level is removed when its last order goes.

### 3. Flat hash map could hold the same key twice

- **Symptom:** After erase + re-insert in a collision chain, `size()` was 2 for one key, and erasing it left a stale copy that `find` still returned.
- **Cause:** `insert` stopped at the first non-occupied slot, *including tombstones*, without checking whether the key already existed further along the probe run.
- **Found by:** `flat_map_update_after_tombstone_does_not_duplicate`, and `flat_map_random_ops_match_unordered_map` (size 551 vs 550).
- **Fix:** see #4 — tombstones were removed entirely.

### 4. Flat hash map lookups degraded ~1,000x under churn

- **Symptom:** After 2M insert/erase pairs in a 65K-slot map holding almost nothing, 100K lookup misses took **4.0 s** (~40 µs each).
- **Cause:** Erase left tombstones that were never reclaimed, and the load-factor check counted only live entries. EMPTY slots disappeared over time, so each miss scanned nearly the whole table. A real ITCH day has millions of adds and deletes per active symbol, so this would hit in production.
- **Found by:** `flat_map_tombstones_do_not_degrade_lookups`. The first version churned only 4x the capacity, left ~2% of slots empty, and passed. Raising the churn to 32x exposed it, which shows a too-weak test can hide a bug.
- **Fix:** Backward-shift deletion. On erase, later entries in the probe run move back into the hole when their home slot allows it. There are no tombstones, so no duplicates (#3), no degradation, and no cleanup rehash causing latency spikes.

### 5. Decoder read `order_ref` in the wrong byte order

- **Symptom:** A spec-encoded order reference `0x0102030405060708` decoded as `0x0807060504030201`.
- **Cause:** ITCH integers are big-endian. Prices and shares were byte-swapped, but the 8-byte order references (Add, Execute, Delete, Replace, both refs of Replace) were loaded with a plain `memcpy`. The benchmark data was built with the same mistake, so nothing noticed.
- **Found by:** `decoder_matches_itch_spec`, which encodes messages byte-for-byte from the ITCH 5.0 spec instead of reusing the project's own structs.
- **Fix:** `load_u64_be` (`__builtin_bswap64`) on every path: stream decode, NEON, AVX2, and the scalar tail. Benchmark/demo inputs now store references big-endian.

### 6. Shard hash put every symbol on the same thread

- **Symptom:** With generator symbols `S0000000`…`S0000063`, the 4-thread demo sent all 2M messages to thread 1; the other three did nothing.
- **Cause:** `shard = (key * golden) ^ ((key * golden) >> 33)`, then `% n`. The low bits of the product depend only on the low bits of the key, and the `>> 33` only brings in key bits 0–34. Keys that differ only in their last bytes (common for tickers sharing a prefix) all landed on one shard. The original hand-picked tickers happened to differ in their first byte, which hid this.
- **Found by:** running the pipeline demo on the new generator's symbols. The sharding-consistency test had passed, because it checks correctness, not balance.
- **Fix:** One `shard_for()` with a full 64-bit avalanche (murmur3 fmix64). It replaces three copies of the old hash: broadcast pipeline, routed pipeline, and the benchmark's pre-partitioning. `shard_for_spreads_symbols` fails on the old hash.

## Measurement bugs (found while making benchmarks repeatable)

### 7. Journal benchmark consumers never read the payload

- **Cause:** `volatile auto& p = journal.get_payload(i); (void)p;` performs no load in C++ (a discarded volatile class-type glvalue is not accessed). GCC warns about this; Clang does not.
- **Found by:** a GCC `-Werror` build in CI.
- **Effect:** The naive journal looked ~4.5x faster than it is, and the batched speedup was understated. Fixed by checksumming one field of every payload.

### 8. Every shard manager allocated ~12 GB

- **Cause:** 512 books per manager × a 1M-slot (24 MB) order map each, all zero-filled at construction. The 8-thread pipeline asked for ~96 GB on a 36 GB machine, so benchmarks ran under memory compression and swap.
- **Found by:** the repeated-run harness taking 170 s for a 2M-message suite; a sampling profile showed time inside `std::vector<LiveOrder>::resize`.
- **Fix:** Order maps start at 16 slots; books that receive orders reserve the full size, before timing when symbols are pre-registered.

### 9. Synthetic benchmark flow was ~40% no-ops

- **Cause:** Every generated message got a fresh order reference, so Execute / Delete / Replace never matched a live order.
- **Effect:** Book throughput looked about 2x higher than it is with a valid flow.
- **Fix:** `OrderFlowGenerator`, shared by tests and benchmarks.

### 10. `benchmarks.md` was written outside the repository

- **Cause:** The output path was hard-coded as `../benchmarks.md`, relative to the working directory; `run.sh` runs from the repo root.
- **Effect:** README and `benchmarks.md` drifted apart (~30% different numbers).
- **Fix:** Default path from CMake's source dir; README tables are generated from `benchmarks.md` and checked in CI.

## Found while moving to real ITCH data

### 11. One order map per symbol would need ~200 GB on a real day

- **Cause:** Each `OrderBook` owned a 1M-slot (24 MB) order map. That was fine for 64 synthetic symbols, but a real ITCH day has ~8,800 symbols: ~200 GB. Shards were also capped at 512 symbols and silently dropped messages for the rest.
- **Found by:** sizing the design against the real feed before downloading it.
- **Fix:** One order map per *shard* (ITCH order references are unique for the whole day), and a price-level-only book per symbol found by `stock_locate`. Memory now scales with live orders. Messages for an order are matched by reference, and a message whose `stock_locate` disagrees with its order's Add is counted (`locate_mismatch`) instead of trusted.

### 12. The old decoder silently skipped what it did not understand

- **Cause:** `decode_stream` handled 4 of the 23 ITCH 5.0 message types and skipped every other type, wrong lengths included, without a trace. On a real file that would have dropped `F` (Add with MPID), `C` (Execute with price) and `X` (Cancel) — all of which change the book.
- **Fix:** `itch_codec.h` validates every message against its spec length and throws on unknown types, wrong lengths, and truncation. All book-affecting types (A F E C X D U) are handled. The parser is tested against a hand-written byte encoding of the spec, not against the project's own encoder.

### 13. Sanitizer runs that were not sanitized

- **Symptom:** The "ASan" and "TSan" suites passed suspiciously fast (0.3 s instead of ~3 s).
- **Cause:** macOS had purged the week-old `/tmp/build-asan` and `/tmp/build-tsan`. Reconfiguring them with `cmake -S . -B ...` recreated plain Release builds, because the `-DNANORING_SANITIZE` flag was not passed again. Every test "passed under sanitizers" without any instrumentation.
- **Found by:** the run time, then `nm` showing no `__asan_report*` / `__tsan_*` symbols. CI was unaffected because it always configures from scratch with the flag.
- **Fix:** Re-ran with the flag and checked the instrumentation is present; all suites pass instrumented. Also tightened the corrupted-file test to pass only when the verifier reports the injected faults: a sanitizer abort used to satisfy `WILL_FAIL` too.
- **Lesson:** verify that the verification ran.
