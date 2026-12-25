# Document views: a document borrows its bytes until apply returns

prospect's documents own no bytes. Every term, text, token, position and value a host hands
`index::apply` is a view the host keeps alive until `apply` returns; prospect and strata copy what
they keep past that point. The rule and strata's side of it (whole records, replay, the group's
transaction, `view_storage`) are strata's `docs/mechanisms/document-views.md`; this note is the
search layout's side. The design is Xapiand's `docs/design/indexing-allocations.md`, D4 (prospect's
types, item 2) and D5.

## The carriers

| Type | Members | Where |
|---|---|---|
| `term_entry` | `term` (`string_view`), `wdf`, `positions` (`span<const uint32_t>`) | reader.hh |
| `inverted_plugin::field_part` | `field`, `terms` (`span<const term_entry>`), `length`, `text` (`string_view`), `tokens` (`span<const text_token>`), `split_text`, `checked` | reader.hh |
| `inverted_plugin::part` | `fields` (`span<const field_part>`), `length` | reader.hh |
| `slot_value` | `slot`, `bytes` (`string_view`) | values.hh |
| `values_plugin::part` | `values` (`span<const slot_value>`) | values.hh |

With strata's `key` and `stored` views, a `prospect::document` is trivially copyable: copying it
allocates nothing. A host builds the arrays where it likes: its own arrays (Xapiand's JC decodes
the log form into member arrays), or the transaction's `storage` (`strata::view_storage`), which
lives as long as the transaction. The tests' builder, `test/owned_document.hh`, keeps an owning
document and copies it into a storage with `view(storage)`.

## Where prospect copies what it keeps

- **The inverting buffer** (one flush thread). `inverting_buffer::add` inverts each accepted
  document inside `apply`: the tuple buffer copies the texts and terms into its own chunks, the
  key and the stored record into its columns, and the values into `value_bytes_`.
- **Whole records** (more than one flush thread). strata encodes the document with the parts'
  codec hooks and decodes it into the write buffer's kept bytes, so the flush reads the buffer's
  copy. The inverted part's encoding is `[length + 1, or 0][field count]` and per field
  `[ref kind][ref n][length][flags][text][tokens][terms]`, each term `[bytes][wdf][positions]`;
  the values part's is `[count]` and `[slot][bytes]` per value. A decode's bytes are views of the
  encoding and its arrays come from the storage the decode lends. The encoding lives only in
  memory (and in a logged index's commands); it is not a segment format.

## The hooks' scratch

Before strata keeps a whole record, the in-place hooks `resolve` (field references to ids) and
`buffered` (a split text's length) rewrite the part's field headers. They never write the
caller's headers: the first hook to run on a document copies its `field_part` headers into a
thread-local scratch (`inverted_plugin::headers`), points the part's span at the copy, and both
hooks rewrite it there. strata encodes the part into the buffer's kept bytes before the next
document's hooks run, so nothing the buffer keeps points into the scratch, and the headers hold
no bytes of their own: the terms, texts and positions stay views of the caller's document until
the encode copies them. The scratch keeps its capacity, so the hooks allocate nothing per
document once it has grown to the widest one.

strata's hook interface lends the part alone; when it lends a scratch of its own, the thread
scratch goes.

## The merge's positions

`inverted_plugin::merge` (merge.hh) collects each term's live postings from every input before
it remaps and sorts them. Their positions go into one flat buffer for the whole merge: a posting
holds its (offset, count) in it, and the buffer and the postings are cleared per term with their
capacity kept. `positions_reader::append` decodes a posting's positions straight into that
buffer, so a merge allocates per term at most (each input's readers), never per posting.
`positions_reader::read` keeps its own buffer for the query path.

The merged bytes are the same as before the buffer: the output is built from the same postings
in the same order.

## Tests

- `document_views_test`: transactions whose bytes and arrays are overwritten and freed as `apply`
  returns, applied to an inverting index and to one holding them whole, digest, read and flush
  the same as a reference index whose documents stay alive, segment files byte for byte; and
  `apply` leaves each caller's transaction encoding the same. Run under ASan, a read of a freed
  byte fails it.
- `counted_apply_test`: on both indexes, applying N documents of 128 terms allocates under one
  allocation per 10 more terms than N documents of 16 terms (operator new counted inside apply;
  what remains is the buffers' blocks for the bytes and, in a debug build, the check of repeats).
- `merge_positions_test digest`: the merge of two segments, deletes in one, has the digest the
  merge wrote at prospect:4e676ab. `merge_positions_test counted`: the same documents with four
  times the postings, under one allocation per 20 more postings (what remains is per block of
  postings and the buffers' growth; strata's per-document key map cancels).
- Counting (`test/count_new.hh`): a plain build replaces every form of `operator new`, nothrow
  and aligned included; under ASan or TSan the sanitizer owns `operator new`, so its allocator's
  malloc hooks count instead. Both tests first check that the counter sees a plain, an aligned
  and a nothrow new, so a counter that misses a form fails rather than passing on zero.
- `document_views_test`'s titles carry the empty term now and then: its view has no data, which
  the inverter copies only when the term has bytes.
