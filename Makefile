CC ?= cc
# The flags the library needs; CFLAGS adds to them.
BASE_CFLAGS = -O3 -std=gnu11 -Wall -Wextra
override CFLAGS := $(BASE_CFLAGS) $(CFLAGS)
# The target CPU is a fixed baseline for the compiler's target, never the build host's:
# haswell on x86_64, armv8-a on arm64 (no SVE). Override MARCH to change it.
TARGET := $(shell $(CC) -dumpmachine 2>/dev/null)
ifneq ($(filter x86_64-% amd64-%,$(TARGET)),)
MARCH ?= -march=haswell
else ifneq ($(filter aarch64-% arm64-%,$(TARGET)),)
MARCH ?= -march=armv8-a
endif
UBSAN_FLAGS = -O1 -g -std=gnu11 -Wall -Wextra -fsanitize=undefined -fno-sanitize-recover=all
CPPFLAGS += -Iinclude
LDLIBS = -lpthread
BUILD = build

# CRoaring for the benchmark: a directory with include/roaring.h and lib/libroaring.a.
ROARING_DIR ?= /usr/local

.PHONY: all lib shared test test-go test-python comb bench bench-scan bench-build clean

all: lib

lib: $(BUILD)/libpbitmap.a

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/pbitmap.o: src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MARCH) -fPIC -c src/pbitmap.c -o $@

$(BUILD)/libpbitmap.a: $(BUILD)/pbitmap.o
	$(AR) rcs $@ $^

ifeq ($(shell uname -s),Darwin)
SHARED_EXT = dylib
else
SHARED_EXT = so
endif

shared: $(BUILD)/libpbitmap.$(SHARED_EXT)

$(BUILD)/libpbitmap.$(SHARED_EXT): src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MARCH) -fPIC -shared -o $@ src/pbitmap.c $(LDLIBS)

$(BUILD)/test_pbitmap: tests/test_pbitmap.c src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MARCH) -o $@ tests/test_pbitmap.c src/pbitmap.c $(LDLIBS)

$(BUILD)/test_pbitmap_ubsan: tests/test_pbitmap.c src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(UBSAN_FLAGS) -o $@ tests/test_pbitmap.c src/pbitmap.c $(LDLIBS)

$(BUILD)/test_pbitmap_comb: tests/test_pbitmap_comb.c | $(BUILD)
	$(CC) $(CFLAGS) $(MARCH) -o $@ tests/test_pbitmap_comb.c $(LDLIBS)

$(BUILD)/compare: bench/compare.c src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MARCH) -I$(ROARING_DIR)/include -o $@ bench/compare.c src/pbitmap.c $(ROARING_DIR)/lib/libroaring.a $(LDLIBS)

# Unit tests, optimized and with UndefinedBehaviorSanitizer.
test: $(BUILD)/test_pbitmap $(BUILD)/test_pbitmap_ubsan
	$(BUILD)/test_pbitmap
	$(BUILD)/test_pbitmap_ubsan

test-go:
	go test -race -count=1 ./go/

# Uses the library from 'make shared' (or an installed package).
test-python: shared
	cd python/tests && PYTHONPATH=.. python3 -m unittest -v test_pbitmap

# The design test: every key shape against a sorted reference, 1M keys, with and
# without worker sort.
comb: $(BUILD)/test_pbitmap_comb
	$(BUILD)/test_pbitmap_comb 1

bench: $(BUILD)/compare
	$(BUILD)/compare

$(BUILD)/scan: bench/scan.c src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MARCH) -I$(ROARING_DIR)/include -o $@ bench/scan.c src/pbitmap.c $(ROARING_DIR)/lib/libroaring.a $(LDLIBS)

# A filtered scan: build the membership, then test every row of a 20M-row table once.
bench-scan: $(BUILD)/scan
	$(BUILD)/scan

$(BUILD)/build_bench: bench/build.c src/pbitmap.c include/pbitmap.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(MARCH) -o $@ bench/build.c src/pbitmap.c $(LDLIBS)

# Build cost in batches of 8192 keys: one set, 8 collectors merged, adds after a finalize.
# No CRoaring needed; compare two revisions with the same machine and arguments.
bench-build: $(BUILD)/build_bench
	$(BUILD)/build_bench

clean:
	rm -rf $(BUILD)
