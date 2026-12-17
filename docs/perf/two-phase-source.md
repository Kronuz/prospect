# Two-phase `source_scorer`: the lead's candidates, the column only confirms

Quest `prospect-two-phase-source` (Xapiand campaign), from query-floor's probe
(Xapiand `docs/perf/query-floor.md` on `quest/xapiand/query-floor`, "The next hotspot" and "Probe").

## The loss

`source_scorer` (include/prospect/operators.hh) runs a host value source (Xapiand's `PostingSource`, a
range over a slot) as a column scan: `advance(t)` reads the slot's values from `t` until one is accepted.
Under a conjunction led by a term, the first advance before the range scans up to the range's start and
the first advance past it scans the column to its end, so a query reads and tests about every value of
the slot whatever the term's frequency. On C-logs (200,000 documents, `@timestamp` ascending with the
ordinal) a `status:302` or `status:404` term under a 900 s range took 3.4-4.4 ms in Xapiand on strata
against 0.45-1.0 ms in Xapian, which tests the range only on the term's candidates.

## The mechanism

The scorer is two-phase (search.hh's `approx_next`/`approx_advance` and `matches()`), and one cost
choice in `approx_advance(t)` picks which phase leads:

- **Sparse lead** (the lead's mean step at least `dense_step`, 4 ordinals): it returns the first present
  ordinal at or after `t`, untested; the conjunction aligns its other legs there, and `matches()` tests
  that one value. The column only confirms the lead's candidates.
- **Dense lead** (mean step below 4): it scans ahead from `t`, at most 64 present values: the first
  accepted one is returned settled, else the 64th's successor untested (nothing before it matches). The
  conjunction leapfrogs the lead over a rejected stretch (before the range, past it) in sequential reads
  of the column instead of testing each of the lead's many candidates, and a burst of a mid-frequency
  lead inside a rejected stretch costs at most 64 values per candidate instead of a scan to the range.

The mean step is the distance from the scorer's own position to each new target, each capped at 32
ordinals, smoothed over about 16 candidates (`steps_ += step; steps_ -= steps_ / 16`), so a jump the scan
itself caused does not count and a stretch of different density moves the choice within a few dozen
candidates. A fresh scorer assumes a sparse lead: testing costs one value per candidate, while a wrong
scan could read the whole column.

Alone, or under a parent that does not iterate in two phases (OR, AND_MAYBE, AND_NOT), `next` and
`advance` scan as before. `matches()` keeps its answer per position (settled, untested, rejected), so an
`advance` after an approximation never tests a value twice. Scores and counts are the same as the scan's:
test/two_phase_source_test.cc keeps the scan scorer verbatim and compares documents, scores, counts and
top-k for range, prefix and exact sources under dense, sparse and switching leads, on one segment and
across segments with deleted documents.

## Results

Method: Xapiand dd0279736 built three times, differing only in prospect (eef601d, the shipped pin;
e512c5d, prospect main; 7fbc1d4, this change), each with termdict 3f13708 and automata a289a07, ran
query-floor's harness on C-logs (200,000 documents) with 120 range queries (40 `range_time`, 40
`range_size`, 40 `term_range`), each as search and count, 3 runs per query. Five strict rounds, arms in
rotating order, each beside Xapian-based Xapiand (X, alpha.11): X against X across arms is the A/A. Ratios
are per round, shown as median (min-max) over the five. Host: Intel i9-9980HK, macOS 15.8.1, 4 server CPUs.
Jobs: builds 261217-001051-5fdd93 (eef601d), 261217-001052-690571 (e512c5d), 261217-001053-8bc3f4
(7fbc1d4); rounds 261217-001102-ebb7e8 (with the count check), 261217-001104-602a3f,
261217-001107-5fbb84, 261217-001109-8112fa, 261217-001112-f9bb36. The check found every arm's 120 counts
and aggregations equal to X's.

The harness's classes, p50 over the class's queries (ms are medians over rounds):

| Class | eef601d ms | e512c5d ms | head ms | X ms | head/e512c5d | head/eef601d | head S/X | X A/A |
|---|---|---|---|---|---|---|---|---|
| `term_range` count | 2.09 | 2.39 | 0.511 | 1.67 | 0.223 (0.184-0.226) | 0.228 (0.226-0.288) | 0.313 (0.266-0.343) | 1.048 (0.784-1.237) |
| `term_range` search | 2.80 | 2.88 | 1.22 | 2.00 | 0.420 (0.360-0.450) | 0.452 (0.426-0.542) | 0.606 (0.570-0.782) | 1.035 (0.805-1.282) |
| `range_time` count | 6.91 | 7.31 | 5.27 | 8.85 | 0.720 (0.666-0.798) | 0.743 (0.643-0.966) | 0.571 (0.565-0.601) | 1.033 (0.790-1.245) |
| `range_time` search | 10.7 | 11.3 | 8.66 | 17.3 | 0.794 (0.707-0.858) | 0.840 (0.693-0.970) | 0.507 (0.445-0.564) | 0.963 (0.801-1.100) |
| `range_size` count | 6.22 | 7.00 | 6.96 | 10.9 | 0.995 (0.898-1.097) | 1.092 (0.996-1.151) | 0.648 (0.547-0.688) | 0.987 (0.901-1.173) |
| `range_size` search | 10.7 | 10.9 | 10.8 | 19.4 | 0.987 (0.916-1.222) | 1.007 (0.969-1.089) | 0.573 (0.487-0.575) | 0.923 (0.836-1.047) |

At p99 every class's head/eef601d median is 0.955-1.064, inside its A/A's range (`term_range` count
1.064 (1.033-1.147) against an A/A of 0.819-1.139). The `range_size` count p50 is 1.09 of eef601d because of
the pin move: e512c5d/eef601d is 1.109 there and this change 0.995.

Class p50s hide the wide ranges, so the same rounds by group (geometric mean of the per-query ratios,
per round; the A/A is X's in the same queries):

| Group | queries | head ms | head/e512c5d | head/eef601d | X A/A |
|---|---|---|---|---|---|
| `term_range` 302/404/206 under 900-3600 s, count | 12 | 0.38-0.46 | 0.17-0.20 | 0.18-0.23 | 0.97-1.00 |
| `term_range` 304 under 900-3600 s, count | 3 | 0.837 | 0.37 (0.32-0.44) | 0.44 (0.39-0.49) | 0.99 (0.93-1.08) |
| `term_range` 200 under 900-3600 s, count | 4 | 4.54 | 0.77 (0.67-0.80) | 0.85 (0.74-0.89) | 0.96 (0.92-1.17) |
| `term_range` rare terms under 6-24 h, count | 13 | 0.42-0.55 | 0.92-0.97 | 0.99-1.02 | 0.97-0.99 |
| `term_range` 304 under 24 h, count | 5 | 3.49 | 0.98 (0.94-1.16) | 1.07 (0.99-1.17) | 0.95 (0.89-1.24) |
| `term_range` 200 under 6-24 h, count | 3 | 16.0 | **1.10 (1.02-1.22)** | **1.12 (1.06-1.18)** | 1.02 (0.90-1.07) |
| `term_range` 200 under 6-24 h, search | 3 | 27.4 | 1.06 (0.84-1.13) | 1.02 (0.99-1.19) | 1.07 (0.90-1.17) |
| `range_time` under 900-3600 s, count | 21 | 2.12 | 0.76 (0.69-0.79) | 0.78 (0.71-0.80) | 1.04 (0.85-1.14) |
| `range_time` under 6-24 h, count | 19 | 15.0 | **1.08 (1.05-1.15)** | **1.09 (1.04-1.15)** | 1.00 (0.89-1.09) |
| `range_time` under 6-24 h, search | 19 | 24.8 | 1.04 (0.98-1.11) | 1.02 (0.99-1.06) | 1.02 (0.92-1.12) |
| `range_size`, count | 40 | 6.59 | 0.95 (0.85-0.96) | 0.98 (0.92-1.03) | 1.03 (0.91-1.12) |
| `range_size`, search | 40 | 10.6 | 0.97 (0.92-0.98) | 0.95 (0.94-1.02) | 1.06 (0.94-1.15) |

Per query, the largest wins are counts of `302`, `404` and `206` under 900-3600 s (queries 87, 90, 95,
98, 102): 0.36-0.46 ms against 2.8-4.7 ms on e512c5d (7-11x faster), their searches 3.3-10x. A
`range_time` query is itself a conjunction (Xapiand's date range is `FILTER` of the value source with its
accuracy terms), which is why narrow time ranges gain 1.2-1.3x without a status term.

## The remaining loss

A wide range whose every lead candidate is accepted pays the two-phase protocol per candidate. Counts are
8-10% slower, and slower in every round: `status:200` under 6-24 h (queries 81, 84, 113, numbered from 0
in query-floor's `logs.ranges.jsonl`: 15.8, 17.0, 16.0 ms against 13.9, 15.4, 14.2 on e512c5d) and
`range_time` under 6-24 h (19 queries, 1.08x), while X's A/A in the same queries centers on 1.00-1.02.
Searches move 2-6%, inside the A/A. No cost choice removed it: every two-phase variant of the calibration
rounds (test-only, scan-ahead budgets 16 and 64, an unbounded scan, `dense_step` 12, a conjunction
confirming only its two-phase children) kept it at 0-17%, since every candidate is accepted whichever
phase leads. Against the narrow term ranges' 2.7-5.9x, the 120 queries' summed medians fall from 778 to
741 ms (count) and from 1,336 to 1,283 ms (search) against e512c5d.

Against the quest's A2: `term_range` count and search p50 are below X's in every round (0.266-0.343 and
0.570-0.782); no harness class is slower than eef601d beyond its A/A's range; the wide `status:200` loss
survives at 1.10x on count and is stated here.
