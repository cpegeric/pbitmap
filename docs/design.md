# Paged bitmap design

## Problem

A filtered search builds the set of keys that pass a filter, then tests many candidate
keys against it. The keys are integers, the size of the set is not known before it is
built, it is built by several pipelines in parallel, and the distribution can be
anything:

- **dense**: every key of a range (an auto-increment key under a filter on most rows);
- **clustered**: runs of keys (recent rows, a key range);
- **uniform at a low rate**: 1% of a large table;
- **sparse or random**: hashed or snowflake-style keys, or a very selective filter.

A flat bitmap is ideal for dense keys and unusable for random ones; a sorted array is
8 bytes per key for every shape and slow to test; CRoaring is compact for clustered keys
but takes about 90 bytes per key for random 64-bit keys (one container per key).

## Decisions

- **Pages of 8192 keys.** A page has one of three forms:
  - no storage: its keys are **8-byte flat keys**, shared by all such pages;
  - **16-bit offsets** in a segment of one shared buffer, once a hashed count of its keys
    reaches the **entry threshold** (default 16);
  - a **bitmap** of 8192 bits (1 KB), once its keys reach the **sparse ratio**
    (default 1/16 of the page, 512 keys, where a bitmap is no larger than the offsets it
    replaces); a page below it is sparse.

  Both are set when the bitmap is created, the sparse ratio as a denominator so that it
  keeps its meaning for another page size (0 takes the default; the entry threshold is 2
  to 255 and at most the page's keys divided by the sparse ratio).
- **One structure.** A set never changes into another structure while keys are added;
  its memory stays within about 8 bytes per key for any distribution (8-byte flat keys
  and a 1-byte counter; offsets 2 bytes; a bitmap at most 2 bytes per key).
- **Unsorted adds, sorted once.** Keys are added in arrival order. A collector readies
  its set at the end of its input (`finish`) without sorting its flat keys. The merge
  sorts only the flat keys left after every page that can take keys has taken them, in
  buckets on threads.
- **Thresholds count over all collectors.** A page whose keys are spread over
  collectors, below the entry threshold in each, gets its storage in the merge when its
  total reaches it.
- **The merge sorts on its own threads**: up to 8, from 64K flat keys up, for the
  duration of one merge.
- **Libc only.** The library depends on libc and pthreads.

## Design

### Adding keys

A key whose page has storage goes into it. Another key is appended to the flat buffer
and its page's counter is incremented; at the entry threshold the page gets a segment.
A segment that reaches the sparse ratio becomes a bitmap.

Keys of one page that arrive together (a run) are added in one step: a run that brings
its page to the sparse ratio goes into a bitmap, and a shorter one into a segment of
the size it needs. A run is collected in a scratch bitmap first and given to the page
only once its distinct keys reach the threshold, so pages revisited between runs or runs
of repeated keys do not make bitmaps of a few keys. Keys of a primary-key scan arrive in
key order, so most keys of a dense or clustered set never pass through the flat buffer
or a segment.

### Finishing and merging

`finish` moves a collector's flat keys whose page got storage later into it. `merge_all`:

1. merges every page of every set (bitmap with bitmap, bitmap with segment, segment with
   segment, a segment reaching the sparse ratio becoming a bitmap);
2. places every flat key whose page now has storage into it;
3. counts the remaining flat keys per page over all sets, and gives each page that
   reaches a threshold its storage, without sorting;
4. sorts the flat keys left: runs already in order and not overlapping are
   concatenated; otherwise the keys are split into buckets by their top bits and the
   buckets are sorted (LSD radix) on threads. A bucket index is kept for lookups.

`finalize` is a merge of one set. A single set skips step 3: its counters already gave
storage to every page that reached the entry threshold.

### Packing

After the merge, `finalize` packs the sparse pages: their sorted offsets are copied into a
segment buffer of exactly their size, without size classes or free blocks. A sparse page
whose keys sit in part of the page becomes a range bitmap instead: the words covering
its first to last key, kept when they take at most the sparse ratio's bits per key
(16 bits at 1/16, the same rule that makes a whole page a bitmap). The packed form is
only read: adding to, finishing or merging a packed set first unpacks it into segments
of size classes, within the budget of that call. When the packed form does not fit the
budget of `finalize`, the set stays unpacked and is still readable.

### Reads

A finalized set is immutable; any number of readers may test it at once. A test finds
the key's page: a bitmap tests a bit, a segment binary-searches its sorted offsets, and a
key of a page without storage is looked up through the bucket index. `pbitmap_keys`
lists the keys in ascending order; `pbitmap_foreach` visits them in no set order, page by
page and then the flat keys, without allocating.

### Serialization

The bytes of a finalized set are its read structures, with every reference an offset
into them: a header of 10 words (magic, page table size, pages, 16-bit offsets, bitmaps,
range words, flat keys, buckets, bucket base and shift), the page table as it is hashed,
the sorted offsets of the segments (exactly their size, padded to 8 bytes), the bitmaps,
the range words (per range page its word count, then its words), the flat keys in
ascending order and the buckets' first keys. `pbitmap_load` copies them into one block,
checks them once, and the reads use them where they lie: no page table, segment or
bucket index is rebuilt. The checks bound every count by the length, require each page to
be found by its own lookup, sorted offsets within the page, bitmaps and range words that
are not empty at their ends, range pages within their page with their key count, sorted
flat keys in their buckets and on no page with storage; bytes that fail them are
rejected. A loaded set is read-only: `add` and `merge_all` refuse it, and
`pbitmap_free` frees its one block.

## Invariants

- Every key added (NULL rows excluded) is in the set exactly once after `finalize`,
  whatever the order, duplicates or thresholds; `count`, `range`, `keys` and `contains`
  agree.
- No key is both a flat key and in a page with storage after a merge.
- A set never holds more than the byte budget of the call that grows it.
- A finalized set is read-only.

## Memory limits

Every call that allocates (`add`, `finish`, `merge_all`, `finalize`) takes a byte budget:
it makes room for an operation before changing anything, and when the room would exceed
the budget it stops with `PBITMAP_BUDGET`, the memory it needs (`pbitmap_need`), and
for `add` the first row not added (`pbitmap_next`). Repeating the call with that
budget gets past the refused allocation; a later one may stop again with a larger need,
and repeating it each time completes the call. The budget counts the memory the library
holds for a set (`pbitmap_bytes`): a call on a set that already holds more stops with
`PBITMAP_BUDGET` and that memory as its need. A merge's budget applies to dst and to each
source, a source's need is reported on dst, and a merge with sources leaves every set
not readable from its start until a repeat completes it. A serialized set loads into its
size plus a header.

## Alternatives rejected

| Alternative | Why not |
|---|---|
| 2^16-bit pages that turn into key vectors past 8 bytes per key | A sparse share in one collector converted every collector's set in the merge; the final sort ran on one thread (2.7 s for 88M random keys, against 0.4 s for the bucket sort). |
| A per-page array for every page (CRoaring-like) | One allocation and table entry per lone key: about 88 B per key. |
| A shared buffer compacted (sorted, dense pages extracted) whenever it fills | Repeated sorts of sparse keys; slower than sorting once. |
| An 8 KB segment preallocated per page | Same memory as a bitmap per page; no saving for sparse keys. |
| Each collector sorts its flat keys, the merge interleaves them | Interleaving runs through a heap is serial; slower than splitting into buckets and sorting them on threads, and wasted when a page later gets storage. |
| 2^16-key pages with a 1/16 sparse ratio | Clustered keys (runs of a few thousand) stay offsets; 8192-key pages turn them into bitmaps at the same memory. |

## Validation

- `tests/test_pbitmap.c`: thresholds and their validation; packed pages (clustered and
  spread keys, adding to and merging finalized sets, tight budgets) at ratios 16 and 64; dense, sparse, mixed,
  duplicated, clustered and interleaved keys; NULL rows and narrow types; budget stops
  and resumes; merges; serialization and its validation. Each case checks count, range,
  keys, lookups and a serialization round trip. Run optimized and under
  UndefinedBehaviorSanitizer.
- `tests/test_pbitmap_comb.c`: a standalone model of the design, checked against a sorted
  reference on eight key shapes with one and eight collectors, and timed against sorted64.
- `go/pbitmap_test.go` (with `-race`) and `python/tests/test_pbitmap.py`.
