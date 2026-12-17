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

Pending the A2 rounds.
