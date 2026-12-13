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

package pbitmap

import (
	"bytes"
	"errors"
	"math/rand"
	"runtime"
	"slices"
	"sync"
	"testing"
)

func distinct(keys []uint64) []uint64 {
	out := slices.Clone(keys)
	slices.Sort(out)
	return slices.Compact(out)
}

func check(t *testing.T, b *Bitmap, want []uint64) {
	t.Helper()
	if got := b.Count(); got != uint64(len(want)) {
		t.Fatalf("count %d, want %d", got, len(want))
	}
	if got := b.Keys(); !slices.Equal(got, want) {
		t.Fatalf("keys differ: %d keys, want %d", len(got), len(want))
	}
	if len(want) > 0 {
		lo, hi, ok := b.Range()
		if !ok || lo != want[0] || hi != want[len(want)-1] {
			t.Fatalf("range %d..%d %v, want %d..%d", lo, hi, ok, want[0], want[len(want)-1])
		}
	}
	probe := make([]uint64, 0, 2*len(want))
	for _, k := range want {
		probe = append(probe, k, k+1)
	}
	res := Test(b, probe, nil)
	for i, k := range probe {
		_, found := slices.BinarySearch(want, k)
		if (res[i] == 1) != found || b.Contains(k) != found {
			t.Fatalf("key %d: test %d contains %v, want %v", k, res[i], b.Contains(k), found)
		}
	}
}

func shapes() map[string][]uint64 {
	r := rand.New(rand.NewSource(1))
	out := map[string][]uint64{}
	var dense, sparse, random, clustered []uint64
	for i := uint64(0); i < 200000; i++ {
		dense = append(dense, i*2)
		sparse = append(sparse, i<<20)
		random = append(random, r.Uint64())
		clustered = append(clustered, (i/100)<<16|i%100)
	}
	out["dense"], out["sparse"], out["random"], out["clustered"] = dense, sparse, random, clustered
	return out
}

func TestShapes(t *testing.T) {
	for name, keys := range shapes() {
		t.Run(name, func(t *testing.T) {
			b := New()
			defer b.Free()
			for i := 0; i < len(keys); i += 8192 {
				if err := Add(b, keys[i:min(i+8192, len(keys))]); err != nil {
					t.Fatal(err)
				}
			}
			check(t, b, distinct(keys))
		})
	}
}

func TestMergeCollectors(t *testing.T) {
	for name, keys := range shapes() {
		t.Run(name, func(t *testing.T) {
			parts := make([]*Bitmap, 4)
			var wg sync.WaitGroup
			for p := range parts {
				parts[p] = New()
				wg.Add(1)
				go func(p int) {
					defer wg.Done()
					for i := p * 8192; i < len(keys); i += 8192 * len(parts) {
						if err := Add(parts[p], keys[i:min(i+8192, len(keys))]); err != nil {
							t.Error(err)
						}
					}
				}(p)
			}
			wg.Wait()
			if err := parts[0].Merge(parts[1:]...); err != nil {
				t.Fatal(err)
			}
			defer parts[0].Free()
			check(t, parts[0], distinct(keys))
		})
	}
}

func TestKeyTypes(t *testing.T) {
	b := New()
	defer b.Free()
	if err := Add(b, []int8{-1, 3}); err != nil {
		t.Fatal(err)
	}
	if err := Add(b, []uint32{1 << 20}); err != nil {
		t.Fatal(err)
	}
	check(t, b, []uint64{3, 255, 1 << 20})
	if got := Test(b, []int8{-1, 2}, nil); got[0] != 1 || got[1] != 0 {
		t.Fatalf("int8 test %v", got)
	}
}

func TestMemoryLimit(t *testing.T) {
	keys := shapes()["random"]
	b, err := NewWithOptions(Options{MemoryLimit: 64 << 10})
	if err != nil {
		t.Fatal(err)
	}
	defer b.Free()
	start, stops := 0, 0
	for {
		err := AddFrom(b, keys, start)
		var be *BudgetError
		if !errors.As(err, &be) {
			if err != nil {
				t.Fatal(err)
			}
			break
		}
		stops++
		if b.MemoryBytes() > b.limit {
			t.Fatalf("holds %d over limit %d", b.MemoryBytes(), b.limit)
		}
		start = be.Next
		b.SetMemoryLimit(be.Need * 2)
	}
	if stops == 0 {
		t.Fatal("the limit never stopped an add")
	}
	b.SetMemoryLimit(0)
	check(t, b, distinct(keys))
}

func TestOptionsAndSerialization(t *testing.T) {
	if _, err := NewWithOptions(Options{EntryKeys: 1}); !errors.Is(err, ErrInvalidInput) {
		t.Fatalf("entry threshold 1: %v", err)
	}
	keys := shapes()["clustered"]
	b, err := NewWithOptions(Options{SparseRatio: 128, EntryKeys: 4})
	if err != nil {
		t.Fatal(err)
	}
	defer b.Free()
	if err := Add(b, keys); err != nil {
		t.Fatal(err)
	}
	data, err := b.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	c, err := Unmarshal(data)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Free()
	check(t, c, distinct(keys))
	again, err := c.MarshalBinary()
	if err != nil || !bytes.Equal(again, data) {
		t.Fatalf("a loaded bitmap writes other bytes: %v", err)
	}
	if err := Add(c, []uint64{1}); err == nil {
		t.Fatal("a loaded bitmap took a key")
	}
	if _, err := Unmarshal(data[:len(data)-3]); err == nil {
		t.Fatal("truncated bytes were accepted")
	}
}

func TestConcurrentReaders(t *testing.T) {
	keys := shapes()["random"]
	b := New()
	defer b.Free()
	if err := Add(b, keys); err != nil {
		t.Fatal(err)
	}
	if err := b.Finalize(); err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			res := Test(b, keys, nil)
			for i := range res {
				if res[i] != 1 {
					t.Errorf("key %d missing", keys[i])
					return
				}
			}
		}()
	}
	wg.Wait()
}

func BenchmarkAddRandom(b *testing.B) {
	keys := shapes()["random"]
	for i := 0; i < b.N; i++ {
		p := New()
		_ = Add(p, keys)
		_ = p.Finalize()
		p.Free()
	}
}

// A merge stopped by the memory limit keeps its sources and completes when repeated.
func TestMergeResumesAfterMemoryLimit(t *testing.T) {
	dst, src := New(), New()
	defer dst.Free()
	defer src.Free()
	if err := Add(dst, []uint64{1}); err != nil {
		t.Fatal(err)
	}
	if err := Add(src, []uint64{2, 3, 4}); err != nil {
		t.Fatal(err)
	}
	dst.SetMemoryLimit(1)
	var be *BudgetError
	if err := dst.Merge(src); !errors.As(err, &be) {
		t.Fatalf("merge under a 1-byte limit: %v", err)
	}
	dst.SetMemoryLimit(0)
	if err := dst.Merge(src); err != nil {
		t.Fatal(err)
	}
	check(t, dst, []uint64{1, 2, 3, 4})
	if src.ptr != nil {
		t.Fatal("a successful merge frees its sources")
	}
}

// Merging b into itself keeps b.
func TestMergeSelf(t *testing.T) {
	b := New()
	defer b.Free()
	if err := Add(b, []uint64{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	if err := b.Merge(b); err != nil {
		t.Fatal(err)
	}
	check(t, b, []uint64{1, 2, 3})
}

// A read whose C call is the bitmap's last use is not freed by the finalizer while C
// reads it.
func TestReadKeepsBitmapAlive(t *testing.T) {
	keys := make([]uint64, 1<<21)
	for i := range keys {
		keys[i] = uint64(i) * 2654435761
	}
	stop := make(chan struct{})
	done := make(chan struct{})
	go func() {
		defer close(done)
		for {
			select {
			case <-stop:
				return
			default:
				runtime.GC()
			}
		}
	}()
	defer func() { close(stop); <-done }()
	for i := 0; i < 5; i++ {
		n := 0
		for _, v := range testAsLastUse(keys) {
			n += int(v)
		}
		if n != len(keys) {
			t.Fatalf("iteration %d: %d of %d keys found", i, n, len(keys))
		}
	}
}

//go:noinline
func testAsLastUse(keys []uint64) []uint8 {
	b := New()
	if err := Add(b, keys); err != nil {
		panic(err)
	}
	if err := b.Finalize(); err != nil {
		panic(err)
	}
	return Test(b, keys, nil)
}

// Test reads every key before writing its result when out overlaps keys.
func TestTestOverlappingOut(t *testing.T) {
	b := New()
	defer b.Free()
	if err := Add(b, []uint8{42, 55, 60}); err != nil {
		t.Fatal(err)
	}
	buf := []uint8{42, 55, 60, 0}
	if got := Test(b, buf[:3], buf[1:4]); !slices.Equal(got, []uint8{1, 1, 1}) {
		t.Fatalf("got %v, want [1 1 1]", got)
	}
}

// A loaded bitmap refuses an add or a merge, even an empty one.
func TestLoadedRefusesEmptyWrites(t *testing.T) {
	b := New()
	defer b.Free()
	if err := Add(b, []uint64{1, 2}); err != nil {
		t.Fatal(err)
	}
	data, err := b.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	l, err := Unmarshal(data)
	if err != nil {
		t.Fatal(err)
	}
	defer l.Free()
	if err := Add(l, []uint64{}); !errors.Is(err, ErrInvalidInput) {
		t.Fatalf("empty add: %v", err)
	}
	if err := l.Merge(); !errors.Is(err, ErrInvalidInput) {
		t.Fatalf("empty merge: %v", err)
	}
	if err := Add(b, []uint64{}); err != nil {
		t.Fatalf("control: empty add to a built bitmap: %v", err)
	}
	check(t, l, []uint64{1, 2})
}
