# Merge positions

A merge of search segments (`inverted_plugin::merge`, include/prospect/merge.hh) gathers each
term's live postings from every input, remaps their ordinals, sorts them and hands them to the
builder. Positions travel with the postings, and nothing in that path allocates per posting or per
term: one buffer holds every posting's positions, and one positions reader per input reads all of
that input's terms.

```
input s:  term_cursor -> term_info -> postings_iterator (per term, allocation-free)
                                   -> readers[s].open(info)  (one reader per input)
                                        append -> positions  (one buffer per merge)
term:     postings[i] = {ord, wdf, count, at}   positions[at, at + count)
          sort by ord -> term_postings (deltas)  -> builder
```

## The buffer

`positions` is a `std::vector<std::uint32_t>` local to the merge. For each term it is cleared,
then every live posting of every input appends its absolute positions to it; the posting keeps
`at`, the buffer's size before the append, and `count`. After the postings are sorted by new
ordinal, each one's positions are `positions[at, at + count)`, read as a span and written to the
builder's `term_postings` as deltas. `postings` (ordinal, wdf, count, at) follows the same rule.

Lifetime: both vectors live for the whole merge and keep their capacity across terms, so they grow
to the largest term's postings and positions and allocate only when a term exceeds every term
before it. The merge charges their capacity's high-water mark to the merge's memory account
(`m.memory`), as before.

No offset survives its term: the buffer is cleared before the next term, and `term_postings` holds
copies (deltas), not spans into it. Appending may reallocate the buffer, so a posting holds an
offset, never a pointer.

## The reader's contract

`positions_reader` reads one term's positions from one segment.

- `append(it, out)` decodes the positions of the iterator's current document, ascending, onto the
  end of `out`, and returns their count. `out` grows by exactly that count; what it held stays.
  The reader keeps no reference to `out`.
- `read(it, out)` is `append` into a cleared `out`.
- `read(it)` decodes into a buffer the reader owns and returns a span of it, valid until the
  reader's next read or `open` (the query path's phrase cursors).
- `open(seg, info)` points the reader at another term, of the same segment or another, keeping its
  buffers' capacity: the tail of counts (under one block), the tail of positions (under one block)
  and `read(it)`'s buffer. Every cursor and cache is reset: the decoded position block and count
  block (keyed by index and offset within the term, so a stale one would match the next term's
  first block), and the tail's read pointer and values. The constructor is `open` on a new reader.

The merge keeps `readers`, one `std::optional<positions_reader>` per input, built at the input's
first term and reopened for each later one. Its cost is a reader's size plus two vectors of at
most a block each, per input, for the whole merge.

The bytes the merge writes are unchanged by the buffer and the reused readers: the builder gets the
same postings in the same order.

## Tests

`test/merge_positions_test.cc`, every cell in Release and under ASan:

- `digest`: two segments, deletes in one, merged; the digest past strata's prefix is the one the
  merge wrote at prospect:4e676ab, before the buffer.
- `reuse`: terms of one full position block and one count block each, in a row, where a reopened
  reader's caches would answer for the previous term; the digest is the one prospect:0113374 wrote,
  with a reader per term.
- `counted`: the same documents with four times the postings allocate under one more per 20 postings.
- `terms`: two segments of rare terms (most in one document of an input) merged with positions
  allocate under one more per 64 of the inputs' terms than the same documents without positions.
