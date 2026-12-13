// Copyright 2026 Matrix Origin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Build cost of a set, in batches of 8192 keys as a database scan delivers them, for
// several key shapes:
//   one set      adds, then one finalize
//   8 collectors each takes every 8th batch, then the collectors are merged
//   re-add       half the keys, a finalize, then the other half and a finalize
// usage: build [keys (default 20000000)] [repeats (default 3)]; the best run is reported.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "pbitmap.h"

enum { BATCH = 8192, COLLECTORS = 8 };

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void must(int status, const char *what) {
    if (status != PBITMAP_OK) {
        fprintf(stderr, "%s: status %d\n", what, status);
        exit(1);
    }
}

static void add_batches(void *pb, const uint64_t *k, size_t from, size_t to, size_t step, size_t first) {
    for (size_t i = from + first * BATCH; i < to; i += step * BATCH) {
        const size_t m = to - i < BATCH ? to - i : BATCH;
        must(pbitmap_add_fixed_from(pb, k + i, m * 8, 8, m, NULL, 0, 0, 0), "add");
    }
}

int main(int argc, char **argv) {
    const size_t n = argc > 1 ? strtoull(argv[1], NULL, 10) : 20000000;
    const int repeats = argc > 2 ? atoi(argv[2]) : 3;
    uint64_t *k = malloc(n * sizeof(uint64_t));
    if (!k) return 1;
    const char *names[] = {"ascending dense", "ascending, 37 apart", "ascending, 20 per page",
                           "random 64-bit", "random below 1e9"};
    printf("%-24s %22s %22s %22s\n", "keys (batches of 8192)", "one set ns/key B/key", "8 collectors ns/key",
           "re-add ns/key");
    for (int shape = 0; shape < 5; shape++) {
        uint64_t s = 88172645463325252ULL;
        for (size_t i = 0; i < n; i++) {
            s ^= s << 13;
            s ^= s >> 7;
            s ^= s << 17;
            k[i] = shape == 0 ? i : shape == 1 ? i * 37 : shape == 2 ? i * 400 : shape == 3 ? s : s % 1000000000ULL;
        }
        double one = 1e30, many = 1e30, again = 1e30;
        uint64_t bytes = 0;
        for (int r = 0; r < repeats; r++) {
            void *pb;
            must(pbitmap_create(&pb, 0, 0), "create");
            double t = now();
            add_batches(pb, k, 0, n, 1, 0);
            must(pbitmap_finalize(pb, 0), "finalize");
            t = now() - t;
            one = t < one ? t : one;
            bytes = pbitmap_bytes(pb);
            pbitmap_free(pb);

            void *c[COLLECTORS];
            t = now();
            for (int j = 0; j < COLLECTORS; j++) {
                must(pbitmap_create(&c[j], 0, 0), "create");
                add_batches(c[j], k, 0, n, COLLECTORS, (size_t)j);
            }
            must(pbitmap_merge_all(c[0], c + 1, COLLECTORS - 1, 0), "merge");
            t = now() - t;
            many = t < many ? t : many;
            for (int j = 0; j < COLLECTORS; j++) pbitmap_free(c[j]);

            must(pbitmap_create(&pb, 0, 0), "create");
            t = now();
            add_batches(pb, k, 0, n / 2, 1, 0);
            must(pbitmap_finalize(pb, 0), "finalize");
            add_batches(pb, k, n / 2, n, 1, 0);
            must(pbitmap_finalize(pb, 0), "finalize");
            t = now() - t;
            again = t < again ? t : again;
            pbitmap_free(pb);
        }
        printf("%-24s %14.2f %7.2f %22.2f %22.2f\n", names[shape], one * 1e9 / (double)n, (double)bytes / (double)n,
               many * 1e9 / (double)n, again * 1e9 / (double)n);
    }
    free(k);
    return 0;
}
