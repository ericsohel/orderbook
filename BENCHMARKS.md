# Benchmarks log

Every M5 experiment lands here, including the ones that lose — a measured
negative result is a result. Hardware for every entry: Apple M5 (arm64),
Apple clang 21, `-O3 -DNDEBUG`; the mixed workload is `make -C cpp bench`
(2M ops, seed 42, median of 5 runs), the replay is the full 2019-12-30 ITCH
day (`cpp/replay_bin data/12302019.NASDAQ_ITCH50`, parse+apply pass).

## 2026-08-31 — locate map: unordered_map → open-addressing HandleMap

**Hypothesis (from a 15s `sample` of the apply pass):** the top of the
profile was the locate map, three ways at once — the erase path
(`__hash_table::remove`, ~4k samples), per-node malloc/free (~1.3k samples;
a chained map allocates one heap node per resting order, and the day rests
~119M), and emplace. A flat open-addressing table (linear probe,
backward-shift deletion, 16-byte slots, grown at half load) removes the
allocator from the loop entirely and turns every lookup into one or two
cache lines.

| | before | after |
|---|---|---|
| bench throughput | 19.2 M ops/s (18.6–19.8) | 22.5 M ops/s (22.0–22.9) |
| bench mean | 52 ns/op | 44 ns/op |
| cancel sweep @1024/level | 23.0 ns | 12.5 ns |
| replay parse+apply | 41s · 6.6 M msgs/s | 22.5s · 11.9 M msgs/s |

**Verdict: merged.** The replay nearly doubled — the day now applies in
22.5s — and the fuzzer (2.4M ops, six profiles, both sanitizers) is clean
against the naive oracle, which is what a hand-rolled hash map has to prove.
Post-change profile: `libsystem_malloc` is gone from the top of the stack;
the new leader is `_platform_memmove` from the sorted level-index vector
shifting on level churn (~12% of the pass). That is the next experiment.

## 2026-08-31 — level index worst-first: touch churn at the vector's back

**Hypothesis (post-HandleMap profile):** with the allocator gone,
`_platform_memmove` led the actionable costs (~12% of the apply pass) —
the per-side (price, handle) index was sorted best-first, so every level
that appeared or emptied near the touch shifted the whole vector. Levels
churn overwhelmingly near the touch. Sorted worst-first, that churn is
push_back/pop_back; a deep insert still shifts and still doesn't matter.

| | before | after |
|---|---|---|
| bench throughput | 22.5 M ops/s | 24.3 M ops/s (24.0–24.4) |
| replay parse+apply | 22.5s · 11.9 M msgs/s | 20.5s · 13.1 M msgs/s |

**Verdict: merged.** Same acceptance gate: full fuzz clean, both
sanitizers, integrity all zero on the day. M5 running total: the replay
went 41s → 20.5s (6.6 → 13.1 M msgs/s) in two profile-guided changes.
