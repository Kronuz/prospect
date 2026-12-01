> Status: CURRENT (2026-10-27) the operators of `prospect/operators.hh` on branch `phase4/xapian-ops`; workstream `xapian-ops` (ledger `docs/status/xapian-ops.md`).

# Query operators beyond AND and OR

Xapiand's query language reaches six operators that `prospect/search.hh` did not have: SYNONYM, MAX,
XOR, SCALE_WEIGHT, ELITE_SET, and a posting source it hands to the engine. Each is a `prospect::scorer`
in `include/prospect/operators.hh`, so a parent (conjunction, disjunction, required-plus-optional,
exclusion) and the collectors take them without change. Their behavior is Xapian's, pinned by
recorded vectors (`strata-oracle`, command `ops`), never by reading Xapian.

```
 engine::Query node          scorer                       matches                    score
 ------------------          ------                       -------                    -----
 SYNONYM(t1..tn)             synonym_scorer               any term                   one weight, tf = sum of wdfs capped at length,
                                                                                     df = round(N (1 - prod (1 - df_i/N)))
 MAX(q1..qn)                 max_scorer                   any child                  the best matching child's score
 XOR(q1..qn)                 xor_scorer                   an odd number of children  the matching children's scores, summed
 SCALE_WEIGHT(q, f)          scale_scorer                 q                          f * q's score (f >= 0)
 ELITE_SET(n; q1..qm)        elite_set -> disjunction     the n heaviest children    their sum
 MIN_SHOULD(m; q1..qn)       disjunction_scorer(_, m)     at least m children        the matching children's scores, summed
 PostingSource(slot)         source_scorer<Slot, Source>  accept(value) holds        Source::weight(value)
 PHRASE/NEAR(s1..sn)         multi_phrase_scorer          the slots at their positions  the slots' scores, summed
```

## SYNONYM

The terms count as one: a document holds the synonym when it holds any term, its wdf is the terms'
wdfs summed (a repeated term counts twice) and capped at the document's length, and the weight is one
term's BM25 weight at the union's size. The size is the independence estimate of a union,
`round(N (1 - prod (1 - df_i / N)))`, with one term keeping its own df; a term the segment lacks
contributes df 0. The caller passes the weight, built from the snapshot's statistics and
`synonym_df(dfs, N)`, so segments of one index score a document alike. The query's own wqf is 1, whatever
the terms' wqf. This is the combiner of a wildcard, partial-word or edit-distance expansion and of a text
node with the synonym default operator, which is every use the census saw.

Bound: the weight rises with wdf and falls with length, and wdf is capped at the length, so the best case
is the summed best wdfs at a length equal to them (or the shortest length, when that is longer), widened
by 2^-40 for the Lucene preset's length buckets. It is one bound for the whole list: `max_score(from, upto)`
returns it. `block_end` is the earliest block end among the terms.

## MAX and XOR

Both merge their children in ordinal order with a linear scan of the children (these operators carry a
handful) and differ in which documents they keep and how they combine scores. A nested XOR is the same
operator as its parent: Xapian scores a document in all of `(a XOR b) XOR c` as the sum of three, so the
caller flattens nested XOR before building. MAX forwards the minimum competitive score to its children (a
child's score at most equals the document's); XOR cannot, because a skipped child changes the parity.

## SCALE_WEIGHT

Multiplies the child's score and bound by a non-negative factor; a negative or NaN factor throws
`std::invalid_argument`, as Xapian refuses it. A zero factor keeps the child's matches at weight 0 and a
bound of 0, which is FILTER: `FILTER(a, b)` is `AND(a, SCALE_WEIGHT(b, 0))` (the vectors show the two equal).
It forwards two-phase matching, fill, counting and `fresh`, so a scaled phrase stays two-phase.

## ELITE_SET

`elite_set(children, size)` keeps the `size` children with the greatest keys and ORs them with the existing
`disjunction_scorer`; a size of 0 is 10 and a size at or above the count keeps all. The key of a term is its
weight's `idf` (wqf included); a term the segment lacks has no child and so takes no slot. Equal keys keep
the earlier child: Xapian's pick among equal weights follows no order of the query, so the vectors with a tie
at the edge of the set are not asserted. For a child that is not a term the key is the caller's choice; the
vectors do not pin one.

Known difference from Xapian: when the cut falls among children of equal document frequency (and wqf), the
terms kept can differ. In the 4 tied rows of the 87 term-only recorded rows (about 5%), Xapian's pick was
neither the earlier nor the later children (tied {0,4,9} kept {0,4}; {0,1,2} kept {0,2}; {0,1,3} kept {1});
ranking by idf fits 85 of the 87 rows. Result sets for such a query can differ from Xapiand's today.

## Minimum should match

`disjunction_scorer(children, need)` matches a document when at least `need` children match (Lucene's
`minimumNumberShouldMatch`, Elasticsearch's `minimum_should_match` once resolved to a count) and scores it
as the OR does: the matching children's scores summed in the given order. `need` 1 is the OR, the same
scorer with the same results (its window path keeps its instructions); `need` equal to the children's count matches the AND's documents with
the AND's scores, bit for bit. `min_should_match(children, need)` (operators.hh) is the query's builder:
a null child is a subquery the segment lacks and still counts toward n, so a segment with fewer than
`need` present children matches nothing; `need` 0 or 1 gives the OR and `need` equal to the present
children gives `conjunction_scorer`. Resolving a percentage or a negative count to `need` is the caller's
(Elasticsearch rounds `n * p / 100` down).

Skipping. Any `need` children include one outside the `need - 1` costliest (the tail), so candidates come
only from the others and the tail is probed per candidate, while the count can still be reached: a
document whose candidates and remaining probes cannot make `need` is dropped without reading the rest.
That is a lazy set in MaxScore's sense, by count rather than by bound; MaxScore's bound prefix (clauses
whose bounds sum to at most the threshold) is the other valid one, and the scorer takes the one that
costs more: doc at a time, the tail until the prefix's cost passes it; in the bulk windows, per window.
In a window each essential clause keeps its own match bits, so a document counts its clauses as its
score is summed. Counting (`fill`) adds each clause's window bits into bit-plane counters (plane p holds
bit p of each document's count) and keeps the documents at `need` or more, with word operations. A
clause's threshold seed says nothing about documents that need others too, so `seed` is 0, and
`exact_count` is not derived from the clauses' counts.

### Measured

Job 261130-104919-ab2972 (strict, prospect `fd53fb2`, base `c99e6be`, 200,000 synthetic documents, one
segment, x86_64 Release) measures the minimum match against the OR, and job 261130-213948-3028b8 the OR
against base. Every row below has 0 mismatches against the exhaustive top-k (the bench compares each
query's top 10 and top 1000 with the exhaustive result, 20 queries per n, 5 runs).

The plain OR at m = 1, base `c99e6be` against head `dc6eb1d` (job 261130-213948-3028b8, exclusive,
`bench/quick/min_should_match_ab.sh`, 16 rounds, best of 5 runs per query, geometric mean of head's time over
base's, 95% bootstrap interval over queries), with an A/A of head against head beside each row:

| Command | Set | n | head/base | 95% | A/A | 95% |
|---|---|---:|---:|---|---:|---|
| TOP_10 | queries | 279 | 0.977 | 0.970-0.984 | 0.984 | 0.979-0.988 |
| TOP_10 | terms | 21 | 0.789 | 0.783-0.794 | 0.955 | 0.933-0.972 |
| TOP_1000 | queries | 279 | 1.004 | 1.002-1.007 | 0.999 | 0.996-1.003 |
| TOP_1000 | terms | 21 | 1.007 | 1.001-1.014 | 1.018 | 1.013-1.023 |
| COUNT | queries | 279 | 0.996 | 0.991-1.002 | 0.979 | 0.976-0.981 |
| COUNT | terms | 21 | 1.219 | 1.203-1.236 | 0.921 | 0.905-0.938 |

The queries set is within the A/A: the A/B ratios (0.977, 1.004, 0.996) sit among the A/A's (0.984, 0.999,
0.979), so the fill fix costs nothing measurable on the OR at m = 1. The terms set is unresolved: with 21
single-term queries the per-round ratios swing from 0.53 to 1.71 (COUNT) and from 0.62 to 1.27 (TOP_10) in the
A/B and the A/A alike, the round medians are 1.01 (A/B COUNT) and 1.00 (A/A COUNT), and the intervals cover
queries, not rounds, so they are narrower than the noise (the A/A's own 0.921 and 0.955 exclude 1). The terms
rows show neither a win nor a regression.

Minimum match against the OR at head (`min_should_match_bench`; reads are postings read, time is the
geometric mean over queries of the minimum-match's time over the OR's):

| n | m | k | reads / OR | time / OR |
|---:|---:|---:|---:|---:|
| 4 | 2 | 10 | 0.934 | 0.996 |
| 4 | 4 | 10 | 0.206 | 0.470 |
| 8 | 2 | 10 | 0.969 | 1.062 |
| 8 | 4 | 10 | 0.362 | 0.619 |
| 8 | 8 | 10 | 0.067 | 0.306 |
| 16 | 2 | 10 | 0.987 | 0.956 |
| 16 | 8 | 10 | 0.278 | 0.382 |
| 16 | 16 | 10 | 0.029 | 0.151 |
| 32 | 2 | 10 | 0.991 | 0.843 |
| 32 | 9 | 10 | 0.434 | 0.391 |
| 32 | 9 | 1000 | 0.360 | 0.304 |
| 32 | 32 | 10 | 0.017 | 0.081 |
| 32 | 32 | 1000 | 0.014 | 0.068 |

At n = 32 and m = 9 (the 30% of Elasticsearch's more-like-this default) it reads 0.36-0.43x of the OR's
postings and takes 0.30-0.39x of its time. At m = n it behaves as the AND: 0.014-0.017x the reads and
0.07-0.08x the time at n = 32. Reads and time fall as m grows, at every n and k measured (n from 4 to 32,
k of 10 and 1000).

The losses are at m = 2 with k = 10, where the minimum match is no cheaper than the OR: n = 8 takes
1.062x the OR's time (reads 0.969x), n = 4 0.996x (0.934x), n = 16 0.956x (0.987x). At m = 2 the lazy set
holds one clause, so n - 1 clauses are scanned whole and the reads are within 1-7% of the OR's (0.934-0.991x),
while a document is counted before it is kept; the OR's bound-based skipping is the stronger skipper at
k = 10 and small n. By n = 32 the same m = 2 wins on time (0.843x at k = 10, 0.707x at k = 1000) because
the OR's own cost has grown with the clauses. A time ratio below 1 at reads near 1 (n = 16, m = 2) is
not explained by reads; the cause is not profiled.

## The host source

`source_scorer<Slot, Source>` runs a Xapiand `PostingSource` as a column scan. `Slot` (concept `slot_values`)
is a column of opaque values by ordinal: `next_present(from)`, `value(ordinal)`, `count()`; the values
plugin's reader fills it. `Source` (concept `value_source`) is `accept(value)`, `weight(value)` and
`max_weight()`, as `engine::PostingSource` has them, const and thread-safe, shared by every scorer of a
query. The scorer steps over present ordinals, drops those the source rejects (so a value that does not
decode drops its document), and scores with `weight`. Its cost is the slot's count. `max_weight()` of 0 means
"not said" (Xapiand's `MultipleValueRange` weighs 1.0 and says nothing), so the bound is unbounded and nothing
is pruned on it; a parent still prunes its other children. It has no block structure: `block_end` is the end.

## PHRASE and NEAR over alternatives

`multi_phrase_scorer` is Lucene's MultiPhraseQuery: a phrase whose positions each hold alternatives (a
wildcard or edit-distance expansion, an OR or SYNONYM of terms). A `phrase_slot` is the scorer that finds and
weighs the documents holding any alternative, and the alternatives' terms, whose positions fill the slot. The
documents are those every slot's scorer holds (a `conjunction_scorer`, so the slots sum in the order given) where
the phrase occurs: some start from which each slot has a position at its offset (consecutive, or the `offsets`
given), or with a window (NEAR) one distinct position per slot within fewer than `window` positions, found by
matching slots to positions. A document scores its slots' scores summed, each as it scores alone. It iterates in
two phases (the conjunction's documents, then the positions), has no `fresh` copy and does not use a minimum
competitive score. A phrase of plain terms stays `phrase_scorer`, which Xapian's weights and the bounds are
tuned for.

## Tests

`test/operators_test.cc`: Xapian's recorded rows (669 compared; the counts per operator are printed), random
operator trees against a brute-force model on 300, 5,000 and 20,000 documents (iteration, advance, top-k
counted and pruned, count, fresh copies, every bound), and the host source alone, in four tree shapes, and
shared by threads. `test/ops_mutants.py` applies one mutant per operator rule and expects a failure.
`test/min_should_match_test.cc` runs the minimum match against a brute-force model on random postings, for n
from 1 to 64 subqueries (terms, ANDs, nested ORs and minimum matches, scaled terms including a factor of 0)
and every m: the documents and their scores bit for bit through `next`, `advance`, top 1, 10 and 1000 counted
and pruned (bulk, and doc at a time under a threshold), `count`, `fill`, fresh copies, the bounds and seeds,
and under a conjunction; m = n against `conjunction_scorer`; and on 40,000 documents, where it spans windows
and blocks, the postings read against the OR's. `test/min_should_match_mutants.py` applies one mutant per
rule (a subquery counted twice, in each path that counts, among them) and expects a failure.
`test/multi_phrase_test.cc` runs the alternatives scorer against a brute-force model on random phrases and NEAR
groups (alternatives of one to three terms, OR and SYNONYM slots, offsets with gaps, windows): the documents, each
score, `next`, `advance`, two-phase iteration, top-k counted and pruned, and under a conjunction.

## Not built

See the ledger: SYNONYM over a non-term child, ELITE_SET keys for composite children, the match estimates
of the new operators, and a cursor-style posting source.
