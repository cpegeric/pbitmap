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

// Memory, build time and lookup time of one key set in a paged bitmap, a CRoaring
// roaring64 bitmap, a sorted array of 64-bit keys (sorted64) and a flat bitmap over the
// key range, for ten key shapes of 2M keys.
//   - memory: the paged bitmap's own count; CRoaring's live allocations (counted through
//     its memory hook, with malloc_usable_size / malloc_size); 8 bytes per key for
//     sorted64; the key range / 8 for the bitmap.
//   - build: adds in batches of 8192 rows and finalize (CRoaring: add_many and
//     run_optimize; sorted64: append, sort and deduplicate once).
//   - lookup: 1M keys, half present and half uniform over the key range, tested in
//     batches of 8192 (CRoaring: one contains per key).
// Every structure must return the same hits. Best of 3 runs.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#define usable_size malloc_size
#else
#include <malloc.h>
#define usable_size malloc_usable_size
#endif
#include "pbitmap.h"
#include "roaring.h"

#define BATCH 8192
#define REPS 3

static long long live;
static void *h_malloc(size_t n) { void *p = malloc(n); if (p) live += (long long)usable_size(p); return p; }
static void *h_calloc(size_t a, size_t b) { void *p = calloc(a, b); if (p) live += (long long)usable_size(p); return p; }
static void *h_realloc(void *o, size_t n) {
  long long old = o ? (long long)usable_size(o) : 0;
  void *p = realloc(o, n);
  if (p) live += (long long)usable_size(p) - old;
  return p;
}
static void h_free(void *p) { if (p) live -= (long long)usable_size(p); free(p); }
static void *h_amalloc(size_t al, size_t n) {
  void *p = NULL;
  if (posix_memalign(&p, al < sizeof(void *) ? sizeof(void *) : al, n)) return NULL;
  live += (long long)usable_size(p);
  return p;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static uint64_t st = 88172645463325252ULL;
static uint64_t rnd(void) { st ^= st << 13; st ^= st >> 7; st ^= st << 17; return st; }
static volatile uint64_t sink;

// sorted64: keys appended, then sorted and deduplicated once.
static size_t s64_finalize(uint64_t *a, size_t n) {
  mo_pbitmap_sort_keys(a, n);
  size_t m = 0;
  for (size_t i = 0; i < n; i++)
    if (m == 0 || a[m - 1] != a[i]) a[m++] = a[i];
  return m;
}
static void s64_test(const uint64_t *a, size_t n, const uint64_t *k, size_t nk, uint8_t *res) {
  for (size_t i = 0; i < nk; i++) {
    size_t lo = 0, len = n;
    while (len > 1) {
      size_t half = len / 2;
      lo = a[lo + half - 1] < k[i] ? lo + half : lo;
      len -= half;
    }
    res[i] = n && a[lo] == k[i];
  }
}

static void fill(int s, uint64_t *k, size_t n) {
  uint64_t x = 1;
  for (size_t i = 0; i < n; i++) {
    switch (s) {
    case 0: k[i] = x++; break;
    case 1: k[i] = (x += 2); break;
    case 2: k[i] = (x += 10); break;
    case 3: k[i] = (x += 1 + rnd() % 199); break;
    case 4: k[i] = (x += 1 + rnd() % 1999); break;
    case 5: k[i] = (x += (i % 1000) ? 1 : 1 + rnd() % 100000); break;
    case 6: k[i] = (x += (i % 100) ? 1 : 1 + rnd() % 10000); break;
    case 7: k[i] = (x += (i % 10) ? 1 : 1 + rnd() % 1000); break;
    case 8: k[i] = (i / 2) << 13 | (i % 2); break;
    default: k[i] = rnd() >> 2; break;
    }
  }
}

int main(void) {
  roaring_memory_t hook = {h_malloc, h_realloc, h_calloc, h_free, h_amalloc, h_free};
  roaring_init_memory_hook(hook);
  const size_t n = 2000000, np = 1000000;
  const char *names[] = {"dense 100%", "dense 50%", "dense 10%", "uniform 1%", "uniform 0.1%",
                         "runs of 1000", "runs of 100", "runs of 10", "2 keys per page", "random 62-bit"};
  uint64_t *k = malloc(n * 8), *probe = malloc(np * 8), *s64 = malloc(n * 8);
  uint8_t *res = malloc(BATCH);
  double mem[10][6], bt[10][4], lt[10][4];
  int flat[10];
  for (int s = 0; s < 10; s++) {
    fill(s, k, n);
    uint64_t lo = UINT64_MAX, hi = 0;
    for (size_t i = 0; i < n; i++) {
      lo = k[i] < lo ? k[i] : lo;
      hi = k[i] > hi ? k[i] : hi;
    }
    for (size_t i = 0; i < np; i++) probe[i] = i % 2 ? k[rnd() % n] : lo + rnd() % (hi - lo + 1);
    flat[s] = (hi - lo) < (1ULL << 33);
    for (int j = 0; j < 4; j++) bt[s][j] = lt[s][j] = 1e18;
    for (int r = 0; r < REPS; r++) {
      double t0 = now();
      void *pb;
      mo_pbitmap_create(&pb, 0, 0);
      for (size_t i = 0; i < n; i += BATCH) {
        size_t m = n - i < BATCH ? n - i : BATCH;
        mo_pbitmap_add_fixed_from(pb, k + i, m * 8, 8, m, NULL, 0, 0, 0);
      }
      mo_pbitmap_finalize(pb, 0);
      double t1 = now();
      live = 0;
      roaring64_bitmap_t *rb = roaring64_bitmap_create();
      for (size_t i = 0; i < n; i += BATCH) roaring64_bitmap_add_many(rb, n - i < BATCH ? n - i : BATCH, k + i);
      double rlive = (double)live;
      roaring64_bitmap_run_optimize(rb);
      roaring64_bitmap_shrink_to_fit(rb);
      double t2 = now();
      for (size_t i = 0; i < n; i += BATCH) memcpy(s64 + i, k + i, (n - i < BATCH ? n - i : BATCH) * 8);
      size_t ns = s64_finalize(s64, n);
      double t3 = now();
      uint64_t *bm = NULL, base = lo & ~63ULL;
      if (flat[s]) {
        bm = calloc((hi - base) / 64 + 1, 8);
        for (size_t i = 0; i < n; i++) bm[(k[i] - base) >> 6] |= 1ULL << ((k[i] - base) & 63);
      }
      double t4 = now();
      double b[4] = {t1 - t0, t2 - t1, t3 - t2, t4 - t3};
      for (int j = 0; j < 4; j++) bt[s][j] = b[j] < bt[s][j] ? b[j] : bt[s][j];
      if (r == 0) {
        mem[s][0] = (double)mo_pbitmap_bytes(pb) / n;
        mem[s][1] = rlive / n;
        mem[s][2] = (double)live / n;
        mem[s][3] = (double)((hi - lo) / 8 + 8) / n;
        mem[s][4] = (double)mo_pbitmap_serialized_size(pb) / n;
        mem[s][5] = (double)roaring64_bitmap_portable_size_in_bytes(rb) / n;
      }

      uint64_t hits[4] = {0};
      double u0 = now();
      for (size_t i = 0; i < np; i += BATCH) {
        size_t m = np - i < BATCH ? np - i : BATCH;
        mo_pbitmap_test_fixed(pb, probe + i, m * 8, 8, m, NULL, 0, res);
        for (size_t j = 0; j < m; j++) hits[0] += res[j];
      }
      double u1 = now();
      for (size_t i = 0; i < np; i++) hits[1] += roaring64_bitmap_contains(rb, probe[i]);
      double u2 = now();
      for (size_t i = 0; i < np; i += BATCH) {
        size_t m = np - i < BATCH ? np - i : BATCH;
        s64_test(s64, ns, probe + i, m, res);
        for (size_t j = 0; j < m; j++) hits[2] += res[j];
      }
      double u3 = now();
      if (flat[s]) {
        for (size_t i = 0; i < np; i++) {
          uint64_t d = probe[i] - base;
          hits[3] += probe[i] >= base && probe[i] <= hi && (bm[d >> 6] >> (d & 63) & 1);
        }
      }
      double u4 = now();
      if (hits[0] != hits[1] || hits[0] != hits[2] || (flat[s] && hits[0] != hits[3])) {
        fprintf(stderr, "MISMATCH in %s\n", names[s]);
        return 1;
      }
      sink += hits[0];
      double l[4] = {u1 - u0, u2 - u1, u3 - u2, u4 - u3};
      for (int j = 0; j < 4; j++) lt[s][j] = l[j] < lt[s][j] ? l[j] : lt[s][j];
      mo_pbitmap_free(pb);
      roaring64_bitmap_free(rb);
      free(bm);
    }
  }

  printf("Memory, bytes per key (2M keys)\n\n");
  printf("| keys | paged bitmap | CRoaring | CRoaring + runs | sorted64 | flat bitmap | paged, serialized | CRoaring, serialized |\n");
  printf("|---|---|---|---|---|---|---|---|\n");
  for (int s = 0; s < 10; s++)
    printf("| %s | %.2f | %.2f | %.2f | 8 | %.3g | %.2f | %.2f |\n", names[s], mem[s][0], mem[s][1], mem[s][2],
           mem[s][3], mem[s][4], mem[s][5]);
  printf("\nBuild ms and lookup ns per key (best of %d)\n\n", REPS);
  printf("| keys | build: paged bitmap | CRoaring | sorted64 | flat bitmap | lookup: paged bitmap | CRoaring | sorted64 | flat bitmap |\n");
  printf("|---|---|---|---|---|---|---|---|---|\n");
  for (int s = 0; s < 10; s++) {
    char fb[16] = "-", fl[16] = "-";
    if (flat[s]) {
      snprintf(fb, sizeof(fb), "%.2f", bt[s][3]);
      snprintf(fl, sizeof(fl), "%.1f", lt[s][3] * 1e6 / np);
    }
    printf("| %s | %.2f | %.2f | %.2f | %s | %.1f | %.1f | %.1f | %s |\n", names[s], bt[s][0], bt[s][1], bt[s][2], fb,
           lt[s][0] * 1e6 / np, lt[s][1] * 1e6 / np, lt[s][2] * 1e6 / np, fl);
  }
  return (int)(sink & 0);
}
