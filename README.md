# pbitmap

A paged bitmap: an exact set of unsigned integer keys that stays at most 8 bytes per key
for any key distribution, builds faster than CRoaring and sorted arrays on dense and
random keys, and answers lookups in 2 to 33 ns. A C library (libc and pthreads only)
with Go and Python bindings.

It was built for the membership filter of filtered vector search in
[MatrixOne](https://github.com/matrixorigin/matrixone), which builds it from a release
tarball in its `thirdparties/` (`make lib`: `-fPIC`, `-march=haswell` on x86_64 and
`-march=armv8-a` on arm64; set `MARCH` to override).

## The problem

A filtered vector search (`WHERE <filter> ORDER BY distance LIMIT k`) first builds the set
of primary keys of the rows that pass the filter, then every index reader tests its
candidate keys against that set. The set has to be exact (a false positive returns a
row the filter rejects), and:

- **Its size is unknown until it is built**: from a few keys to hundreds of millions.
- **Its distribution is unknown**: every id of a range (an auto-increment key under a
  filter on most rows), runs of ids (recent rows), a low uniform rate (1% of a table),
  or random ids (hashed or snowflake-style keys, or a very selective filter).
- **It is built by parallel pipelines** that each see part of the keys, in no order,
  and merged once at the end.
- **It is tested millions of times per query**, from several threads, so lookups must be
  fast, and it is held under a memory limit.

The usual structures each fail one of these:

| Structure | Where it fails |
|---|---|
| Flat bitmap over the key range | Unbounded for random keys: 2.9e11 bytes per key for random 62-bit ids. |
| Sorted array of keys (sorted64) | 8 bytes per key even for dense ids (60x a bitmap); the merge must sort all keys; 32 to 64 ns per lookup. |
| CRoaring | One container per lone key: 81 to 93 bytes per key and over 800 ms to build 2M random 62-bit ids. |
| Our previous paged bitmap (2^16-bit pages that turn into a sorted key array past 8 bytes per key) | A sparse share in one pipeline converted every pipeline's set at the merge, and the final sort ran on one thread: 2.7 s for 88M random keys. |

The paged bitmap picks the form per page of 8192 keys, never converts the whole set, and
sorts only the keys that stay sparse, in buckets on several threads (0.4 s for the same
88M keys). On 20M-row tables it made MatrixOne's filtered IVF-Flat queries 5% to 46%
faster on sequential and random ids, with dense ids unchanged.

## How it works

Keys are split into pages of 8192 keys (the high bits select the page, the low 13 bits
the key within it). Each page takes the cheapest of three forms for the keys it has:

| keys in the page | form | memory |
|---|---|---|
| fewer than 16 (entry threshold) | 8-byte keys in one flat buffer shared by all such pages | 8 bytes per key + a 1-byte hashed counter |
| 16 to 511 (below the sparse ratio): sparse | 16-bit offsets in a segment of one shared segment buffer; after `finalize`, a bitmap over just the words covering its keys when that is within the sparse ratio | 2 bytes per key, or less as a range bitmap |
| 512 or more (1/16 of the page): dense | a bitmap of 8192 bits | 1 KB, at most 2 bytes per key |

The **sparse ratio** (default 1/16: 512 of a page's 8192 keys) is where a page's offsets
would take as much memory as its bitmap: below it the page is sparse and keeps offsets, at
it the page becomes a bitmap. It is given as a ratio of the page, so it keeps its meaning
if the page size (`PBITMAP_PAGE_BITS`) changes. The **entry threshold** (default 16) is where
a page's keys move from the shared flat buffer into offsets of their own. Both are set
when the bitmap is created: the sparse ratio as its denominator (16 for 1/16) and the
entry threshold as a key count (`sparse_ratio` and `entry_keys` in C and Python,
`SparseRatio` and `EntryKeys` in Go). The set never changes into another
structure while keys are added, so memory stays within about 8 bytes per key whatever
the distribution.

- **Adds are unsorted.** A run of keys of one page that reaches the sparse ratio goes
  straight into a bitmap (through a scratch bitmap, so a short run never makes a
  bitmap of a few keys); shorter runs go into a segment.
- **Parallel collectors.** Each pipeline fills its own bitmap and calls `finish`. The
  merge combines pages first, places flat keys into pages that have storage, counts the
  remaining flat keys over all collectors and promotes pages that reach a threshold,
  then sorts only the keys left, split into buckets on up to 8 threads.
- **Packing.** `finalize` packs the sparse pages exactly (no size-class rounding). A
  sparse page whose keys sit in part of the page becomes a bitmap over the words
  covering them when that takes at most the sparse ratio's bits per key (16 bits at
  1/16); the others keep their offsets. Adding to or merging a finalized set unpacks it
  first.
- **Reads.** After `finalize` the set is immutable and safe for any number of
  concurrent readers. A lookup tests a bit, binary-searches a page's offsets, or finds a
  flat key through a bucket index.
- **Memory limits.** Every allocating call takes a byte budget and stops before
  exceeding it, reporting the memory it needs and the row to resume from.

See [docs/design.md](docs/design.md) for the full design.

## Comparison

2M keys per shape, added in batches of 8192 in ascending order (random 62-bit keys in
random order), against [CRoaring](https://github.com/RoaringBitmap/CRoaring) roaring64
(4.7.0), a sorted array of 64-bit keys (sorted64) and a flat bitmap over the key range.
Measured on an Apple M-series laptop with `make bench`, best of 3 runs, one thread.

Key shapes: *dense N%* is every 1/N-th id; *uniform* keys have random gaps averaging
100 (1%) or 1000 (0.1%); *runs of N* are N consecutive ids followed by a random gap;
*2 keys per page* puts 2 keys in each 8192-key page; *random 62-bit* are hashed ids.

### Memory (bytes per key, in RAM)

The paged bitmap counts its own allocations; CRoaring counts its live `malloc` bytes
(including allocator slack), before and after `run_optimize`.

| keys | key range | paged bitmap | CRoaring | CRoaring + runs | sorted64 | flat bitmap |
|---|---|---|---|---|---|---|
| dense 100% | 2M | 0.13 | 0.13 | 0.00 | 8 | 0.125 |
| dense 50% | 4M | 0.26 | 0.26 | 0.25 | 8 | 0.25 |
| dense 10% | 20M | 1.32 | 1.26 | 1.26 | 8 | 1.25 |
| uniform 1% | 200M | 2.52 | 2.44 | 2.43 | 8 | 12.5 |
| uniform 0.1% | 2B | 8.01 | 3.34 | 3.26 | 8 | 125 |
| runs of 1000 | 100M | 1.08 | 2.57 | 0.05 | 8 | 6.4 |
| runs of 100 | 100M | 1.51 | 2.55 | 0.09 | 8 | 6.4 |
| runs of 10 | 100M | 2.26 | 2.48 | 0.49 | 8 | 6.4 |
| 2 keys per page | 8.2B | 8.02 | 6.10 | 5.02 | 8 | 512 |
| random 62-bit | 4.6e18 | 8.02 | 93.24 | 81.38 | 8 | 2.9e11 |

### Disk (bytes per key, serialized)

The serialized bytes are the finalized set itself (page table, segments, bitmaps, range
words, flat keys and their bucket index), so they are the size of the set in memory, and
`pbitmap_load` reads them where they lie after one copy.

| keys | paged bitmap | CRoaring (portable, after `run_optimize`) | sorted64 |
|---|---|---|---|
| dense 100% | 0.13 | 0.00 | 8 |
| dense 50% | 0.26 | 0.25 | 8 |
| dense 10% | 1.32 | 1.25 | 8 |
| uniform 1% | 2.52 | 2.01 | 8 |
| uniform 0.1% | 8.01 | 2.12 | 8 |
| runs of 1000 | 1.07 | 0.01 | 8 |
| runs of 100 | 1.51 | 0.05 | 8 |
| runs of 10 | 2.26 | 0.41 | 8 |
| 2 keys per page | 8.02 | 2.50 | 8 |
| random 62-bit | 8.02 | 21.99 | 8 |

### Build time (ms for 2M keys)

Adds in batches of 8192 rows and `finalize`. CRoaring: `add_many` and `run_optimize`.
sorted64: append, then sort and deduplicate once. Flat bitmap: set the bits over the key
range.

| keys | paged bitmap | CRoaring | sorted64 | flat bitmap |
|---|---|---|---|---|
| dense 100% | 1.39 | 7.58 | 1.96 | 3.90 |
| dense 50% | 1.55 | 7.90 | 2.00 | 3.93 |
| dense 10% | 1.89 | 10.05 | 1.97 | 3.17 |
| uniform 1% | 4.52 | 10.65 | 2.03 | 1.44 |
| uniform 0.1% | 24.63 | 20.29 | 1.97 | 6.52 |
| runs of 1000 | 1.70 | 9.88 | 1.95 | 3.86 |
| runs of 100 | 4.63 | 10.22 | 1.96 | 3.89 |
| runs of 10 | 3.87 | 10.17 | 1.97 | 3.80 |
| 2 keys per page | 17.23 | 34.70 | 1.97 | 16.66 |
| random 62-bit | 15.58 | 823.05 | 43.80 | — |

sorted64's sort is nearly free on keys that arrive in order; on random keys it takes
43.8 ms.

### Lookup time (ns per key)

1M keys, half present and half uniform over the key range. The paged bitmap and sorted64
test batches of 8192 keys; CRoaring calls `contains` per key.

| keys | paged bitmap | CRoaring | sorted64 | flat bitmap |
|---|---|---|---|---|
| dense 100% | 2.5 | 7.3 | 33.6 | 0.7 |
| dense 50% | 2.5 | 5.9 | 33.9 | 0.7 |
| dense 10% | 3.4 | 10.6 | 33.7 | 0.9 |
| uniform 1% | 22.3 | 44.1 | 36.2 | 3.3 |
| uniform 0.1% | 31.0 | 29.6 | 35.7 | 4.6 |
| runs of 1000 | 6.6 | 29.9 | 32.7 | 2.0 |
| runs of 100 | 12.4 | 46.9 | 33.5 | 2.3 |
| runs of 10 | 22.0 | 72.0 | 34.9 | 2.2 |
| 2 keys per page | 30.6 | 27.4 | 35.9 | 4.8 |
| random 62-bit | 32.2 | 118.0 | 37.6 | — |

### A filtered scan: build + test every row (ms)

What a filter costs end to end: build the set from the rows a filter passes, then test
every row of a 20M-row table once (`make bench-scan`). `td` has ids 1..20M scanned in
order, `tr` random 62-bit ids; filters pass a share of the rows chosen uniformly or in
runs of 100 consecutive rows. Testing the rows is almost all of the time.

| table | filter | paged bitmap 1/16 | paged bitmap 1/64 | CRoaring | sorted64 | flat bitmap |
|---|---|---|---|---|---|---|
| td | 0.1% uniform | 77 | 76 | 217 | 178 | 14 |
| td | 1% uniform | 139 | 139 | 263 | 243 | 14 |
| td | 10% uniform | 47 | 46 | 182 | 315 | 17 |
| td | 50% uniform | 51 | 51 | 214 | 393 | 33 |
| td | 0.1% runs of 100 | 38 | 38 | 184 | 176 | 14 |
| td | 1% runs of 100 | 52 | 42 | 222 | 233 | 14 |
| td | 10% runs of 100 | 50 | 45 | 273 | 301 | 17 |
| td | 50% runs of 100 | 51 | 50 | 322 | 384 | 33 |
| tr | 0.1% uniform | 229 | 229 | 501 | 200 | — |
| tr | 1% uniform | 324 | 325 | 743 | 368 | — |
| tr | 10% uniform | 597 | 593 | 1528 | 715 | — |
| tr | 50% uniform | 2324 | 2321 | 6171 | 2565 | — |

On sequential ids a flat bitmap over the key range is fastest when its memory is
affordable (2.5 MB for 20M ids, at any filter rate); on random ids it is not an option.
The paged bitmap is faster than CRoaring (1.9 to 6.4 times) and sorted64 in every case
but the smallest random set (tr 0.1%, where sorted64 is 13% faster): 1.7 to 7.7 times
faster than sorted64 on sequential ids, 1.1 to 1.2 times on random ids. A sparse ratio of 1/64
makes clustered filters faster (runs of 100 at 1%: 52 to 42 ms) for more memory.

### Summary

- **Never worse than a sorted array on memory** (at most 8 bytes per key), and up to
  60x smaller on dense keys.
- **Random keys**: 8 bytes per key where CRoaring takes 81 to 93, built in 16 ms where
  CRoaring takes over 800 ms.
- **Dense and clustered keys**: the size of a flat bitmap, built faster than any
  alternative, 2 to 7 ns per lookup.
- **Sparse and clustered keys** (uniform 1%, runs of 10 to 1000): 1.1 to 2.5 bytes per
  key, about the size of CRoaring (2.52 against 2.44 at uniform 1%) or smaller, and 1.6
  to 4 times faster to test than CRoaring or sorted64.
- **Known costs**: pages of a few keys each (uniform 0.1%, 2 keys per page) take 8 bytes
  per key where CRoaring takes 3 to 6, and build in 17 to 25 ms, against 2 ms for
  sorted64 on keys in order.

## Use

### C

```c
#include "pbitmap.h"

/* sparse ratio: a page becomes a bitmap at 1/16 of its keys (512 of 8192);
   entry threshold: a page's keys leave the flat buffer at 16 keys (0, 0 = these defaults) */
uint32_t sparse_ratio = PBITMAP_SPARSE_RATIO;    /* 16 */
uint32_t entry_keys = PBITMAP_ENTRY_KEYS;        /* 16 */
void *pb;
pbitmap_create(&pb, sparse_ratio, entry_keys);
uint64_t keys[] = {1, 5, 1u << 20};
pbitmap_add_fixed_from(pb, keys, sizeof(keys), 8, 3, NULL, 0, 0, 0);
pbitmap_finalize(pb, 0);
bool found = pbitmap_contains(pb, 5);            /* true */
uint64_t n = pbitmap_count(pb);                  /* 3 */
pbitmap_free(pb);
```

Keys may be 1, 2, 4 or 8 bytes wide, with an optional NULL bitmap. Parallel collectors
call `pbitmap_finish` each, then `pbitmap_merge_all(dst, srcs, n, max_bytes)`.
See [include/pbitmap.h](include/pbitmap.h) for the full API.

```sh
make            # build/libpbitmap.a
make shared     # build/libpbitmap.so or .dylib
make test       # unit tests, optimized and with UndefinedBehaviorSanitizer
make comb       # the design test: 8 key shapes against a sorted reference
make bench ROARING_DIR=/path/to/croaring       # the comparison above
make bench-scan ROARING_DIR=/path/to/croaring  # the filtered scan
make bench-build                               # build cost in batches of 8192: one set,
                                               # 8 collectors merged, adds after a finalize
```

### Go

```sh
go get github.com/cpegeric/pbitmap/go
```

```go
import pbitmap "github.com/cpegeric/pbitmap/go"

// sparse ratio: a page becomes a bitmap at 1/16 of its keys (512 of 8192);
// entry threshold: a page's keys leave the flat buffer at 16 keys (pbitmap.New() = these defaults)
b, err := pbitmap.NewWithOptions(pbitmap.Options{SparseRatio: 16, EntryKeys: 16})
if err != nil {
	return err
}
defer b.Free()
_ = pbitmap.Add(b, []int64{1, 5, 1 << 20})
b.Contains(5)                          // true
res := pbitmap.Test(b, []int64{5, 6}, nil)  // [1 0]

// parallel collectors
parts := []*pbitmap.Bitmap{pbitmap.New(), pbitmap.New()}
// ... fill parts[i] in goroutine i ...
_ = parts[0].Merge(parts[1:]...)       // frees parts[1:]
```

The package compiles the C library itself (cgo); no separate build step. Call
`Finalize` before reading from several goroutines. `Options.MemoryLimit` bounds the
memory held; a refused add returns a `*BudgetError` with the bytes needed and the
row to resume from (`AddFrom`).

### Python

```sh
pip install ./python            # compiles the C library into the package
```

```python
from pbitmap import PagedBitmap
import numpy as np

# sparse ratio: a page becomes a bitmap at 1/16 of its keys (512 of 8192);
# entry threshold: a page's keys leave the flat buffer at 16 keys (PagedBitmap() = these defaults)
with PagedBitmap(sparse_ratio=16, entry_keys=16) as b:
    b.add(np.arange(0, 1_000_000, 3, dtype=np.int64))  # any int buffer or iterable
    3 in b                                           # True
    b.test(np.array([3, 4], dtype=np.int64))         # array([ True, False])
    len(b), b.range(), b.memory_bytes
    data = b.serialize()

c = PagedBitmap.load(data)  # read-only
```

`merge(*others)` combines parallel collectors; `memory_limit=` raises `BudgetError` with
`need` and `next`.

## Layout

```
include/pbitmap.h        C API
src/pbitmap.c            C implementation (libc and pthreads only)
tests/test_pbitmap.c     C unit tests
tests/test_pbitmap_comb.c  standalone model of the design, checked and timed against sorted64
bench/compare.c          memory and speed against CRoaring, sorted64 and a flat bitmap
bench/scan.c             a filtered scan: build + test every row of a 20M-row table
go/                      Go binding (cgo)
python/                  Python binding (ctypes) and its tests
docs/design.md           design, decisions and invariants
```

## License

Apache License 2.0.
