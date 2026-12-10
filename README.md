# pbitmap

A paged bitmap: an exact set of unsigned integer keys that stays at most 8 bytes per key
for any key distribution, builds faster than CRoaring and sorted arrays on dense and
random keys, and answers lookups in 2 to 33 ns. A C library (libc and pthreads only)
with Go and Python bindings.

It was built for the membership filter of filtered vector search in
[MatrixOne](https://github.com/matrixorigin/matrixone), which carries the same code with a
`mo_` prefix on its names (`cgo/pbitmap.c`).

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
| CRoaring | One container per lone key: 81 to 93 bytes per key and 870 ms to build 2M random 62-bit ids. |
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
| 16 to 511 (below the sparse ratio): sparse | 16-bit offsets in a segment of one shared segment buffer | 2 bytes per key, rounded to a size class |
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
| uniform 1% | 200M | 4.72 | 2.44 | 2.43 | 8 | 12.5 |
| uniform 0.1% | 2B | 8.02 | 3.34 | 3.26 | 8 | 125 |
| runs of 1000 | 100M | 1.20 | 2.57 | 0.05 | 8 | 6.4 |
| runs of 100 | 100M | 4.47 | 2.55 | 0.09 | 8 | 6.4 |
| runs of 10 | 100M | 4.46 | 2.48 | 0.49 | 8 | 6.4 |
| 2 keys per page | 8.2B | 8.02 | 5.20 | 5.13 | 8 | 512 |
| random 62-bit | 4.6e18 | 8.02 | 93.24 | 81.38 | 8 | 2.9e11 |

### Disk (bytes per key, serialized)

| keys | paged bitmap | CRoaring (portable, after `run_optimize`) | sorted64 |
|---|---|---|---|
| dense 100% | 0.13 | 0.00 | 8 |
| dense 50% | 0.25 | 0.25 | 8 |
| dense 10% | 1.27 | 1.25 | 8 |
| uniform 1% | 2.23 | 2.01 | 8 |
| uniform 0.1% | 8.00 | 2.12 | 8 |
| runs of 1000 | 1.07 | 0.01 | 8 |
| runs of 100 | 2.10 | 0.05 | 8 |
| runs of 10 | 2.11 | 0.41 | 8 |
| 2 keys per page | 8.00 | 2.50 | 8 |
| random 62-bit | 8.00 | 21.99 | 8 |

### Build time (ms for 2M keys)

Adds in batches of 8192 rows and `finalize`. CRoaring: `add_many` and `run_optimize`.
sorted64: append, then sort and deduplicate once. Flat bitmap: set the bits over the key
range.

| keys | paged bitmap | CRoaring | sorted64 | flat bitmap |
|---|---|---|---|---|
| dense 100% | 1.35 | 7.70 | 1.97 | 3.81 |
| dense 50% | 1.53 | 7.86 | 1.98 | 3.84 |
| dense 10% | 1.85 | 10.03 | 1.99 | 3.09 |
| uniform 1% | 4.10 | 10.72 | 2.00 | 1.51 |
| uniform 0.1% | 24.54 | 20.66 | 2.01 | 6.57 |
| runs of 1000 | 1.68 | 10.12 | 2.00 | 3.97 |
| runs of 100 | 3.47 | 10.37 | 2.00 | 3.91 |
| runs of 10 | 3.51 | 10.20 | 2.00 | 3.88 |
| 2 keys per page | 17.27 | 36.17 | 1.98 | 16.95 |
| random 62-bit | 15.94 | 869.78 | 42.78 | — |

sorted64's sort is nearly free on keys that arrive in order; on random keys it takes
42.8 ms.

### Lookup time (ns per key)

1M keys, half present and half uniform over the key range. The paged bitmap and sorted64
test batches of 8192 keys; CRoaring calls `contains` per key.

| keys | paged bitmap | CRoaring | sorted64 | flat bitmap |
|---|---|---|---|---|
| dense 100% | 2.2 | 7.6 | 32.1 | 0.7 |
| dense 50% | 2.3 | 5.9 | 32.3 | 0.7 |
| dense 10% | 2.7 | 10.3 | 32.9 | 1.0 |
| uniform 1% | 22.6 | 43.9 | 35.9 | 3.3 |
| uniform 0.1% | 30.8 | 29.8 | 36.3 | 4.6 |
| runs of 1000 | 7.4 | 30.2 | 34.6 | 2.2 |
| runs of 100 | 26.7 | 47.4 | 34.8 | 2.3 |
| runs of 10 | 23.3 | 73.0 | 35.0 | 2.1 |
| 2 keys per page | 32.7 | 28.4 | 37.1 | 4.8 |
| random 62-bit | 31.2 | 145.5 | 36.4 | — |

### Summary

- **Never worse than a sorted array on memory** (at most 8 bytes per key), and up to
  60x smaller on dense keys.
- **Random keys**: 8 bytes per key where CRoaring takes 81 to 93, built in 16 ms where
  CRoaring takes 870 ms.
- **Dense and clustered keys**: the size of a flat bitmap, built faster than any
  alternative, 2 to 7 ns per lookup.
- **Known costs**: with sparse pages (uniform 1%, runs of 10 to 100) it holds about
  twice its serialized size, because segments are rounded to size classes and the
  segment buffer to a power of two; pages of a few keys each (uniform 0.1%, 2 keys per
  page) build in 17 to 25 ms, against 2 ms for sorted64 on keys in order.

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
make bench ROARING_DIR=/path/to/croaring   # the comparison above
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

c = PagedBitmap.deserialize(data)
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
go/                      Go binding (cgo)
python/                  Python binding (ctypes) and its tests
docs/design.md           design, decisions and invariants
```

## License

Apache License 2.0.
