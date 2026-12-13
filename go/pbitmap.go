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

// Package pbitmap is a Go binding of the paged bitmap C library: an exact set of
// unsigned integer keys in pages of 8192 keys, each page held as flat 8-byte keys,
// 16-bit offsets or a 1 KB bitmap depending on how many keys it has.
//
// A Bitmap is not safe for concurrent writes. Once Finalize has returned, any number of
// goroutines may call its read methods at once.
package pbitmap

/*
#cgo CFLAGS: -O3 -std=gnu11 -I${SRCDIR}/../include
#cgo LDFLAGS: -lpthread
#include <stdlib.h>
#include "pbitmap.h"
*/
import "C"

import (
	"errors"
	"fmt"
	"runtime"
	"slices"
	"unsafe"
)

// PageBits is the number of low key bits addressed within a page.
const PageBits = C.PBITMAP_PAGE_BITS

// Default sparse ratio (a page is a bitmap from 1/16 of its keys) and entry threshold.
const (
	DefaultSparseRatio = C.PBITMAP_SPARSE_RATIO
	DefaultEntryKeys   = C.PBITMAP_ENTRY_KEYS
)

var (
	// ErrOutOfMemory is returned when an allocation fails.
	ErrOutOfMemory = errors.New("pbitmap: out of memory")
	// ErrInvalidInput is returned for invalid thresholds or serialized bytes.
	ErrInvalidInput = errors.New("pbitmap: invalid input")
	// ErrFreed is returned by a method called after Free.
	ErrFreed = errors.New("pbitmap: bitmap is freed")
)

// BudgetError is returned when a call would hold more than the memory limit. Need is
// the memory the call needs in all; for an add, the keys before Next were added.
type BudgetError struct {
	Need uint64
	Next int
}

func (e *BudgetError) Error() string {
	return fmt.Sprintf("pbitmap: memory limit exceeded, %d bytes needed", e.Need)
}

// Key is an integer key type. Keys are compared as unsigned values of their width:
// int8(-1) is the key 255.
type Key interface {
	~uint8 | ~uint16 | ~uint32 | ~uint64 | ~int8 | ~int16 | ~int32 | ~int64 | ~uint | ~int
}

// Bitmap is a paged bitmap.
type Bitmap struct {
	ptr       unsafe.Pointer
	limit     uint64
	finalized bool
	loaded    bool // read-only: from Unmarshal
}

// Options sets the thresholds of a new bitmap; zero values take the defaults.
type Options struct {
	// SparseRatio makes a page a bitmap once it holds 1/SparseRatio of its 8192 keys
	// (default 16: 512 keys); below that the page is sparse.
	SparseRatio uint32
	// EntryKeys is the number of keys from which a page holds 16-bit offsets instead
	// of flat keys (2..255, at most 8192/SparseRatio, default 16).
	EntryKeys uint32
	// MemoryLimit bounds the memory the bitmap holds; 0 is no limit.
	MemoryLimit uint64
}

// New returns an empty bitmap with the default thresholds and no memory limit.
func New() *Bitmap {
	b, err := NewWithOptions(Options{})
	if err != nil {
		panic(err)
	}
	return b
}

// NewWithOptions returns an empty bitmap with the given options.
func NewWithOptions(o Options) (*Bitmap, error) {
	var ptr unsafe.Pointer
	if err := status(C.pbitmap_create(&ptr, C.uint32_t(o.SparseRatio), C.uint32_t(o.EntryKeys)), nil); err != nil {
		return nil, err
	}
	b := &Bitmap{ptr: ptr, limit: o.MemoryLimit}
	runtime.SetFinalizer(b, (*Bitmap).Free)
	return b, nil
}

func status(s C.int, b *Bitmap) error {
	switch s {
	case C.PBITMAP_OK:
		return nil
	case C.PBITMAP_OOM:
		return ErrOutOfMemory
	case C.PBITMAP_BUDGET:
		return &BudgetError{Need: uint64(C.pbitmap_need(b.ptr)), Next: int(C.pbitmap_next(b.ptr))}
	default:
		return ErrInvalidInput
	}
}

// Free releases the bitmap's memory. It is safe to call more than once.
func (b *Bitmap) Free() {
	defer runtime.KeepAlive(b)
	if b.ptr != nil {
		C.pbitmap_free(b.ptr)
		b.ptr = nil
		runtime.SetFinalizer(b, nil)
	}
}

// SetMemoryLimit bounds the memory the bitmap holds; 0 is no limit.
func (b *Bitmap) SetMemoryLimit(limit uint64) { b.limit = limit }

// Add adds keys. With a memory limit it may return a *BudgetError; the keys before its
// Next were added, and AddFrom with a larger limit continues.
func Add[T Key](b *Bitmap, keys []T) error {
	return AddFrom(b, keys, 0)
}

// AddFrom adds keys[start:].
func AddFrom[T Key](b *Bitmap, keys []T, start int) error {
	defer runtime.KeepAlive(b)
	if b.ptr == nil {
		return ErrFreed
	}
	if b.loaded {
		return ErrInvalidInput
	}
	if start >= len(keys) {
		return nil
	}
	var zero T
	size := C.size_t(unsafe.Sizeof(zero))
	b.finalized = false
	s := C.pbitmap_add_fixed_from(b.ptr, unsafe.Pointer(&keys[0]), C.size_t(len(keys))*size, size,
		C.size_t(len(keys)), nil, 0, C.size_t(start), C.uint64_t(b.limit))
	runtime.KeepAlive(keys)
	return status(s, b)
}

// Merge adds the keys of others to b and, once it succeeds, frees others (b itself,
// if passed, is kept). b's memory limit bounds b and each of others during the merge. Collectors filled in parallel are merged once, with the leftover
// flat keys sorted on threads. When it stops with an error others are kept: repeat Merge
// (after a *BudgetError, with a larger limit) or free them.
func (b *Bitmap) Merge(others ...*Bitmap) error {
	defer runtime.KeepAlive(others)
	if err := b.merge(others); err != nil {
		b.finalized = false
		return err
	}
	for _, o := range others {
		if o != b {
			o.Free()
		}
	}
	return nil
}

func (b *Bitmap) merge(others []*Bitmap) error {
	defer runtime.KeepAlive(b)
	if b.ptr == nil {
		return ErrFreed
	}
	if b.loaded {
		return ErrInvalidInput
	}
	srcs := make([]unsafe.Pointer, 0, len(others))
	for _, o := range append([]*Bitmap{b}, others...) {
		if o.ptr == nil {
			return ErrFreed
		}
		if err := status(C.pbitmap_finish(o.ptr, C.uint64_t(b.limit)), o); err != nil {
			return err
		}
		if o != b {
			srcs = append(srcs, o.ptr)
		}
	}
	if len(srcs) == 0 {
		return b.Finalize()
	}
	// srcs holds only C pointers, so cgo lets C read it in place.
	if err := status(C.pbitmap_merge_all(b.ptr, &srcs[0], C.size_t(len(srcs)), C.uint64_t(b.limit)), b); err != nil {
		return err
	}
	b.finalized = true
	return nil
}

// Finalize readies the bitmap for reads. Read methods finalize on first use; call
// Finalize first when several goroutines read the bitmap.
func (b *Bitmap) Finalize() error {
	defer runtime.KeepAlive(b)
	if b.ptr == nil {
		return ErrFreed
	}
	if b.finalized {
		return nil
	}
	if err := status(C.pbitmap_finalize(b.ptr, C.uint64_t(b.limit)), b); err != nil {
		return err
	}
	b.finalized = true
	return nil
}

func (b *Bitmap) ready() {
	if err := b.Finalize(); err != nil {
		panic(err)
	}
}

// Contains reports whether key is in the bitmap.
func (b *Bitmap) Contains(key uint64) bool {
	defer runtime.KeepAlive(b)
	b.ready()
	return bool(C.pbitmap_contains(b.ptr, C.uint64_t(key)))
}

// Test sets out[i] to 1 when keys[i] is in the bitmap and 0 when not, and returns out,
// which is grown to len(keys).
func Test[T Key](b *Bitmap, keys []T, out []uint8) []uint8 {
	defer runtime.KeepAlive(b)
	b.ready()
	if cap(out) < len(keys) {
		out = make([]uint8, len(keys))
	}
	out = out[:len(keys)]
	if len(keys) == 0 {
		return out
	}
	var zero T
	size := C.size_t(unsafe.Sizeof(zero))
	// C writes out[i] after reading keys[i] only; an out that overlaps a later key would
	// overwrite it first, so such keys are read from a copy.
	kb, ob := uintptr(unsafe.Pointer(&keys[0])), uintptr(unsafe.Pointer(&out[0]))
	if ob < kb+uintptr(len(keys))*uintptr(size) && kb < ob+uintptr(len(out)) {
		keys = slices.Clone(keys)
	}
	C.pbitmap_test_fixed(b.ptr, unsafe.Pointer(&keys[0]), C.size_t(len(keys))*size, size, C.size_t(len(keys)),
		nil, 0, unsafe.Pointer(&out[0]))
	runtime.KeepAlive(keys)
	return out
}

// Count returns the number of distinct keys.
func (b *Bitmap) Count() uint64 {
	defer runtime.KeepAlive(b)
	b.ready()
	return uint64(C.pbitmap_count(b.ptr))
}

// Range returns the smallest and largest key; ok is false when the bitmap is empty.
func (b *Bitmap) Range() (lo, hi uint64, ok bool) {
	defer runtime.KeepAlive(b)
	var l, h C.uint64_t
	ok = bool(C.pbitmap_range(b.ptr, &l, &h))
	return uint64(l), uint64(h), ok
}

// Keys returns the keys in ascending order.
func (b *Bitmap) Keys() []uint64 {
	defer runtime.KeepAlive(b)
	n := b.Count()
	out := make([]uint64, n)
	if n == 0 {
		return out
	}
	if got := C.pbitmap_keys(b.ptr, (*C.uint64_t)(unsafe.Pointer(&out[0])), C.size_t(n)); uint64(got) != n {
		panic(ErrOutOfMemory)
	}
	return out
}

// MemoryBytes returns the memory the bitmap holds.
func (b *Bitmap) MemoryBytes() uint64 {
	defer runtime.KeepAlive(b)
	return uint64(C.pbitmap_bytes(b.ptr))
}

// MarshalBinary returns the serialized bitmap.
func (b *Bitmap) MarshalBinary() ([]byte, error) {
	defer runtime.KeepAlive(b)
	if err := b.Finalize(); err != nil {
		return nil, err
	}
	n := C.pbitmap_serialized_size(b.ptr)
	buf := make([]byte, int(n))
	if !bool(C.pbitmap_serialize_into(b.ptr, (*C.uint8_t)(unsafe.Pointer(&buf[0])), n)) {
		return nil, ErrOutOfMemory
	}
	return buf, nil
}

// Unmarshal loads the bitmap serialized in data: one copy, read where it lies. The
// bitmap is read-only; Add and Merge return ErrInvalidInput.
func Unmarshal(data []byte) (*Bitmap, error) {
	if len(data) == 0 {
		return nil, ErrInvalidInput
	}
	var ptr unsafe.Pointer
	if err := status(C.pbitmap_load(unsafe.Pointer(&data[0]), C.size_t(len(data)), &ptr), nil); err != nil {
		return nil, err
	}
	b := &Bitmap{ptr: ptr, finalized: true, loaded: true}
	runtime.SetFinalizer(b, (*Bitmap).Free)
	return b, nil
}
