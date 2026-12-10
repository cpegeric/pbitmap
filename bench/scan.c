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

// Build a membership from the rows a filter passes, then test every row of the table
// once: the cost of a filtered scan. Tables of 20M rows: td has ids 1..20M scanned in
// order, tr random 62-bit ids. Filters pass 0.1%, 1%, 10% or 50% of the rows, chosen
// uniformly or (td) in runs of 100 consecutive rows. Keys are added and tested in scan
// order in batches of 8192. Every structure must find the same rows.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include "pbitmap.h"
#include "roaring.h"

#define BATCH 8192
#define ROWS 20000000u

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static uint64_t st;
static uint64_t rnd(void) { st ^= st << 13; st ^= st >> 7; st ^= st << 17; return st; }

typedef struct { double build, probe; uint64_t hits; } result_t;

static result_t run_pbitmap(const uint64_t *keys, size_t n, const uint64_t *rows, uint32_t ratio, uint8_t *res) {
  result_t r = {0};
  double t0 = now();
  void *pb;
  pbitmap_create(&pb, ratio, 0);
  for (size_t i = 0; i < n; i += BATCH) {
    size_t m = n - i < BATCH ? n - i : BATCH;
    pbitmap_add_fixed_from(pb, keys + i, m * 8, 8, m, NULL, 0, 0, 0);
  }
  pbitmap_finalize(pb, 0);
  double t1 = now();
  for (size_t i = 0; i < ROWS; i += BATCH) {
    size_t m = ROWS - i < BATCH ? ROWS - i : BATCH;
    pbitmap_test_fixed(pb, rows + i, m * 8, 8, m, NULL, 0, res);
    for (size_t j = 0; j < m; j++) r.hits += res[j];
  }
  r.build = t1 - t0;
  r.probe = now() - t1;
  pbitmap_free(pb);
  return r;
}

static result_t run_roaring(const uint64_t *keys, size_t n, const uint64_t *rows) {
  result_t r = {0};
  double t0 = now();
  roaring64_bitmap_t *rb = roaring64_bitmap_create();
  for (size_t i = 0; i < n; i += BATCH) roaring64_bitmap_add_many(rb, n - i < BATCH ? n - i : BATCH, keys + i);
  roaring64_bitmap_run_optimize(rb);
  double t1 = now();
  for (size_t i = 0; i < ROWS; i++) r.hits += roaring64_bitmap_contains(rb, rows[i]);
  r.build = t1 - t0;
  r.probe = now() - t1;
  roaring64_bitmap_free(rb);
  return r;
}

static result_t run_sorted64(const uint64_t *keys, size_t n, const uint64_t *rows, uint64_t *buf) {
  result_t r = {0};
  double t0 = now();
  memcpy(buf, keys, n * 8);
  pbitmap_sort_keys(buf, n);
  size_t m = 0;
  for (size_t i = 0; i < n; i++)
    if (m == 0 || buf[m - 1] != buf[i]) buf[m++] = buf[i];
  double t1 = now();
  for (size_t i = 0; i < ROWS; i++) {
    size_t lo = 0, len = m;
    while (len > 1) {
      size_t half = len / 2;
      lo = buf[lo + half - 1] < rows[i] ? lo + half : lo;
      len -= half;
    }
    r.hits += m && buf[lo] == rows[i];
  }
  r.build = t1 - t0;
  r.probe = now() - t1;
  return r;
}

static result_t run_flat(const uint64_t *keys, size_t n, const uint64_t *rows, uint64_t lo, uint64_t hi) {
  result_t r = {0};
  double t0 = now();
  const uint64_t base = lo & ~63ULL;
  uint64_t *bm = calloc((hi - base) / 64 + 1, 8);
  for (size_t i = 0; i < n; i++) bm[(keys[i] - base) >> 6] |= 1ULL << ((keys[i] - base) & 63);
  double t1 = now();
  for (size_t i = 0; i < ROWS; i++) {
    const uint64_t v = rows[i], d = v - base;
    r.hits += v >= base && v <= hi && (bm[d >> 6] >> (d & 63) & 1);
  }
  r.build = t1 - t0;
  r.probe = now() - t1;
  free(bm);
  return r;
}

int main(void) {
  uint64_t *rows = malloc((size_t)ROWS * 8), *keys = malloc((size_t)ROWS * 8), *buf = malloc((size_t)ROWS * 8);
  uint8_t *res = malloc(BATCH);
  const double rates[] = {0.001, 0.01, 0.1, 0.5};
  printf("Build + test of every row, ms (build + probe); %u rows\n\n", ROWS);
  printf("| table | filter | pbitmap 1/16 | pbitmap 1/64 | CRoaring | sorted64 | flat bitmap |\n");
  printf("|---|---|---|---|---|---|---|\n");
  for (int t = 0; t < 2; t++) {
    st = 88172645463325252ULL;
    for (size_t i = 0; i < ROWS; i++) rows[i] = t == 0 ? i + 1 : rnd() >> 2;
    for (int sel = 0; sel < (t == 0 ? 2 : 1); sel++)
      for (int ri = 0; ri < 4; ri++) {
        const double rate = rates[ri];
        size_t n = 0;
        bool pass = false;
        st = 1234567ULL + (uint64_t)ri;
        for (size_t i = 0; i < ROWS; i++) {
          // uniform: each row by its own draw; runs: each block of 100 rows together
          if (sel == 0 || i % 100 == 0) pass = (double)(rnd() >> 11) / 9007199254740992.0 < rate;
          if (pass) keys[n++] = rows[i];
        }
        uint64_t lo = UINT64_MAX, hi = 0;
        for (size_t i = 0; i < n; i++) {
          lo = keys[i] < lo ? keys[i] : lo;
          hi = keys[i] > hi ? keys[i] : hi;
        }
        result_t r[5];
        r[0] = run_pbitmap(keys, n, rows, 16, res);
        r[1] = run_pbitmap(keys, n, rows, 64, res);
        r[2] = run_roaring(keys, n, rows);
        r[3] = run_sorted64(keys, n, rows, buf);
        const int flat = t == 0;
        if (flat) r[4] = run_flat(keys, n, rows, lo, hi);
        for (int j = 1; j < (flat ? 5 : 4); j++)
          if (r[j].hits != r[0].hits) {
            fprintf(stderr, "MISMATCH table %d rate %g structure %d: %llu vs %llu\n", t, rate, j,
                    (unsigned long long)r[j].hits, (unsigned long long)r[0].hits);
            return 1;
          }
        char cell[5][48];
        for (int j = 0; j < 5; j++) {
          if (j == 4 && !flat) {
            snprintf(cell[j], sizeof(cell[j]), "-");
            continue;
          }
          snprintf(cell[j], sizeof(cell[j]), "%.0f (%.1f + %.0f)", r[j].build + r[j].probe, r[j].build, r[j].probe);
        }
        printf("| %s | %g%% %s | %s | %s | %s | %s | %s |\n", t == 0 ? "td (ids 1..20M)" : "tr (random ids)", rate * 100,
               sel == 0 ? "uniform" : "runs of 100", cell[0], cell[1], cell[2], cell[3], cell[4]);
        fflush(stdout);
      }
  }
  return 0;
}
