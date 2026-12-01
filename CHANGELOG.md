# Changelog

## Unreleased

- A minimum-match disjunction: `disjunction_scorer(children, need)` matches a document when at
  least `need` children match and scores it as the OR scores the matching ones (`need` 1, the
  default, is the OR). `min_should_match(children, need)` in `prospect/operators.hh` builds it
  for a query: absent subqueries (null children) still count toward n, `need` 0 or 1 is the OR and
  `need` equal to the present children is the AND. It skips with the count as well as the block
  bounds (`docs/mechanisms/query-operators.md`).
- Fix: `disjunction_scorer::fill` (the OR) marked matches below `doc()` when a threshold had made
  MaxScore clauses lazy and they lagged behind it; it now marks only `[doc(), end)`, as the scorer
  contract says.
- Fix: a bare term at boost 0 in a reordered segment of several skip groups returned no hits from
  `top_k`: the groups' bulk path compared bounds of 0 to a threshold of 0 and skipped everything.
  A threshold now prunes only once it is above 0, as everywhere else.
- `fielddict::reader::check_fields` scans the field pool through a reader it builds and drops
  (through the same checksum verifier as `open_at`), not through `pool()`, which caches a pool
  reader for the life of the open dictionary. An index that is opened and checked but never
  queried keeps no pool reader: 416 B less heap per segment. A query that needs the pool still
  caches it, and builds it a second time after a check (about 1.6 us more per segment on that first
  query); refusals and results are unchanged (`docs/perf/fielddict-pool-reader.md`).
