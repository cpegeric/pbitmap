/*
 * Copyright 2026 Matrix Origin
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "pbitmap.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define BITS PBITMAP_PAGE_BITS
#define SPAN (1u << BITS)
#define MASK (SPAN - 1)
#define WORDS (SPAN / 64)
#define PAGE_BYTES ((uint64_t)WORDS * sizeof(uint64_t))
#define MINCLS 4         // smallest segment: 16 offsets
#define NCLS 17
#define CHUNK 8          // bitmap pages per chunk
#define MIN_KEYS 2048    // first flat buffer
#define MIN_SEG 4096     // first segment buffer, in offsets
#define MIN_SLOTS 64
#define NONE UINT32_MAX
#define NBUCKET_BITS 12  // flat keys are sorted in at most 2^NBUCKET_BITS buckets
#define MAX_THREADS 8
#define THREAD_KEYS (1u << 16)  // keys per sorting thread at least

// RANGE: after finalize, a sparse page whose keys fit a bitmap over the words covering
// them, within the sparse ratio's bits per key.
enum { EMPTY = 0, SEG = 1, BITMAP = 2, RANGE = 3 };
_Static_assert(WORDS <= 256, "a RANGE page's first word must fit in a byte");
#define UNSORTED 0x80

typedef struct {
  uint64_t idx;
  uint32_t off;  // segment offset, bitmap number, or RANGE position in the range words
  uint16_t n;    // offsets in the segment, or keys of a RANGE page
  uint8_t cls;   // segment size class: 2^cls offsets; first word of a RANGE page
  uint8_t kind;  // EMPTY, SEG, BITMAP or RANGE; UNSORTED for a segment not sorted
} pb_page_t;

typedef struct {
  pb_page_t *slots;  // pages with an entry, open addressing
  size_t cap, npages;
  uint16_t *seg;        // segments of 16-bit offsets
  size_t segused, segcap;
  uint32_t freel[NCLS]; // freed segments per class, linked through their first 2 offsets
  uint64_t **chunks;    // bitmap pages, CHUNK per chunk
  size_t nbm, nchunks;
  uint64_t *keys;       // flat buffer: keys of pages without an entry
  uint8_t *cnt;         // keycap hashed counters of the flat keys' pages
  size_t nkeys, keycap;
  uint64_t *rw;         // RANGE pages: a word count, then the words
  size_t rwcap;
  bool packed;          // sparse pages packed by pb_pack: segments exact, RANGE pages
  uint64_t *bmflat;     // a loaded set's bitmap pages, contiguous
  uint64_t loaded;      // bytes of a loaded set's block, 0 for a built set
  uint32_t ratio;       // sparse ratio
  uint32_t dense;       // keys from which a page is a bitmap
  uint32_t promote;     // keys from which a page gets an entry
  bool readable;        // finalized: segments sorted, flat keys sorted with their index
  bool mark;            // set while a merge checks its sources for repeats
  uint64_t blo;         // flat bucket index: bucket b holds (key - blo) >> bsh == b
  int bsh;
  size_t nb;
  size_t *bstart;
  uint64_t added, lo, hi;
  uint64_t max_bytes, need;
  uint64_t scratch;     // bytes of a merge's temporary buffers, charged to the budget
  size_t next;
} pbitmap_t;

static inline bool pb_null(const void *nulls, size_t i) {
  return (((const unsigned char *)nulls)[i >> 3] >> (i & 7)) & 1;
}

static inline uint64_t pb_decode(const unsigned char *p, size_t elemsz) {
  switch (elemsz) {
  case 1:
    return p[0];
  case 2: {
    uint16_t x;
    memcpy(&x, p, sizeof(x));
    return x;
  }
  case 4: {
    uint32_t x;
    memcpy(&x, p, sizeof(x));
    return x;
  }
  default: {
    uint64_t x;
    memcpy(&x, p, sizeof(x));
    return x;
  }
  }
}

static inline size_t pb_hash(uint64_t idx, size_t cap) {
  return (size_t)((idx * 0x9E3779B97F4A7C15ULL) >> 16) & (cap - 1);
}

static inline size_t pb_cslot(uint64_t idx, size_t n) {
  return (size_t)((idx * 0x9E3779B97F4A7C15ULL) >> 20) & (n - 1);
}

static inline uint64_t *pb_bm(const pbitmap_t *b, uint32_t i) {
  if (b->bmflat) return b->bmflat + (size_t)i * WORDS;
  return b->chunks[i / CHUNK] + (size_t)(i % CHUNK) * WORDS;
}

static uint64_t pb_bytes(const pbitmap_t *b) {
  if (b->loaded) return b->loaded;
  return (uint64_t)b->cap * sizeof(pb_page_t) + (uint64_t)b->segcap * 2 +
         (uint64_t)b->nchunks * (CHUNK * PAGE_BYTES + sizeof(uint64_t *)) +
         (uint64_t)b->keycap * sizeof(uint64_t) + (b->cnt ? b->keycap : 0) +
         (uint64_t)b->rwcap * sizeof(uint64_t) +
         (b->bstart ? (uint64_t)(b->nb + 1) * sizeof(size_t) : 0) + b->scratch;
}

// pb_fits reports whether extra bytes on top of the memory held stay within the
// budget; otherwise it records the memory needed.
static bool pb_fits(pbitmap_t *b, uint64_t extra) {
  const uint64_t total = pb_bytes(b) + extra;
  if (b->max_bytes && total > b->max_bytes) {
    b->need = total;
    return false;
  }
  return true;
}

// pb_over reports whether b already holds more than the budget max_bytes, and then records
// the memory it holds as the memory needed.
static bool pb_over(pbitmap_t *b, uint64_t max_bytes) {
  const uint64_t held = pb_bytes(b);
  if (!max_bytes || held <= max_bytes) return false;
  b->need = held;
  return true;
}

// ---- room: each makes room for what one operation allocates, within the budget

static int pb_ensure_slots(pbitmap_t *b, size_t add) {
  if ((b->npages + add) * 2 <= b->cap) return PBITMAP_OK;
  size_t cap = b->cap ? b->cap : MIN_SLOTS;
  while ((b->npages + add) * 2 > cap) cap *= 2;
  if (!pb_fits(b, cap * sizeof(pb_page_t))) return PBITMAP_BUDGET;
  pb_page_t *s = calloc(cap, sizeof(pb_page_t));
  if (!s) return PBITMAP_OOM;
  for (size_t i = 0; i < b->cap; i++) {
    if (!b->slots[i].kind) continue;
    size_t h = pb_hash(b->slots[i].idx, cap);
    while (s[h].kind) h = (h + 1) & (cap - 1);
    s[h] = b->slots[i];
  }
  free(b->slots);
  b->slots = s;
  b->cap = cap;
  return PBITMAP_OK;
}

static int pb_ensure_seg(pbitmap_t *b, int cls) {
  const size_t size = (size_t)1 << cls;
  if (b->freel[cls] != NONE || b->segused + size <= b->segcap) return PBITMAP_OK;
  size_t cap = b->segcap ? b->segcap * 2 : MIN_SEG;
  while (b->segused + size > cap) cap *= 2;
  if (cap > UINT32_MAX) return PBITMAP_OOM;
  if (!pb_fits(b, (uint64_t)cap * 2)) return PBITMAP_BUDGET;
  uint16_t *seg = realloc(b->seg, cap * 2);
  if (!seg) return PBITMAP_OOM;
  b->seg = seg;
  b->segcap = cap;
  return PBITMAP_OK;
}

static int pb_ensure_bm(pbitmap_t *b) {
  if (b->nbm < b->nchunks * CHUNK) return PBITMAP_OK;
  if (!pb_fits(b, CHUNK * PAGE_BYTES + (b->nchunks + 1) * sizeof(uint64_t *))) return PBITMAP_BUDGET;
  uint64_t **chunks = realloc(b->chunks, (b->nchunks + 1) * sizeof(uint64_t *));
  if (!chunks) return PBITMAP_OOM;
  b->chunks = chunks;
  if (!(b->chunks[b->nchunks] = calloc(CHUNK, PAGE_BYTES))) return PBITMAP_OOM;
  b->nchunks++;
  return PBITMAP_OK;
}

// pb_ensure_flat makes room for one flat key and its counters. The capacity is a power of
// two, as the counters' slot mask needs: a finalized set's flat keys are trimmed to their
// count, and its first add rounds them up again.
static int pb_ensure_flat(pbitmap_t *b) {
  size_t cap = MIN_KEYS;
  while (cap < b->keycap || cap <= b->nkeys) {
    if (cap > SIZE_MAX / 2) return PBITMAP_OOM;
    cap *= 2;
  }
  if (cap > SIZE_MAX / sizeof(uint64_t)) return PBITMAP_OOM;
  const uint64_t grow = cap != b->keycap ? (uint64_t)cap * sizeof(uint64_t) : 0;
  if (!pb_fits(b, grow + cap)) return PBITMAP_BUDGET;
  if (cap != b->keycap) {
    uint64_t *keys = realloc(b->keys, cap * sizeof(uint64_t));
    if (!keys) return PBITMAP_OOM;
    b->keys = keys;
    b->keycap = cap;
  }
  free(b->cnt);
  if (!(b->cnt = calloc(cap, 1))) return PBITMAP_OOM;
  for (size_t i = 0; i < b->nkeys; i++) {
    uint8_t *c = &b->cnt[pb_cslot(b->keys[i] >> BITS, cap)];
    if (*c < UINT8_MAX) (*c)++;
  }
  return PBITMAP_OK;
}

// ---- pages

static inline pb_page_t *pb_find(const pbitmap_t *b, uint64_t idx) {
  if (!b->npages) return NULL;
  size_t h = pb_hash(idx, b->cap);
  while (b->slots[h].kind) {
    if (b->slots[h].idx == idx) return &b->slots[h];
    h = (h + 1) & (b->cap - 1);
  }
  return NULL;
}

static uint32_t pb_blk_alloc(pbitmap_t *b, int cls) {
  uint32_t off = b->freel[cls];
  if (off != NONE) {
    memcpy(&b->freel[cls], b->seg + off, sizeof(uint32_t));
    return off;
  }
  off = (uint32_t)b->segused;
  b->segused += (size_t)1 << cls;
  return off;
}

static inline void pb_blk_free(pbitmap_t *b, int cls, uint32_t off) {
  memcpy(b->seg + off, &b->freel[cls], sizeof(uint32_t));
  b->freel[cls] = off;
}

static int pb_cls_for(uint32_t n) {
  int c = MINCLS;
  while ((1u << c) < n) c++;
  return c;
}

// pb_insert adds page idx, which must not exist; the table must have room.
static pb_page_t *pb_insert(pbitmap_t *b, uint64_t idx) {
  size_t h = pb_hash(idx, b->cap);
  while (b->slots[h].kind) h = (h + 1) & (b->cap - 1);
  pb_page_t *p = &b->slots[h];
  p->idx = idx;
  p->n = 0;
  b->npages++;
  return p;
}

// pb_new_seg adds an empty segment page of class cls; its room must be ensured.
static pb_page_t *pb_new_seg(pbitmap_t *b, uint64_t idx, int cls) {
  pb_page_t *p = pb_insert(b, idx);
  p->kind = SEG;
  p->cls = (uint8_t)cls;
  p->off = pb_blk_alloc(b, cls);
  return p;
}

// pb_new_bitmap adds an empty bitmap page; its room must be ensured.
static pb_page_t *pb_new_bitmap(pbitmap_t *b, uint64_t idx) {
  pb_page_t *p = pb_insert(b, idx);
  p->kind = BITMAP;
  p->cls = 0;
  p->off = (uint32_t)b->nbm++;
  return p;
}

static void pb_to_bitmap(pbitmap_t *b, pb_page_t *p) {
  const uint32_t i = (uint32_t)b->nbm++;
  uint64_t *w = pb_bm(b, i);
  const uint16_t *s = b->seg + p->off;
  for (uint32_t j = 0; j < p->n; j++) w[s[j] >> 6] |= 1ULL << (s[j] & 63);
  pb_blk_free(b, p->cls, p->off);
  p->off = i;
  p->kind = BITMAP;
  p->n = 0;
}

static void pb_sort_seg(pbitmap_t *b, pb_page_t *p);
static inline bool pb_page_has(const pbitmap_t *b, const pb_page_t *p, uint16_t o);

// pb_off_room makes room for offset o of p. An unsorted segment reaching the sparse
// ratio is deduplicated first, and an offset it already holds takes no room, so that it
// becomes a bitmap by its distinct keys.
static inline int pb_off_room(pbitmap_t *b, pb_page_t *p, uint16_t o) {
  if (p->kind == BITMAP) return PBITMAP_OK;
  if (p->n + 1u >= b->dense && p->kind == (SEG | UNSORTED)) pb_sort_seg(b, p);
  if (p->n + 1u >= b->dense) return pb_page_has(b, p, o) ? PBITMAP_OK : pb_ensure_bm(b);
  return p->n < (1u << p->cls) ? PBITMAP_OK : pb_ensure_seg(b, p->cls + 1);
}

// pb_add_off adds offset o to p; pb_off_room made its room.
static inline void pb_add_off(pbitmap_t *b, pb_page_t *p, uint16_t o) {
  if (p->kind == BITMAP) {
    pb_bm(b, p->off)[o >> 6] |= 1ULL << (o & 63);
    return;
  }
  if (p->n + 1u >= b->dense) {
    if (pb_page_has(b, p, o)) return;
    pb_to_bitmap(b, p);
    pb_bm(b, p->off)[o >> 6] |= 1ULL << (o & 63);
    return;
  }
  if (p->n == (1u << p->cls)) {
    const uint32_t off = pb_blk_alloc(b, p->cls + 1);
    memcpy(b->seg + off, b->seg + p->off, p->n * sizeof(uint16_t));
    pb_blk_free(b, p->cls, p->off);
    p->off = off;
    p->cls++;
  }
  b->seg[p->off + p->n++] = o;
  p->kind = SEG | UNSORTED;
}

// pb_sort_seg sorts and deduplicates a segment through a page-sized scratch bitmap.
static void pb_sort_seg(pbitmap_t *b, pb_page_t *p) {
  p->kind = SEG;
  if (p->n < 2) return;
  uint16_t *s = b->seg + p->off;
  uint64_t w[WORDS];
  memset(w, 0, sizeof(w));
  for (uint32_t j = 0; j < p->n; j++) w[s[j] >> 6] |= 1ULL << (s[j] & 63);
  uint32_t m = 0;
  for (uint32_t j = 0; j < WORDS; j++) {
    for (uint64_t x = w[j]; x; x &= x - 1) s[m++] = (uint16_t)(j * 64 + (uint32_t)__builtin_ctzll(x));
  }
  p->n = (uint16_t)m;
}

static void pb_sort_segs(pbitmap_t *b) {
  for (size_t i = 0; i < b->cap; i++)
    if (b->slots[i].kind == (SEG | UNSORTED)) pb_sort_seg(b, &b->slots[i]);
}

// ---- packing of a finalized bitmap

// pb_range_words returns the words covering the sorted segment p.
static inline uint32_t pb_range_words(const pbitmap_t *b, const pb_page_t *p) {
  const uint16_t *s = b->seg + p->off;
  return (uint32_t)(s[p->n - 1] >> 6) - (uint32_t)(s[0] >> 6) + 1;
}

// pb_range_offsets writes the offsets of RANGE page p into out in ascending order.
static void pb_range_offsets(const pbitmap_t *b, const pb_page_t *p, uint16_t *out) {
  const uint64_t *w = b->rw + p->off + 1;
  const uint32_t nw = (uint32_t)b->rw[p->off];
  uint32_t m = 0;
  for (uint32_t j = 0; j < nw; j++)
    for (uint64_t x = w[j]; x; x &= x - 1) out[m++] = (uint16_t)((p->cls + j) * 64 + (uint32_t)__builtin_ctzll(x));
}

// pb_pack packs the sorted segments of a finalized bitmap: a page whose covering words
// hold at most ratio bits per key becomes a RANGE page, the others keep exactly their
// offsets. It keeps the bitmap as it is when the packed form does not fit the budget.
static void pb_pack(pbitmap_t *b) {
  size_t nseg = 0, nrw = 0;
  for (size_t i = 0; i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (p->kind != SEG || !p->n) continue;
    const uint32_t nw = pb_range_words(b, p);
    if ((uint64_t)nw * 64 <= (uint64_t)b->ratio * p->n) {
      nrw += 1 + nw;
    } else {
      nseg += p->n;
    }
  }
  if (!pb_fits(b, (uint64_t)nseg * 2 + (uint64_t)nrw * 8)) return;
  uint16_t *seg = nseg ? malloc(nseg * 2) : NULL;
  uint64_t *rw = nrw ? calloc(nrw, sizeof(uint64_t)) : NULL;
  if ((nseg && !seg) || (nrw && !rw)) {
    free(seg);
    free(rw);
    return;
  }
  size_t at = 0, rat = 0;
  for (size_t i = 0; i < b->cap; i++) {
    pb_page_t *p = &b->slots[i];
    if (p->kind != SEG || !p->n) continue;
    const uint16_t *s = b->seg + p->off;
    const uint32_t nw = pb_range_words(b, p);
    if ((uint64_t)nw * 64 <= (uint64_t)b->ratio * p->n) {
      const uint32_t first = s[0] >> 6;
      rw[rat] = nw;
      uint64_t *w = rw + rat + 1;
      // each run of consecutive offsets sets its bits word by word
      for (uint32_t j = 0; j < p->n;) {
        uint32_t e = j;
        while (e + 1 < p->n && s[e + 1] == s[e] + 1) e++;
        uint32_t a = s[j] - first * 64;
        const uint32_t z = s[e] - first * 64;
        while (a <= z) {
          const uint32_t top = (a | 63) < z ? (a | 63) : z, len = top - a + 1;
          w[a >> 6] |= (len == 64 ? ~0ULL : ((1ULL << len) - 1)) << (a & 63);
          a = top + 1;
        }
        j = e + 1;
      }
      p->kind = RANGE;
      p->cls = (uint8_t)first;
      p->off = (uint32_t)rat;
      rat += 1 + nw;
    } else {
      memcpy(seg + at, s, p->n * sizeof(uint16_t));
      p->off = (uint32_t)at;
      at += p->n;
    }
  }
  free(b->seg);
  free(b->rw);
  b->seg = seg;
  b->segcap = b->segused = nseg;
  for (int c = 0; c < NCLS; c++) b->freel[c] = NONE;
  b->rw = rw;
  b->rwcap = nrw;
  b->packed = true;
}

// pb_unpack turns a packed bitmap back into segments of size classes before it changes.
static int pb_unpack(pbitmap_t *b) {
  if (!b->packed) return PBITMAP_OK;
  size_t total = 0;
  for (size_t i = 0; i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (p->kind == SEG || p->kind == RANGE) total += (size_t)1 << pb_cls_for(p->n);
  }
  if (total > UINT32_MAX) return PBITMAP_OOM;
  if (!pb_fits(b, (uint64_t)total * 2)) return PBITMAP_BUDGET;
  uint16_t *seg = total ? malloc(total * 2) : NULL;
  if (total && !seg) return PBITMAP_OOM;
  size_t at = 0;
  for (size_t i = 0; i < b->cap; i++) {
    pb_page_t *p = &b->slots[i];
    if (p->kind != SEG && p->kind != RANGE) continue;
    const int cls = pb_cls_for(p->n);
    if (p->kind == RANGE) {
      pb_range_offsets(b, p, seg + at);
    } else {
      memcpy(seg + at, b->seg + p->off, p->n * sizeof(uint16_t));
    }
    p->kind = SEG;
    p->cls = (uint8_t)cls;
    p->off = (uint32_t)at;
    at += (size_t)1 << cls;
  }
  free(b->seg);
  free(b->rw);
  b->seg = seg;
  b->segcap = b->segused = total;
  b->rw = NULL;
  b->rwcap = 0;
  b->packed = false;
  return PBITMAP_OK;
}

// ---- add

// PB_RUN_NOT_TAKEN tells the add loop to add a run key by key.
#define PB_RUN_NOT_TAKEN (-1)

// pb_add_run adds a run of n offsets o of page idx, which is not a bitmap and gets
// fewer than its sparse ratio of them, in one step: into its segment, grown once to the class it
// needs, or into a new segment when there are at least the entry threshold. sorted tells o is
// ascending. A run it does not take is left to the add loop. Room is made before
// anything is changed.
static int pb_add_run(pbitmap_t *b, uint64_t idx, const uint16_t *o, size_t n, bool sorted) {
  int status;
  pb_page_t *p = pb_find(b, idx);
  if (!p) {
    if (n < b->promote) return PB_RUN_NOT_TAKEN;
    const int cls = pb_cls_for((uint32_t)n);
    if ((status = pb_ensure_slots(b, 1)) || (status = pb_ensure_seg(b, cls))) return status;
    p = pb_new_seg(b, idx, cls);
  } else {
    const size_t total = (size_t)p->n + n;
    if (total >= b->dense) return PB_RUN_NOT_TAKEN;
    const int cls = pb_cls_for((uint32_t)total);
    if (cls != p->cls) {
      if ((status = pb_ensure_seg(b, cls))) return status;
      const uint32_t off = pb_blk_alloc(b, cls);
      memcpy(b->seg + off, b->seg + p->off, p->n * sizeof(uint16_t));
      pb_blk_free(b, p->cls, p->off);
      p->off = off;
      p->cls = (uint8_t)cls;
    }
  }
  uint16_t *out = b->seg + p->off + p->n;
  const bool keep = p->kind == SEG && sorted && (p->n == 0 || out[-1] < o[0]);
  memcpy(out, o, n * sizeof(uint16_t));
  p->n = (uint16_t)(p->n + n);
  p->kind = keep ? SEG : SEG | UNSORTED;
  return PBITMAP_OK;
}

// pb_bitmap_for makes page idx a bitmap, making the page or turning its segment into
// a bitmap; p is its page or NULL. Room is made before anything is changed.
static int pb_bitmap_for(pbitmap_t *b, uint64_t idx, pb_page_t **p) {
  int status;
  if (!*p) {
    if ((status = pb_ensure_slots(b, 1)) || (status = pb_ensure_bm(b))) return status;
    *p = pb_new_bitmap(b, idx);
  } else if ((*p)->kind != BITMAP) {
    if ((status = pb_ensure_bm(b))) return status;
    pb_to_bitmap(b, *p);
  }
  return PBITMAP_OK;
}

// PB_DEFINE_ADD defines NAME, which adds the non-NULL keys of type T. Without NULLs,
// a run of keys of one page is added in one pass: straight into a bitmap when the page
// is one or the run fills it to the sparse ratio, else as offsets into a segment
// (pb_add_run); other keys one by one:
// a key of a page with an entry goes into it, another into the flat buffer until its
// page's counter reaches the entry threshold, when the page gets an entry.
#define PB_DEFINE_ADD(T, NAME)                                                       \
  static int NAME(pbitmap_t *b, const unsigned char *data, size_t nitem,             \
                  const void *nulls, size_t start) {                                    \
    uint64_t lo = b->lo, hi = b->hi, added = 0, cur = UINT64_MAX;                       \
    pb_page_t *p = NULL;                                                             \
    int status = PBITMAP_OK;                                                         \
    size_t i = start, looked = start;                                                   \
    uint16_t run[SPAN];                                                                 \
    uint64_t scratch[WORDS];                                                            \
    memset(scratch, 0, sizeof(scratch));                                                \
    for (; i < nitem; i++) {                                                            \
      if (nulls && pb_null(nulls, i)) continue;                                      \
      T x;                                                                              \
      memcpy(&x, data + i * sizeof(T), sizeof(T));                                      \
      const uint64_t k = (uint64_t)x, idx = k >> BITS;                                  \
      if (!nulls && i >= looked && i + 1 < nitem) {                                     \
        T nx;                                                                           \
        memcpy(&nx, data + (i + 1) * sizeof(T), sizeof(T));                             \
        looked = (uint64_t)nx >> BITS == idx ? i : i + 1;                               \
      }                                                                                 \
      if (!nulls && i >= looked) {                                                      \
        /* a run that fills its page to the sparse ratio goes into a bitmap */    \
        p = pb_find(b, idx);                                                         \
        cur = idx;                                                                      \
        const bool was_bitmap = p && p->kind == BITMAP;                                 \
        bool to_bitmap = was_bitmap;                                                    \
        const size_t need = !p ? b->dense : p->n < b->dense ? b->dense - p->n : 1;      \
        if (!to_bitmap && i + need - 1 < nitem) {                                       \
          T z;                                                                          \
          memcpy(&z, data + (i + need - 1) * sizeof(T), sizeof(T));                     \
          to_bitmap = (uint64_t)z >> BITS == idx;                                       \
        }                                                                               \
        size_t j = i + 1;                                                               \
        uint64_t rlo = k, rhi = k;                                                      \
        if (to_bitmap) {                                                                \
          /* a page that is not a bitmap gets the run's bits through scratch once       \
             the run brings it to the sparse ratio */                               \
          uint64_t *w = was_bitmap ? pb_bm(b, p->off) : scratch;                     \
          uint64_t acc = 1ULL << (k & 63);                                              \
          size_t word = (size_t)((k & MASK) >> 6), wlo = word, whi = word;              \
          for (; j < nitem; j++) {                                                      \
            T y;                                                                        \
            memcpy(&y, data + j * sizeof(T), sizeof(T));                                \
            const uint64_t ky = (uint64_t)y;                                            \
            if (ky >> BITS != idx) break;                                               \
            const size_t wy = (size_t)((ky & MASK) >> 6);                               \
            if (wy != word) {                                                           \
              w[word] |= acc;                                                           \
              acc = 0;                                                                  \
              word = wy;                                                                \
              wlo = wy < wlo ? wy : wlo;                                                \
              whi = wy > whi ? wy : whi;                                                \
            }                                                                           \
            acc |= 1ULL << (ky & 63);                                                   \
          }                                                                             \
          w[word] |= acc;                                                               \
          if (!was_bitmap) {                                                            \
            /* distinct keys: the run's bits with the page's offsets added to them */   \
            size_t keys = 0;                                                            \
            for (size_t q = wlo; q <= whi; q++) keys += (size_t)__builtin_popcountll(w[q]);\
            for (uint32_t q = 0; p && q < p->n; q++) {                                  \
              const uint16_t o = b->seg[p->off + q];                                    \
              const size_t wo = o >> 6;                                                 \
              if ((w[wo] >> (o & 63)) & 1) continue;                                    \
              w[wo] |= 1ULL << (o & 63);                                                \
              keys++;                                                                   \
              wlo = wo < wlo ? wo : wlo;                                                \
              whi = wo > whi ? wo : whi;                                                \
            }                                                                           \
            if (keys >= b->dense && !(status = pb_bitmap_for(b, idx, &p))) {         \
              uint64_t *d = pb_bm(b, p->off);                                        \
              for (size_t q = wlo; q <= whi; q++) d[q] |= w[q];                         \
              memset(w + wlo, 0, (whi - wlo + 1) * sizeof(uint64_t));                   \
              w = d;                                                                    \
            } else {                                                                    \
              memset(w + wlo, 0, (whi - wlo + 1) * sizeof(uint64_t));                   \
              if (status) break;                                                        \
              to_bitmap = false;                                                        \
              j = i + 1;                                                                \
            }                                                                           \
          }                                                                             \
          if (to_bitmap) {                                                              \
            looked = j;                                                                 \
            added += j - i;                                                             \
            /* the first and last set bits of the touched words are added keys */       \
            rlo = (idx << BITS) + wlo * 64 + (uint64_t)__builtin_ctzll(w[wlo]);         \
            rhi = (idx << BITS) + whi * 64 + 63 - (uint64_t)__builtin_clzll(w[whi]);    \
            lo = rlo < lo ? rlo : lo;                                                   \
            hi = rhi > hi ? rhi : hi;                                                   \
            i = j - 1;                                                                  \
            continue;                                                                   \
          }                                                                             \
        }                                                                               \
        bool sorted = true;                                                             \
        run[0] = (uint16_t)(k & MASK);                                                  \
        for (; j < nitem && j - i < SPAN; j++) {                                        \
          T y;                                                                          \
          memcpy(&y, data + j * sizeof(T), sizeof(T));                                  \
          const uint64_t ky = (uint64_t)y;                                              \
          if (ky >> BITS != idx) break;                                                 \
          const uint16_t o = (uint16_t)(ky & MASK);                                     \
          sorted = sorted && run[j - i - 1] < o;                                        \
          run[j - i] = o;                                                               \
          rlo = ky < rlo ? ky : rlo;                                                    \
          rhi = ky > rhi ? ky : rhi;                                                    \
        }                                                                               \
        looked = j;                                                                     \
        if (j - i > 1) {                                                                \
          status = pb_add_run(b, idx, run, j - i, sorted);                           \
          if (status == PBITMAP_OK) {                                                \
            added += j - i;                                                             \
            lo = rlo < lo ? rlo : lo;                                                   \
            hi = rhi > hi ? rhi : hi;                                                   \
            cur = UINT64_MAX;                                                           \
            i = j - 1;                                                                  \
            continue;                                                                   \
          }                                                                             \
          if (status != PB_RUN_NOT_TAKEN) break;                                     \
          status = PBITMAP_OK;                                                       \
          cur = UINT64_MAX;                                                             \
        }                                                                               \
      }                                                                                 \
      if (idx != cur) {                                                                 \
        p = pb_find(b, idx);                                                         \
        cur = idx;                                                                      \
      }                                                                                 \
      if (!p) {                                                                         \
        if ((b->nkeys == b->keycap || !b->cnt) && (status = pb_ensure_flat(b))) break; \
        uint8_t *c = &b->cnt[pb_cslot(idx, b->keycap)];                              \
        if (*c + 1u < b->promote) {                                                     \
          (*c)++;                                                                       \
          b->keys[b->nkeys++] = k;                                                      \
        } else {                                                                        \
          if ((status = pb_ensure_slots(b, 1)) || (status = pb_ensure_seg(b, MINCLS))) \
            break;                                                                      \
          p = pb_new_seg(b, idx, MINCLS);                                            \
        }                                                                               \
      }                                                                                 \
      if (p) {                                                                          \
        if ((status = pb_off_room(b, p, (uint16_t)(k & MASK)))) break;               \
        pb_add_off(b, p, (uint16_t)(k & MASK));                                      \
      }                                                                                 \
      added++;                                                                          \
      lo = k < lo ? k : lo;                                                             \
      hi = k > hi ? k : hi;                                                             \
    }                                                                                   \
    b->added += added;                                                                  \
    b->lo = lo;                                                                         \
    b->hi = hi;                                                                         \
    b->next = i;                                                                        \
    return status;                                                                      \
  }

PB_DEFINE_ADD(uint8_t, pb_add_u8)
PB_DEFINE_ADD(uint16_t, pb_add_u16)
PB_DEFINE_ADD(uint32_t, pb_add_u32)
PB_DEFINE_ADD(uint64_t, pb_add_u64)

int pbitmap_create(void **out, uint32_t sparse_ratio, uint32_t entry_keys) {
  if (!sparse_ratio) sparse_ratio = PBITMAP_SPARSE_RATIO;
  if (!entry_keys) entry_keys = PBITMAP_ENTRY_KEYS;
  const uint32_t dense_keys = sparse_ratio <= SPAN ? SPAN / sparse_ratio : 0;
  if (!out || entry_keys < 2 || entry_keys > UINT8_MAX || dense_keys < entry_keys) return PBITMAP_INVALID_INPUT;
  pbitmap_t *b = calloc(1, sizeof(pbitmap_t));
  if (!b) return PBITMAP_OOM;
  b->ratio = sparse_ratio;
  b->dense = dense_keys;
  b->promote = entry_keys;
  for (int c = 0; c < NCLS; c++) b->freel[c] = NONE;
  b->lo = UINT64_MAX;
  b->readable = true;
  *out = b;
  return PBITMAP_OK;
}

void pbitmap_free(void *pb) {
  pbitmap_t *b = pb;
  if (!b) return;
  if (b->loaded) {
    free(b);
    return;
  }
  for (size_t i = 0; i < b->nchunks; i++) free(b->chunks[i]);
  free(b->chunks);
  free(b->slots);
  free(b->seg);
  free(b->rw);
  free(b->keys);
  free(b->cnt);
  free(b->bstart);
  free(b);
}

int pbitmap_add_fixed_from(void *pb, const void *key, size_t len, size_t elemsz,
                              size_t nitem, const void *nullmap, size_t nullmaplen,
                              size_t start, uint64_t max_bytes) {
  if (!pb || (elemsz != 1 && elemsz != 2 && elemsz != 4 && elemsz != 8) ||
      nitem > len / elemsz || (nitem && !key) || start > nitem ||
      (nullmap && nitem && (nitem - 1) / 8 >= nullmaplen) || ((pbitmap_t *)pb)->loaded)
    return PBITMAP_INVALID_INPUT;
  pbitmap_t *b = pb;
  int status;
  if (pb_over(b, max_bytes)) {
    b->next = start;
    return PBITMAP_BUDGET;
  }
  b->max_bytes = max_bytes;
  if (start < nitem && b->packed && (status = pb_unpack(b)) != PBITMAP_OK) {
    b->next = start;
    b->max_bytes = 0;
    return status;
  }
  if (start < nitem) b->readable = false;
  switch (elemsz) {
  case 1:
    status = pb_add_u8(b, key, nitem, nullmap, start);
    break;
  case 2:
    status = pb_add_u16(b, key, nitem, nullmap, start);
    break;
  case 4:
    status = pb_add_u32(b, key, nitem, nullmap, start);
    break;
  default:
    status = pb_add_u64(b, key, nitem, nullmap, start);
  }
  b->max_bytes = 0;
  return status;
}

int pbitmap_add_fixed(void *pb, const void *key, size_t len, size_t elemsz,
                         size_t nitem, const void *nullmap, size_t nullmaplen) {
  int status = pbitmap_add_fixed_from(pb, key, len, elemsz, nitem, nullmap, nullmaplen, 0, 0);
  return status == PBITMAP_OK ? pbitmap_finalize(pb, 0) : status;
}

size_t pbitmap_next(const void *pb) {
  return pb ? ((const pbitmap_t *)pb)->next : 0;
}

uint64_t pbitmap_need(const void *pb) {
  return pb ? ((const pbitmap_t *)pb)->need : 0;
}

// ---- finish

// pb_flat_to_pages moves the flat keys of owner whose page has an entry in b into it,
// keeping the order of the others; on a stop the keys not looked at stay flat.
static int pb_flat_to_pages(pbitmap_t *b, pbitmap_t *owner) {
  size_t m = 0;
  uint64_t cur = UINT64_MAX;
  pb_page_t *p = NULL;
  int status = PBITMAP_OK;
  for (size_t i = 0; i < owner->nkeys; i++) {
    const uint64_t k = owner->keys[i], idx = k >> BITS;
    if (idx != cur) {
      p = pb_find(b, idx);
      cur = idx;
    }
    if (!p) {
      owner->keys[m++] = k;
      continue;
    }
    if ((status = pb_off_room(b, p, (uint16_t)(k & MASK)))) {
      memmove(owner->keys + m, owner->keys + i, (owner->nkeys - i) * sizeof(uint64_t));
      m += owner->nkeys - i;
      break;
    }
    pb_add_off(b, p, (uint16_t)(k & MASK));
  }
  owner->nkeys = m;
  return status;
}

int pbitmap_finish(void *pb, uint64_t max_bytes) {
  pbitmap_t *b = pb;
  if (!b) return PBITMAP_INVALID_INPUT;
  if (pb_over(b, max_bytes)) return PBITMAP_BUDGET;
  int status;
  if (b->packed && !b->loaded) {
    b->max_bytes = max_bytes;
    status = pb_unpack(b);
    b->max_bytes = 0;
    if (status != PBITMAP_OK) return status;
  }
  if (b->readable) return PBITMAP_OK;
  b->max_bytes = max_bytes;
  status = b->npages && b->nkeys ? pb_flat_to_pages(b, b) : PBITMAP_OK;
  b->max_bytes = 0;
  if (status != PBITMAP_OK) return status;
  pb_sort_segs(b);
  return PBITMAP_OK;
}

// ---- merge

// pb_merge_page adds the finished page s of src into dst.
static inline __attribute__((always_inline)) int pb_merge_page_body(pbitmap_t *d, const pbitmap_t *src, const pb_page_t *s);

// pb_merge_sparse_bitmap merges a source bitmap page holding fewer keys than d's bitmap
// threshold as a sorted segment, so the page takes d's form. It is apart from
// pb_merge_page so that the page's offsets on its stack cost only this rare case.
__attribute__((noinline, cold)) static int pb_merge_sparse_bitmap(pbitmap_t *d, const pbitmap_t *src,
                                                                const pb_page_t *s) {
  const uint64_t *w = pb_bm(src, s->off);
  uint16_t o[SPAN];
  uint32_t m = 0;
  for (uint32_t j = 0; j < WORDS; j++)
    for (uint64_t x = w[j]; x; x &= x - 1) o[m++] = (uint16_t)(j * 64 + (uint32_t)__builtin_ctzll(x));
  pb_page_t t = *s;
  t.kind = SEG;
  t.n = (uint16_t)m;
  t.off = 0;
  pbitmap_t tmp = *src;
  tmp.seg = o;
  return pb_merge_page_body(d, &tmp, &t);
}

// pb_merge_page merges page s of src into d; a source bitmap below d's threshold goes
// through pb_merge_sparse_bitmap.
static inline int pb_merge_page(pbitmap_t *d, const pbitmap_t *src, const pb_page_t *s) {
  if (s->kind == BITMAP) {
    const pb_page_t *p = pb_find(d, s->idx);
    if (!p || p->kind != BITMAP) {
      const uint64_t *w = pb_bm(src, s->off);
      uint32_t n = 0;
      for (uint32_t j = 0; j < WORDS; j++) n += (uint32_t)__builtin_popcountll(w[j]);
      if (n < d->dense) return pb_merge_sparse_bitmap(d, src, s);
    }
  }
  return pb_merge_page_body(d, src, s);
}

static inline __attribute__((always_inline)) int pb_merge_page_body(pbitmap_t *d, const pbitmap_t *src, const pb_page_t *s) {
  int status;
  pb_page_t *p = pb_find(d, s->idx);
  if (!p) {
    if (s->kind == BITMAP) {
      if ((status = pb_ensure_slots(d, 1)) || (status = pb_ensure_bm(d))) return status;
      p = pb_new_bitmap(d, s->idx);
      memcpy(pb_bm(d, p->off), pb_bm(src, s->off), PAGE_BYTES);
      return PBITMAP_OK;
    }
    const uint16_t *y = src->seg + s->off;
    if (s->n >= d->dense) {
      // a page past dst's threshold (src was created with another one) is a bitmap
      if ((status = pb_ensure_slots(d, 1)) || (status = pb_ensure_bm(d))) return status;
      p = pb_new_bitmap(d, s->idx);
      uint64_t *w = pb_bm(d, p->off);
      for (uint32_t j = 0; j < s->n; j++) w[y[j] >> 6] |= 1ULL << (y[j] & 63);
      return PBITMAP_OK;
    }
    const int cls = pb_cls_for(s->n);
    if ((status = pb_ensure_slots(d, 1)) || (status = pb_ensure_seg(d, cls))) return status;
    p = pb_new_seg(d, s->idx, cls);
    memcpy(d->seg + p->off, y, s->n * sizeof(uint16_t));
    p->n = s->n;
    return PBITMAP_OK;
  }
  if (s->kind == BITMAP) {
    if (p->kind != BITMAP) {
      if ((status = pb_ensure_bm(d))) return status;
      pb_to_bitmap(d, p);
    }
    uint64_t *w = pb_bm(d, p->off);
    const uint64_t *x = pb_bm(src, s->off);
    for (uint32_t j = 0; j < WORDS; j++) w[j] |= x[j];
    return PBITMAP_OK;
  }
  const uint16_t *y = src->seg + s->off;
  if (p->kind == BITMAP) {
    uint64_t *w = pb_bm(d, p->off);
    for (uint32_t j = 0; j < s->n; j++) w[y[j] >> 6] |= 1ULL << (y[j] & 63);
    return PBITMAP_OK;
  }
  // two sorted segments, merged into a block sized for both; a merge that adds no key (a
  // page merged again on a repeat) keeps the old block. Their union is counted only when
  // both together reach the bitmap threshold, to reserve a bitmap only for a union that
  // does.
  uint32_t total = (uint32_t)p->n + s->n;
  if (total >= d->dense) {
    const uint16_t *x0 = d->seg + p->off;
    uint32_t i = 0, j = 0, u = 0;
    while (i < p->n || j < s->n) {
      if (j == s->n || (i < p->n && x0[i] < y[j])) {
        i++;
      } else if (i == p->n || y[j] < x0[i]) {
        j++;
      } else {
        i++;
        j++;
      }
      u++;
    }
    if (u == p->n) return PBITMAP_OK;
    total = u;
  }
  const int cls = pb_cls_for(total);
  if ((status = pb_ensure_seg(d, cls)) || (total >= d->dense && (status = pb_ensure_bm(d)))) return status;
  const uint32_t off = pb_blk_alloc(d, cls);
  const uint16_t *x = d->seg + p->off;
  uint16_t *out = d->seg + off;
  uint32_t i = 0, j = 0, m = 0;
  while (i < p->n || j < s->n) {
    if (j == s->n || (i < p->n && x[i] < y[j])) {
      out[m++] = x[i++];
    } else if (i == p->n || y[j] < x[i]) {
      out[m++] = y[j++];
    } else {
      out[m++] = x[i++];
      j++;
    }
  }
  if (m == p->n) {
    pb_blk_free(d, cls, off);
    return PBITMAP_OK;
  }
  pb_blk_free(d, p->cls, p->off);
  p->off = off;
  p->cls = (uint8_t)cls;
  p->n = (uint16_t)m;
  if (m >= d->dense) pb_to_bitmap(d, p);
  return PBITMAP_OK;
}

// pb_merge_pages merges the pages of the sources runs[1..n] into d. It is a function of its
// own so that the page merge does not shape the code of the merge's flat-key loops.
__attribute__((noinline)) static int pb_merge_pages(pbitmap_t *d, pbitmap_t **runs, size_t n) {
  int status = PBITMAP_OK;
  for (size_t r = 1; status == PBITMAP_OK && r <= n; r++) {
    const pbitmap_t *s = runs[r];
    for (size_t i = 0; status == PBITMAP_OK && i < s->cap; i++)
      if (s->slots[i].kind) status = pb_merge_page(d, s, &s->slots[i]);
  }
  return status;
}

// pb_promote moves the flat keys of owner into a page of d: an existing page, or a
// new segment (a bitmap from the sparse ratio) for a page whose keys counted over all
// runs reach the entry threshold, without sorting; cnt counts the keys of each page, hashed into nc counters.
static int pb_promote(pbitmap_t *d, pbitmap_t *owner, const uint16_t *cnt, size_t nc) {
  size_t m = 0;
  uint64_t cur = UINT64_MAX;
  pb_page_t *p = NULL;
  int status = PBITMAP_OK;
  for (size_t i = 0; i < owner->nkeys; i++) {
    const uint64_t k = owner->keys[i], idx = k >> BITS;
    if (idx != cur) {
      cur = idx;
      p = pb_find(d, idx);
      const uint16_t c = cnt[pb_cslot(idx, nc)];
      if (!p && c >= d->promote) {
        const int cls = pb_cls_for(c < d->dense ? c : d->dense - 1);
        if (!(status = pb_ensure_slots(d, 1)) && !(status = pb_ensure_seg(d, cls))) p = pb_new_seg(d, idx, cls);
      }
    }
    if (!status && p) status = pb_off_room(d, p, (uint16_t)(k & MASK));
    if (status) {
      memmove(owner->keys + m, owner->keys + i, (owner->nkeys - i) * sizeof(uint64_t));
      m += owner->nkeys - i;
      break;
    }
    if (p) {
      pb_add_off(d, p, (uint16_t)(k & MASK));
    } else {
      owner->keys[m++] = k;
    }
  }
  owner->nkeys = m;
  return status;
}

// ---- sorting the flat keys

static void pb_radix(uint64_t *a, size_t n, int shift) {
  if (n < 64) {
    for (size_t i = 1; i < n; i++) {
      uint64_t v = a[i];
      size_t j = i;
      for (; j > 0 && a[j - 1] > v; j--) a[j] = a[j - 1];
      a[j] = v;
    }
    return;
  }
  size_t count[256];
  for (;;) {
    memset(count, 0, sizeof(count));
    for (size_t i = 0; i < n; i++) count[(a[i] >> shift) & 255]++;
    if (count[(a[0] >> shift) & 255] != n) break;
    if (shift == 0) return;
    shift -= 8;
  }
  size_t next[256], end[256], at = 0;
  for (int d = 0; d < 256; d++) {
    next[d] = at;
    at += count[d];
    end[d] = at;
  }
  for (int d = 0; d < 256; d++) {
    while (next[d] < end[d]) {
      uint64_t v = a[next[d]];
      int vd = (int)((v >> shift) & 255);
      while (vd != d) {
        uint64_t t = a[next[vd]];
        a[next[vd]++] = v;
        v = t;
        vd = (int)((v >> shift) & 255);
      }
      a[next[d]++] = v;
    }
  }
  if (shift == 0) return;
  for (int d = 0; d < 256; d++)
    if (count[d] > 1) pb_radix(a + end[d] - count[d], count[d], shift - 8);
}

void pbitmap_sort_keys(uint64_t *a, size_t n) {
  for (size_t i = 1; i < n; i++) {
    if (a[i - 1] > a[i]) {
      pb_radix(a, n, 56);
      return;
    }
  }
}

// pb_lsd sorts a[0..n) by the low bits bits of a[i] - lo through tmp.
static void pb_lsd(uint64_t *a, size_t n, uint64_t *tmp, uint64_t lo, int bits) {
  uint64_t *src = a, *dst = tmp;
  for (int shift = 0; shift < bits; shift += 11) {
    size_t c[2048];
    memset(c, 0, sizeof(c));
    for (size_t i = 0; i < n; i++) c[((src[i] - lo) >> shift) & 2047]++;
    size_t at = 0;
    for (int d = 0; d < 2048; d++) {
      const size_t t = c[d];
      c[d] = at;
      at += t;
    }
    for (size_t i = 0; i < n; i++) dst[c[((src[i] - lo) >> shift) & 2047]++] = src[i];
    uint64_t *t = src;
    src = dst;
    dst = t;
  }
  if (src != a) memcpy(a, src, n * sizeof(uint64_t));
}

typedef struct {
  uint64_t *a;
  const size_t *start;
  size_t *cnt;
  size_t b0, b1;
  uint64_t lo;
  int sh;
  uint64_t *tmp;
} pb_job_t;

// pb_sort_buckets sorts and deduplicates buckets b0..b1-1; cnt gets their counts.
static void *pb_sort_buckets(void *arg) {
  pb_job_t *j = arg;
  for (size_t bk = j->b0; bk < j->b1; bk++) {
    uint64_t *a = j->a + j->start[bk];
    const size_t n = j->start[bk + 1] - j->start[bk];
    size_t sorted = 1;
    while (sorted < n && a[sorted - 1] <= a[sorted]) sorted++;
    if (sorted < n) {
      if (n > 64) {
        pb_lsd(a, n, j->tmp, j->lo, j->sh);
      } else {
        for (size_t i = 1; i < n; i++) {
          uint64_t v = a[i];
          size_t k = i;
          for (; k > 0 && a[k - 1] > v; k--) a[k] = a[k - 1];
          a[k] = v;
        }
      }
    }
    size_t m = 0;
    for (size_t i = 0; i < n; i++)
      if (m == 0 || a[m - 1] != a[i]) a[m++] = a[i];
    j->cnt[bk] = m;
  }
  return NULL;
}

static void pb_shape(uint64_t lo, uint64_t hi, int *sh, size_t *nb) {
  const int width = hi > lo ? 64 - __builtin_clzll(hi - lo) : 0;
  *sh = width > NBUCKET_BITS ? width - NBUCKET_BITS : 0;
  *nb = (size_t)((hi - lo) >> *sh) + 1;
}

// pb_set_flat makes keys[0..m), sorted and distinct, the flat keys of b with their
// bucket index start (nb + 1 offsets, or NULL to build it), shrunk to its keys.
static int pb_set_flat(pbitmap_t *b, uint64_t *keys, size_t m, size_t cap, uint64_t lo, int sh,
                          size_t nb, size_t *start) {
  if (!start && m) {
    if (!(start = calloc(nb + 1, sizeof(size_t)))) return PBITMAP_OOM;
    for (size_t i = 0; i < m; i++) start[((keys[i] - lo) >> sh) + 1]++;
    for (size_t i = 0; i < nb; i++) start[i + 1] += start[i];
  }
  if (keys != b->keys) free(b->keys);
  if (m && m < cap) {
    uint64_t *shrunk = realloc(keys, m * sizeof(uint64_t));
    if (shrunk) {
      keys = shrunk;
      cap = m;
    }
  } else if (!m) {
    free(keys);
    keys = NULL;
    cap = 0;
  }
  free(b->cnt);
  free(b->bstart);
  b->cnt = NULL;
  b->keys = keys;
  b->nkeys = m;
  b->keycap = cap;
  b->blo = lo;
  b->bsh = sh;
  b->nb = m ? nb : 0;
  b->bstart = m ? start : NULL;
  if (!m) free(start);
  return PBITMAP_OK;
}

// pb_sort_flat makes the flat keys of the runs, all in [lo, hi], the sorted flat keys
// of d: runs that do not overlap and are each in order are concatenated; otherwise the
// keys are split into buckets by their top bits and the buckets are sorted on threads.
// pb_cmp_run orders run indexes by their smallest key; pb_run_lo is the comparator's table.
static _Thread_local const uint64_t *pb_run_lo;
static int pb_cmp_run(const void *x, const void *y) {
  const uint64_t a = pb_run_lo[*(const size_t *)x], b = pb_run_lo[*(const size_t *)y];
  return a < b ? -1 : a > b;
}

static int pb_sort_flat(pbitmap_t *d, pbitmap_t **runs, size_t nr, size_t total, uint64_t lo,
                           uint64_t hi, const uint64_t *rlo, const uint64_t *rhi, size_t *order) {
  int sh;
  size_t nb;
  pb_shape(lo, hi, &sh, &nb);
  size_t no = 0;
  for (size_t r = 0; r < nr; r++)
    if (runs[r]->nkeys) order[no++] = r;
  pb_run_lo = rlo;
  qsort(order, no, sizeof(*order), pb_cmp_run);
  bool ordered = true;
  for (size_t i = 1; i < no; i++) ordered = ordered && rhi[order[i - 1]] <= rlo[order[i]];
  for (size_t i = 0; ordered && i < no; i++) {
    const uint64_t *k = runs[order[i]]->keys;
    size_t desc = 0;
    for (size_t j = 1; j < runs[order[i]]->nkeys; j++) desc += k[j - 1] > k[j];
    ordered = desc == 0;
  }
  const uint64_t index = (uint64_t)(nb + 1) * sizeof(size_t);
  if (ordered) {
    const bool own = no == 1 && runs[order[0]] == d;
    if (!pb_fits(d, index + (own ? 0 : (uint64_t)total * sizeof(uint64_t)))) return PBITMAP_BUDGET;
    uint64_t *out = own ? d->keys : malloc(total * sizeof(uint64_t));
    if (!out) return PBITMAP_OOM;
    size_t m = 0;
    for (size_t i = 0; i < no; i++) {
      const pbitmap_t *s = runs[order[i]];
      for (size_t j = 0; j < s->nkeys; j++)
        if (m == 0 || out[m - 1] != s->keys[j]) out[m++] = s->keys[j];
    }
    const int status = pb_set_flat(d, out, m, own ? d->keycap : total, lo, sh, nb, NULL);
    if (status != PBITMAP_OK && !own) free(out);
    return status;
  }
  size_t threads = total / THREAD_KEYS;
  threads = threads < 1 ? 1 : threads > MAX_THREADS ? MAX_THREADS : threads;
  // out, the bucket offsets, positions and counts, and at most the keys again as scratch
  if (!pb_fits(d, (uint64_t)total * 2 * sizeof(uint64_t) + 3 * index)) return PBITMAP_BUDGET;
  size_t *start = calloc(nb + 1, sizeof(size_t)), *pos = malloc(nb * sizeof(size_t)),
         *cnt = malloc(nb * sizeof(size_t));
  uint64_t *out = malloc(total * sizeof(uint64_t));
  if (!start || !pos || !cnt || !out) {
    free(start);
    free(pos);
    free(cnt);
    free(out);
    return PBITMAP_OOM;
  }
  for (size_t r = 0; r < nr; r++)
    for (size_t i = 0; i < runs[r]->nkeys; i++) start[((runs[r]->keys[i] - lo) >> sh) + 1]++;
  for (size_t i = 0; i < nb; i++) start[i + 1] += start[i];
  memcpy(pos, start, nb * sizeof(size_t));
  for (size_t r = 0; r < nr; r++)
    for (size_t i = 0; i < runs[r]->nkeys; i++) out[pos[(runs[r]->keys[i] - lo) >> sh]++] = runs[r]->keys[i];
  free(pos);
  pb_job_t jobs[MAX_THREADS];
  pthread_t th[MAX_THREADS];
  bool started[MAX_THREADS] = {false};
  int status = PBITMAP_OK;
  size_t b0 = 0;
  for (size_t t = 0; t < threads; t++) {
    size_t b1 = b0;
    const size_t want = total * (t + 1) / threads;
    while (b1 < nb && start[b1] < want) b1++;
    if (t == threads - 1) b1 = nb;
    size_t maxn = 0;
    for (size_t bk = b0; bk < b1; bk++)
      if (start[bk + 1] - start[bk] > maxn) maxn = start[bk + 1] - start[bk];
    jobs[t] = (pb_job_t){out, start, cnt, b0, b1, lo, sh, maxn ? malloc(maxn * sizeof(uint64_t)) : NULL};
    if (maxn && !jobs[t].tmp) status = PBITMAP_OOM;
    b0 = b1;
  }
  for (size_t t = 0; status == PBITMAP_OK && t < threads; t++) {
    if (threads == 1 || pthread_create(&th[t], NULL, pb_sort_buckets, &jobs[t]) != 0) {
      pb_sort_buckets(&jobs[t]);
    } else {
      started[t] = true;
    }
  }
  for (size_t t = 0; t < threads; t++) {
    if (started[t]) pthread_join(th[t], NULL);
    free(jobs[t].tmp);
  }
  if (status != PBITMAP_OK) {
    free(start);
    free(cnt);
    free(out);
    return status;
  }
  size_t m = 0;
  for (size_t i = 0; i < nb; i++) {
    if (m != start[i]) memmove(out + m, out + start[i], cnt[i] * sizeof(uint64_t));
    start[i] = m;
    m += cnt[i];
  }
  start[nb] = m;
  free(cnt);
  return pb_set_flat(d, out, m, total, lo, sh, nb, start);
}

static int pb_merge(pbitmap_t *d, void *const *srcs, size_t n, uint64_t max_bytes, pbitmap_t **runs,
                    uint64_t *rlo, uint64_t *rhi, size_t *order);

int pbitmap_merge_all(void *dst, void *const *srcs, size_t n, uint64_t max_bytes) {
  pbitmap_t *d = dst;
  if (!d || (n && !srcs) || (n && d->loaded)) return PBITMAP_INVALID_INPUT;
  for (size_t r = 0; r < n; r++)
    if (!srcs[r] || srcs[r] == d || ((const pbitmap_t *)srcs[r])->loaded) return PBITMAP_INVALID_INPUT;
  // a source passed twice is refused, as dst among the sources is
  bool repeated = false;
  for (size_t r = 0; r < n; r++) {
    pbitmap_t *s = srcs[r];
    repeated = repeated || s->mark;
    s->mark = true;
  }
  for (size_t r = 0; r < n; r++) ((pbitmap_t *)srcs[r])->mark = false;
  if (repeated) return PBITMAP_INVALID_INPUT;
  // a merge of sources changes every set: none is readable again until one completes
  if (n) {
    d->readable = false;
    for (size_t r = 0; r < n; r++) ((pbitmap_t *)srcs[r])->readable = false;
  }
  if (pb_over(d, max_bytes)) return PBITMAP_BUDGET;
  for (size_t r = 0; r < n; r++)
    if (pb_over(srcs[r], max_bytes)) {
      d->need = ((pbitmap_t *)srcs[r])->need;
      return PBITMAP_BUDGET;
    }
  if (d->readable && n == 0) return PBITMAP_OK;
  // the runs, their key ranges and their order, on the heap and within the budget
  const uint64_t meta = (uint64_t)(n + 1) * (sizeof(pbitmap_t *) + 2 * sizeof(uint64_t) + sizeof(size_t));
  d->max_bytes = max_bytes;
  const bool fits = pb_fits(d, meta);
  d->max_bytes = 0;
  if (!fits) return PBITMAP_BUDGET;
  pbitmap_t **runs = malloc((size_t)meta);
  if (!runs) return PBITMAP_OOM;
  uint64_t *rlo = (uint64_t *)(runs + n + 1), *rhi = rlo + n + 1;
  size_t *order = (size_t *)(rhi + n + 1);
  d->scratch += meta;
  const int status = pb_merge(d, srcs, n, max_bytes, runs, rlo, rhi, order);
  d->scratch -= meta;
  free(runs);
  return status;
}

static int pb_merge(pbitmap_t *d, void *const *srcs, size_t n, uint64_t max_bytes, pbitmap_t **runs,
                    uint64_t *rlo, uint64_t *rhi, size_t *order) {
  d->max_bytes = max_bytes;
  int status = pb_unpack(d);
  d->max_bytes = 0;
  // a source stopped by the budget reports its need on dst, the set the caller asks
  for (size_t r = 0; status == PBITMAP_OK && r < n; r++) {
    pbitmap_t *s = srcs[r];
    s->max_bytes = max_bytes;
    if ((status = pb_unpack(s)) == PBITMAP_BUDGET) d->need = s->need;
    s->max_bytes = 0;
  }
  if (status != PBITMAP_OK) return status;
  status = pbitmap_finish(d, max_bytes);
  for (size_t r = 0; status == PBITMAP_OK && r < n; r++)
    if ((status = pbitmap_finish(srcs[r], max_bytes)) == PBITMAP_BUDGET) d->need = ((pbitmap_t *)srcs[r])->need;
  if (status != PBITMAP_OK) return status;
  d->max_bytes = max_bytes;
  runs[0] = d;
  for (size_t r = 0; r < n; r++) runs[r + 1] = srcs[r];
  // pages first; a retry after a stop merges a page again to the same result
  if (status == PBITMAP_OK) status = pb_merge_pages(d, runs, n);
  // flat keys: into a merged page; with several bitmaps counted per page and moved into
  // a new page when there are enough; one bitmap's counters already promoted its pages
  size_t total = 0;
  for (size_t r = 0; r <= n; r++) total += runs[r]->nkeys;
  if (status == PBITMAP_OK && n > 0 && total) {
    size_t nc = 1;
    while (nc < total) nc <<= 1;
    uint16_t *cnt = NULL;
    if (!pb_fits(d, (uint64_t)nc * sizeof(uint16_t))) {
      status = PBITMAP_BUDGET;
    } else if (!(cnt = calloc(nc, sizeof(uint16_t)))) {
      status = PBITMAP_OOM;
    } else {
      for (size_t r = 0; r <= n; r++)
        for (size_t i = 0; i < runs[r]->nkeys; i++) {
          uint16_t *c = &cnt[pb_cslot(runs[r]->keys[i] >> BITS, nc)];
          if (*c < UINT16_MAX) (*c)++;
        }
      d->scratch += (uint64_t)nc * sizeof(uint16_t);
      for (size_t r = 0; status == PBITMAP_OK && r <= n; r++) status = pb_promote(d, runs[r], cnt, nc);
      d->scratch -= (uint64_t)nc * sizeof(uint16_t);
      free(cnt);
    }
  }
  if (status == PBITMAP_OK) {
    uint64_t lo = UINT64_MAX, hi = 0;
    total = 0;
    for (size_t r = 0; r <= n; r++) {
      const uint64_t *k = runs[r]->keys;
      uint64_t l = UINT64_MAX, h = 0;
      for (size_t i = 0; i < runs[r]->nkeys; i++) {
        l = k[i] < l ? k[i] : l;
        h = k[i] > h ? k[i] : h;
      }
      rlo[r] = l;
      rhi[r] = h;
      if (runs[r]->nkeys) {
        lo = l < lo ? l : lo;
        hi = h > hi ? h : hi;
      }
      total += runs[r]->nkeys;
    }
    status = total ? pb_sort_flat(d, runs, n + 1, total, lo, hi, rlo, rhi, order)
                   : pb_set_flat(d, d->keys, 0, d->keycap, 0, 0, 0, NULL);
  }
  d->max_bytes = 0;
  if (status != PBITMAP_OK) return status;
  pb_sort_segs(d);
  d->max_bytes = max_bytes;
  pb_pack(d);
  d->max_bytes = 0;
  d->readable = true;
  for (size_t r = 1; r <= n; r++) {
    const pbitmap_t *s = runs[r];
    if (!s->added) continue;
    d->lo = s->lo < d->lo ? s->lo : d->lo;
    d->hi = s->hi > d->hi ? s->hi : d->hi;
    d->added += s->added;
  }
  return PBITMAP_OK;
}

int pbitmap_finalize(void *pb, uint64_t max_bytes) {
  return pbitmap_merge_all(pb, NULL, 0, max_bytes);
}

// ---- accessors

uint64_t pbitmap_bytes(const void *pb) {
  return pb ? pb_bytes(pb) : 0;
}

uint64_t pbitmap_pages(const void *pb) {
  return pb ? ((const pbitmap_t *)pb)->npages : 0;
}

uint64_t pbitmap_buffer_keys(const void *pb) {
  return pb ? ((const pbitmap_t *)pb)->nkeys : 0;
}

uint64_t pbitmap_added(const void *pb) {
  return pb ? ((const pbitmap_t *)pb)->added : 0;
}

bool pbitmap_range(const void *pb, uint64_t *min, uint64_t *max) {
  const pbitmap_t *b = pb;
  if (!b || !b->added) return false;
  *min = b->lo;
  *max = b->hi;
  return true;
}

// ---- reads

uint64_t pbitmap_count(const void *pb) {
  const pbitmap_t *b = pb;
  if (!b) return 0;
  uint64_t n = b->nkeys;
  for (size_t i = 0; i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (p->kind == BITMAP) {
      const uint64_t *w = pb_bm(b, p->off);
      for (uint32_t j = 0; j < WORDS; j++) n += (uint64_t)__builtin_popcountll(w[j]);
    } else if (p->kind) {
      n += p->n;
    }
  }
  return n;
}

static inline bool pb_page_has(const pbitmap_t *b, const pb_page_t *p, uint16_t o) {
  if (p->kind == BITMAP) return (pb_bm(b, p->off)[o >> 6] >> (o & 63)) & 1;
  if (p->kind == RANGE) {
    const uint32_t j = (uint32_t)(o >> 6) - p->cls;
    return j < b->rw[p->off] && (b->rw[p->off + 1 + j] >> (o & 63)) & 1;
  }
  const uint16_t *s = b->seg + p->off;
  uint32_t lo = 0, hi = p->n;
  while (lo < hi) {
    const uint32_t mid = (lo + hi) / 2;
    if (s[mid] < o) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < p->n && s[lo] == o;
}

static inline bool pb_flat_has(const pbitmap_t *b, uint64_t key) {
  if (!b->nkeys || key < b->blo) return false;
  const uint64_t bk = (key - b->blo) >> b->bsh;
  if (bk >= b->nb) return false;
  size_t lo = b->bstart[bk], hi = b->bstart[bk + 1];
  const size_t end = hi;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (b->keys[mid] < key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < end && b->keys[lo] == key;
}

bool pbitmap_contains(const void *pb, uint64_t key) {
  const pbitmap_t *b = pb;
  if (!b) return false;
  const pb_page_t *p = pb_find(b, key >> BITS);
  return p ? pb_page_has(b, p, (uint16_t)(key & MASK)) : pb_flat_has(b, key);
}

int pbitmap_test_fixed(const void *pb, const void *key, size_t len, size_t elemsz,
                          size_t nitem, const void *nullmap, size_t nullmaplen,
                          void *result) {
  const pbitmap_t *b = pb;
  const unsigned char *data = key;
  uint8_t *out = result;
  if (nitem && !out) return PBITMAP_INVALID_INPUT;
  if (!b || (elemsz != 1 && elemsz != 2 && elemsz != 4 && elemsz != 8) || nitem > len / elemsz ||
      (nitem && !key) || (nullmap && nitem && (nitem - 1) / 8 >= nullmaplen)) {
    if (nitem) memset(out, 0, nitem);
    return PBITMAP_INVALID_INPUT;
  }
  uint64_t cur = UINT64_MAX;
  const pb_page_t *p = NULL;
  for (size_t i = 0, j = 0; i < nitem; i++, j += elemsz) {
    if (nullmap && pb_null(nullmap, i)) {
      out[i] = 0;
      continue;
    }
    const uint64_t v = pb_decode(data + j, elemsz), idx = v >> BITS;
    if (idx != cur) {
      cur = idx;
      p = pb_find(b, idx);
    }
    out[i] = (p ? pb_page_has(b, p, (uint16_t)(v & MASK)) : pb_flat_has(b, v)) ? 1 : 0;
  }
  return PBITMAP_OK;
}

int pbitmap_or_words(const void *pb, uint64_t base, uint64_t nbits, uint64_t *words) {
  const pbitmap_t *b = pb;
  if (!b || (base & 63) || (nbits && !words)) return PBITMAP_INVALID_INPUT;
  const uint64_t nwords = (nbits + 63) / 64;
  // the last word holds only the bits below nbits
  const uint64_t last = nbits & 63 ? (1ULL << (nbits & 63)) - 1 : ~0ULL;
  for (size_t i = 0; i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (!p->kind) continue;
    const uint64_t first = p->idx << BITS;
    if (p->kind == BITMAP || p->kind == RANGE) {
      const uint64_t *w = p->kind == BITMAP ? pb_bm(b, p->off) : b->rw + p->off + 1;
      const uint32_t nw = p->kind == BITMAP ? WORDS : (uint32_t)b->rw[p->off];
      const uint64_t from = first + (p->kind == BITMAP ? 0 : (uint64_t)p->cls * 64);
      for (uint32_t j = 0; j < nw; j++) {
        const uint64_t at = from + (uint64_t)j * 64;
        if (!w[j] || at < base) continue;
        const uint64_t wi = (at - base) / 64;
        if (wi < nwords) words[wi] |= wi == nwords - 1 ? w[j] & last : w[j];
      }
    } else {
      for (uint32_t j = 0; j < p->n; j++) {
        const uint64_t k = first + b->seg[p->off + j];
        if (k >= base && k - base < nbits) words[(k - base) >> 6] |= 1ULL << ((k - base) & 63);
      }
    }
  }
  for (size_t i = 0; i < b->nkeys; i++) {
    const uint64_t k = b->keys[i];
    if (k >= base && k - base < nbits) words[(k - base) >> 6] |= 1ULL << ((k - base) & 63);
  }
  return PBITMAP_OK;
}

// pb_walk calls fn on each key, page by page in slot order and then the buffered keys,
// without allocating; false when fn stops it.
static bool pb_walk(const pbitmap_t *b, bool (*fn)(uint64_t key, void *state), void *state) {
  bool ok = true;
  for (size_t i = 0; ok && i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (!p->kind) continue;
    const uint64_t first = p->idx << BITS;
    if (p->kind == BITMAP || p->kind == RANGE) {
      const uint64_t *w = p->kind == BITMAP ? pb_bm(b, p->off) : b->rw + p->off + 1;
      const uint32_t nw = p->kind == BITMAP ? WORDS : (uint32_t)b->rw[p->off];
      const uint64_t from = first + (p->kind == BITMAP ? 0 : (uint64_t)p->cls * 64);
      for (uint32_t j = 0; ok && j < nw; j++)
        for (uint64_t x = w[j]; ok && x; x &= x - 1) ok = fn(from + (uint64_t)j * 64 + (uint64_t)__builtin_ctzll(x), state);
    } else {
      for (uint32_t j = 0; ok && j < p->n; j++) ok = fn(first + b->seg[p->off + j], state);
    }
  }
  for (size_t ki = 0; ok && ki < b->nkeys; ki++) ok = fn(b->keys[ki], state);
  return ok;
}

typedef struct {
  uint64_t *out;
  size_t n, cap;
} pb_out_t;

static bool pb_put(uint64_t key, void *state) {
  pb_out_t *o = state;
  if (o->n == o->cap) return false;
  o->out[o->n++] = key;
  return true;
}

size_t pbitmap_keys(const void *pb, uint64_t *out, size_t cap) {
  if (!pb) return 0;
  pb_out_t o = {out, 0, cap};
  if (!pb_walk(pb, pb_put, &o)) return SIZE_MAX;
  pbitmap_sort_keys(out, o.n);
  return o.n;
}

int pbitmap_foreach(const void *pb, bool (*fn)(uint64_t key, void *state), void *state) {
  if (pb && fn) pb_walk(pb, fn, state);
  return PBITMAP_OK;
}

// ---- serialization: the bytes are the read-only set

#define MAGIC 0x3250424D4F4DULL  // "MOMBP2"
#define HEAD_WORDS 10

_Static_assert(sizeof(pb_page_t) == 16, "page slot is 16 bytes");
_Static_assert(sizeof(size_t) == sizeof(uint64_t), "bucket starts are 8 bytes");

static size_t pb_pad8(size_t n) {
  return (n + 7) & ~(size_t)7;
}

// pb_layout counts what the bytes of b hold: 16-bit offsets of its segments, its bitmaps
// and the words of its RANGE pages with their counts.
static void pb_layout(const pbitmap_t *b, size_t *segn, size_t *nbm, size_t *nrw) {
  *segn = *nbm = *nrw = 0;
  for (size_t i = 0; b->npages && i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (p->kind == BITMAP) {
      (*nbm)++;
    } else if (p->kind == RANGE) {
      *nrw += 1 + b->rw[p->off];
    } else if (p->kind) {
      *segn += p->n;
    }
  }
}

size_t pbitmap_serialized_size(const void *pb) {
  const pbitmap_t *b = pb;
  size_t n = HEAD_WORDS * sizeof(uint64_t);
  if (!b) return n;
  size_t segn, nbm, nrw;
  pb_layout(b, &segn, &nbm, &nrw);
  if (b->npages) n += b->cap * sizeof(pb_page_t);
  n += pb_pad8(segn * sizeof(uint16_t)) + nbm * PAGE_BYTES + nrw * sizeof(uint64_t) + b->nkeys * sizeof(uint64_t);
  if (b->nkeys) n += (b->nb + 1) * sizeof(uint64_t);
  return n;
}

bool pbitmap_serialize_into(const void *pb, uint8_t *buf, size_t len) {
  const pbitmap_t *b = pb;
  if (!b || !buf || !b->readable || len != pbitmap_serialized_size(pb)) return false;
  size_t segn, nbm, nrw;
  pb_layout(b, &segn, &nbm, &nrw);
  const size_t cap = b->npages ? b->cap : 0;
  const uint64_t head[HEAD_WORDS] = {MAGIC, cap, b->npages, segn, nbm, nrw, b->nkeys,
                                     b->nkeys ? b->nb : 0, b->blo, (uint64_t)b->bsh};
  memcpy(buf, head, sizeof(head));
  uint8_t *slots = buf + sizeof(head);
  uint8_t *seg = slots + cap * sizeof(pb_page_t);
  uint8_t *bm = seg + pb_pad8(segn * sizeof(uint16_t));
  uint8_t *rw = bm + nbm * PAGE_BYTES;
  uint8_t *keys = rw + nrw * sizeof(uint64_t);
  memset(seg, 0, (size_t)(bm - seg));
  uint32_t so = 0, bo = 0, ro = 0;
  for (size_t i = 0; i < cap; i++) {
    pb_page_t p = b->slots[i];
    if (p.kind == BITMAP) {
      memcpy(bm + (size_t)bo * PAGE_BYTES, pb_bm(b, p.off), PAGE_BYTES);
      p.off = bo++;
      p.cls = 0;
    } else if (p.kind == RANGE) {
      const size_t nw = 1 + b->rw[p.off];
      memcpy(rw + (size_t)ro * sizeof(uint64_t), b->rw + p.off, nw * sizeof(uint64_t));
      p.off = ro;
      ro += (uint32_t)nw;
    } else if (p.kind) {
      memcpy(seg + (size_t)so * sizeof(uint16_t), b->seg + p.off, p.n * sizeof(uint16_t));
      p.off = so;
      p.kind = SEG;
      p.cls = 0;
      so += p.n;
    } else {
      memset(&p, 0, sizeof(p));
    }
    memcpy(slots + i * sizeof(pb_page_t), &p, sizeof(p));
  }
  if (b->nkeys) {
    memcpy(keys, b->keys, b->nkeys * sizeof(uint64_t));
    memcpy(keys + b->nkeys * sizeof(uint64_t), b->bstart, (b->nb + 1) * sizeof(uint64_t));
  }
  return true;
}

// pb_words_range adds the keys of the nw words w, the first covering key first, to the
// count and range of b; false when a word at either end is empty.
static bool pb_words_range(pbitmap_t *b, const uint64_t *w, uint32_t nw, uint64_t first, uint64_t *n) {
  if (!w[0] || !w[nw - 1]) return false;
  for (uint32_t j = 0; j < nw; j++) {
    if (!w[j]) continue;
    const uint64_t at = first + (uint64_t)j * 64;
    const uint64_t lo = at + (uint64_t)__builtin_ctzll(w[j]), hi = at + 63 - (uint64_t)__builtin_clzll(w[j]);
    b->lo = lo < b->lo ? lo : b->lo;
    b->hi = hi > b->hi ? hi : b->hi;
    *n += (uint64_t)__builtin_popcountll(w[j]);
  }
  return true;
}

// pb_check validates a loaded set and computes its count and range; false when the
// bytes are not a set pbitmap_serialize_into writes.
static bool pb_check(pbitmap_t *b, size_t segn, size_t nbm, size_t nrw) {
  size_t used = 0, so = 0, bo = 0, ro = 0;
  if (b->cap) {
    size_t most = MIN_SLOTS;
    while ((b->npages + 1) * 2 > most) most *= 2;
    if (b->cap < MIN_SLOTS || b->npages * 2 > b->cap || b->cap > most) return false;
  }
  for (size_t i = 0; i < b->cap; i++) {
    const pb_page_t *p = &b->slots[i];
    if (!p->kind) {
      if (p->idx || p->off || p->n || p->cls) return false;
      continue;
    }
    used++;
    if (p->idx > (UINT64_MAX >> BITS) || pb_find(b, p->idx) != p) return false;
    const uint64_t first = p->idx << BITS;
    if (p->kind == BITMAP) {
      uint64_t n = 0;
      if (p->off >= nbm || p->off != bo++ || p->n || p->cls) return false;
      const uint64_t *w = pb_bm(b, p->off);
      for (uint32_t j = 0; j < WORDS; j++) n += (uint64_t)__builtin_popcountll(w[j]);
      if (!n) return false;
      n = 0;
      // the first and last non-empty words bound the page's range
      uint32_t lo = 0, hi = WORDS - 1;
      while (!w[lo]) lo++;
      while (!w[hi]) hi--;
      pb_words_range(b, w + lo, hi - lo + 1, first + (uint64_t)lo * 64, &n);
      b->added += n;
    } else if (p->kind == RANGE) {
      if (p->off >= nrw || p->off != ro) return false;
      const uint64_t nw = b->rw[p->off];
      uint64_t n = 0;
      if (!nw || nw > nrw - p->off - 1 || nw >= WORDS || p->cls + nw > WORDS) return false;
      ro += 1 + nw;
      if (!pb_words_range(b, b->rw + p->off + 1, (uint32_t)nw, first + (uint64_t)p->cls * 64, &n)) return false;
      if (n != p->n) return false;
      b->added += n;
    } else if (p->kind == SEG) {
      if (!p->n || p->n >= SPAN || p->cls || p->off != so || p->off > segn || p->n > segn - p->off) return false;
      so += p->n;
      const uint16_t *o = b->seg + p->off;
      for (uint32_t j = 0; j < p->n; j++)
        if (o[j] >= SPAN || (j && o[j] <= o[j - 1])) return false;
      b->lo = first + o[0] < b->lo ? first + o[0] : b->lo;
      b->hi = first + o[p->n - 1] > b->hi ? first + o[p->n - 1] : b->hi;
      b->added += p->n;
    } else {
      return false;
    }
  }
  if (used != b->npages || so != segn || bo != nbm || ro != nrw) return false;
  for (size_t j = segn; j < pb_pad8(segn * 2) / 2; j++)
    if (b->seg[j]) return false;
  if (!b->nkeys) return b->blo == 0 && b->bsh == 0;
  if (b->bsh < 0 || b->bsh > 63 || !b->nb || b->bstart[0] != 0 || b->bstart[b->nb] != b->nkeys) return false;
  for (size_t k = 0; k < b->nb; k++)
    if (b->bstart[k] > b->bstart[k + 1]) return false;
  int sh;
  size_t nb;
  pb_shape(b->keys[0], b->keys[b->nkeys - 1], &sh, &nb);
  if (b->blo != b->keys[0] || b->bsh != sh || b->nb != nb) return false;
  for (size_t k = 0, i = 0, run = 0; i < b->nkeys; i++) {
    const uint64_t key = b->keys[i];
    if ((i && key <= b->keys[i - 1]) || key < b->blo || pb_find(b, key >> BITS)) return false;
    run = i && (b->keys[i - 1] >> BITS) == (key >> BITS) ? run + 1 : 1;
    if (run >= UINT8_MAX) return false;
    while (k < b->nb && b->bstart[k + 1] <= i) k++;
    if (k >= b->nb || (key - b->blo) >> b->bsh != k) return false;
  }
  b->lo = b->keys[0] < b->lo ? b->keys[0] : b->lo;
  b->hi = b->keys[b->nkeys - 1] > b->hi ? b->keys[b->nkeys - 1] : b->hi;
  b->added += b->nkeys;
  return true;
}

int pbitmap_load(const void *data, size_t len, void **out) {
  if (!out) return PBITMAP_INVALID_INPUT;
  *out = NULL;
  uint64_t h[HEAD_WORDS];
  if (!data || len < sizeof(h)) return PBITMAP_INVALID_INPUT;
  memcpy(h, data, sizeof(h));
  const uint64_t cap = h[1], np = h[2], segn = h[3], nbm = h[4], nrw = h[5], nk = h[6], nb = h[7];
  // every count is bounded by len before the sizes are added up
  if (h[0] != MAGIC || cap > len / sizeof(pb_page_t) || np > cap || (cap && (np == cap || (cap & (cap - 1)))) ||
      (!cap != !np) || segn > len / 2 || nbm > len / PAGE_BYTES || nrw > len / 8 || nk > len / 8 || nb > len / 8 ||
      (nk && !nb) || (!nk && nb) || h[9] > 63)
    return PBITMAP_INVALID_INPUT;
  const size_t want = sizeof(h) + cap * sizeof(pb_page_t) + pb_pad8(segn * 2) + nbm * PAGE_BYTES + nrw * 8 +
                      nk * 8 + (nk ? (nb + 1) * 8 : 0);
  if (want != len) return PBITMAP_INVALID_INPUT;
  const size_t at = (sizeof(pbitmap_t) + 63) & ~(size_t)63;
  pbitmap_t *b = malloc(at + len);
  if (!b) return PBITMAP_OOM;
  memset(b, 0, sizeof(*b));
  uint8_t *body = (uint8_t *)b + at;
  memcpy(body, data, len);
  b->loaded = at + len;
  b->cap = cap;
  b->npages = np;
  b->slots = (pb_page_t *)(body + sizeof(h));
  b->seg = (uint16_t *)((uint8_t *)b->slots + cap * sizeof(pb_page_t));
  b->bmflat = (uint64_t *)((uint8_t *)b->seg + pb_pad8(segn * 2));
  b->rw = b->bmflat + nbm * WORDS;
  b->keys = b->rw + nrw;
  b->nkeys = nk;
  b->nb = nb;
  b->bstart = nk ? (size_t *)(b->keys + nk) : NULL;
  b->blo = h[8];
  b->bsh = (int)h[9];
  b->ratio = PBITMAP_SPARSE_RATIO;
  for (int c = 0; c < NCLS; c++) b->freel[c] = NONE;
  b->lo = UINT64_MAX;
  b->packed = true;
  b->readable = true;
  if (!pb_check(b, segn, nbm, nrw)) {
    free(b);
    return PBITMAP_INVALID_INPUT;
  }
  *out = b;
  return PBITMAP_OK;
}
