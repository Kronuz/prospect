# prospect performance records

One file per Track P item (strata's PLAN.md): what it changes, the class it targets, and its
before/after table on the gate VM. In-process numbers come from `strata_engine bench`
on the 5M Wikipedia index, interleaved A/B over three rounds with each query's best
time (`abcmp.sh` in the gate VM's scratch directory), and must keep `verify` clean.
Gate numbers come from the harness under `bench/phase2/g5.sh`. The core's records (reclamation,
commit barriers, P15's region size, the key-value rows against RocksDB) are strata's
[docs/perf](https://github.com/Kronuz/strata/tree/main/docs/perf).

| Item | Change | Class | Result |
|---|---|---|---|
| [P7](p7-membership-probes.md) | Counting windows probe dense terms for few candidates | `COUNT` intersection | 0.964× geometric mean, stopword intersections 0.54–0.60× |
| [P6a](p6a-conjunction-bulk-topk.md) | Bulk top-k for conjunctions of terms, no virtual call per candidate | `TOP_K` intersection | 0.88–0.90× geometric mean |
| [Presets](bm25-presets.md) | `bm25` against `bm25_xapian` as the default | every `TOP_K` class | `bm25` faster: `bm25_xapian` 1.14–1.16× its time |
| [P12](p12-term-dictionary.md) | Term dictionary: offsets from runs, packed values and entries | disk (dictionary) | 2.53× to 0.992× Lucene |
| [P6](p6-multisegment.md) | Search over many segments: per-segment costs and the ranked plan (analysis, not yet measured) | every `TOP_K` class, `COUNT` | 16 segments: `TOP_1000` 1.58× over drift, `TOP_100` and `COUNT` 1.18× |
| [Query gap](query-gap-merged.md) | Union counts through the windowed `count()`; per-query ranking of the merged-index gap | `COUNT` union | 0.932× geometric mean; worst unions 2.8–5.2× faster |
| [Format 13 landing](format13-landing.md) | C16's targeted A/Bs of format 13 on main against format 12 (developer's host, not the gate VM) | T4's guard, T5's lookups and indexing | queries 0.86–1.04×, the merged terms' `TOP_100` 1.021× [1.017, 1.024] on its rerun; key hits 0.71–0.80×, misses equal; indexing 0.95–0.98×, peak RSS 1.056× at 1M |
| [Count union bits](count-union-bits.md) | `fill` sends blocks inside a window straight into its bits: step-1 constant blocks as ranges, summed-mask scatter, entries walked per window (prototype, no format change) | `COUNT` union of more than three terms | 1M reordered: 0.528 (bm25), 0.564 (bm25_xapian); no row lost; union of three 0.884; bitset-biased writer measured a loser |
| [Sliced residual](sliced-search-residual.md) | Per-posting scoring at the call site; the union window's state in locals | multi-term `TOP_k` that fits one slice | main 1.028 to 1.010 of pre-sliced (A/A 1.001); conjunction instructions 1.102 to 1.021, union 1.021 to 1.002; `COUNT` 1.025 open |
| [Scan slices](scan-slices.md) | The exhaustive scan checks its slice every 256 ordinals when a host visitor or key runs per match, 4,096 otherwise | aggregations, key sorts, descending docids | at most 256 host calls per turn (about 2.3 ms to 0.14 ms at Xapiand's 0.56 us per match, derived); no host work 1.008/1.015 (A/A 0.985/1.006); aggregation visitor 1.020/0.988; cheapest visitor unsliced 1.056, not explained by the extra window exits (0.4%) |
| [P13](p13-positions.md) | Positions: Elias-Fano per block when smaller; Rice codes from the document's length (offline) | phrases, disk | removed: EF −1.04% of the segment, phrase rows 0.99–1.10× (four lose), indexing +2.6%; Rice −6.6% of the segment at 16× PFOR's decode |
| [P9](p9-planner.md) | Conjunction top-k: windowed matching, match first, or lead first while it can prune | `TOP_k` intersection | removed: windowed 1.12–1.34×; match first 0.93–0.95× at `TOP_100`/`TOP_1000` but 1.04–1.11× at `TOP_10`; adaptive 0.88–1.03×, inside the A/A |
| [P7, negations](p7-exclusion.md) | A negation's top-k through its term's bulk path, excluded clauses probed only for hits that could enter | `TOP_k` negated | kept: negated `TOP_10` 0.42–0.49×, `TOP_100` 0.62–0.66×, `TOP_100_COUNT` 0.77×; counting negations apart by windows removed (counted rows 1.15–1.29×) |
| [Two-phase source](two-phase-source.md) | `source_scorer` iterates in two phases under a conjunction: the lead's candidates, the column only confirms; under a dense lead it scans ahead at most 64 values | ranges under a term (Xapiand, C-logs) | `term_range` p50 count 0.223×, search 0.420× of prospect main, 0.313×/0.606× of Xapian's; narrow ranges under rare terms 0.17–0.20× on count; wide ranges whose candidates all match 1.08–1.10× on count (the remaining loss) |
