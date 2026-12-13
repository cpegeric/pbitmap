# Copyright 2026 Matrix Origin
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Python binding of the paged bitmap C library.

A PagedBitmap is an exact set of unsigned integer keys in pages of 8192 keys, each page
held as flat 8-byte keys, 16-bit offsets or a 1 KB bitmap depending on how many keys it
has. Keys are given as Python integers or as any contiguous buffer of 1, 2, 4 or 8-byte
integers (numpy arrays, array.array, memoryview); they are compared as unsigned values of
their width.
"""

import array
import ctypes
import glob
import os
import sys

__all__ = ["PagedBitmap", "BudgetError", "PAGE_BITS", "DEFAULT_SPARSE_RATIO", "DEFAULT_ENTRY_KEYS"]

PAGE_BITS = 13
DEFAULT_SPARSE_RATIO = 16
DEFAULT_ENTRY_KEYS = 16
_OK, _OOM, _INVALID, _BUDGET = 0, 2, 3, 5
_U64 = 0xFFFFFFFFFFFFFFFF


def _load():
    here = os.path.dirname(os.path.abspath(__file__))
    candidates = [os.environ.get("PBITMAP_LIBRARY", "")]
    candidates += glob.glob(os.path.join(here, "_libpbitmap*"))
    root = os.path.dirname(os.path.dirname(here))
    candidates += glob.glob(os.path.join(root, "build", "libpbitmap.*"))
    for path in candidates:
        if path and os.path.isfile(path) and not path.endswith(".a"):
            return ctypes.CDLL(path)
    raise ImportError("pbitmap: shared library not found; pip install the package, run "
                      "'make shared' in the repository, or set PBITMAP_LIBRARY")


_lib = _load()
_vp, _sz, _u64, _u32 = ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint64, ctypes.c_uint32
for _name, _res, _args in [
    ("pbitmap_create", ctypes.c_int, [ctypes.POINTER(_vp), _u32, _u32]),
    ("pbitmap_free", None, [_vp]),
    ("pbitmap_add_fixed_from", ctypes.c_int, [_vp, _vp, _sz, _sz, _sz, _vp, _sz, _sz, _u64]),
    ("pbitmap_next", _sz, [_vp]),
    ("pbitmap_need", _u64, [_vp]),
    ("pbitmap_finish", ctypes.c_int, [_vp, _u64]),
    ("pbitmap_merge_all", ctypes.c_int, [_vp, ctypes.POINTER(_vp), _sz, _u64]),
    ("pbitmap_finalize", ctypes.c_int, [_vp, _u64]),
    ("pbitmap_bytes", _u64, [_vp]),
    ("pbitmap_range", ctypes.c_bool, [_vp, ctypes.POINTER(_u64), ctypes.POINTER(_u64)]),
    ("pbitmap_count", _u64, [_vp]),
    ("pbitmap_keys", _sz, [_vp, _vp, _sz]),
    ("pbitmap_contains", ctypes.c_bool, [_vp, _u64]),
    ("pbitmap_test_fixed", ctypes.c_int, [_vp, _vp, _sz, _sz, _sz, _vp, _sz, _vp]),
    ("pbitmap_serialized_size", _sz, [_vp]),
    ("pbitmap_serialize_into", ctypes.c_bool, [_vp, _vp, _sz]),
    ("pbitmap_load", ctypes.c_int, [_vp, _sz, ctypes.POINTER(_vp)]),
]:
    _fn = getattr(_lib, _name)
    _fn.restype, _fn.argtypes = _res, _args


class BudgetError(MemoryError):
    """A call would hold more than the memory limit.

    need is the memory the call needs in all; for an add, the keys before next were
    added.
    """

    def __init__(self, need, next_row):
        super().__init__(f"pbitmap: memory limit exceeded, {need} bytes needed")
        self.need = need
        self.next = next_row


def _check(status, ptr=None):
    if status == _OK:
        return
    if status == _OOM:
        raise MemoryError("pbitmap: out of memory")
    if status == _BUDGET:
        raise BudgetError(_lib.pbitmap_need(ptr), _lib.pbitmap_next(ptr))
    raise ValueError("pbitmap: invalid input")


_UNSIGNED = {1: "B", 2: "H", 4: "I" if array.array("I").itemsize == 4 else "L", 8: "Q"}


def _keys_buffer(keys):
    """Returns (pointer, count, itemsize, owner) for keys."""
    try:
        mv = memoryview(keys)
    except TypeError:
        mv = None
    fmt = mv.format if mv is not None else ""
    order, code = (fmt[0], fmt[1:]) if fmt[:1] in ("@", "=", "<", ">", "!") else ("@", fmt)
    if mv is not None and mv.ndim == 1 and code and code in "bBhHiIlLqQnN" and mv.itemsize in (1, 2, 4, 8):
        if order != "@":
            # explicit byte order: copied into native order, keeping the width
            native = "<" if sys.byteorder == "little" else ">"
            data = native if order == "=" else (">" if order in (">", "!") else "<")
            owner = array.array(_UNSIGNED[mv.itemsize], mv.tobytes())
            if data != native:
                owner.byteswap()
            if len(owner) == 0:
                return None, 0, mv.itemsize, owner
            return owner.buffer_info()[0], len(owner), mv.itemsize, owner
        if not mv.c_contiguous:
            mv = memoryview(mv.tobytes()).cast(mv.format)
        if mv.readonly:
            owner = bytearray(mv)
        else:
            owner = mv
        n = len(mv)
        if n == 0:
            return None, 0, mv.itemsize, owner
        ptr = ctypes.addressof(ctypes.c_char.from_buffer(owner))
        return ptr, n, mv.itemsize, owner
    owner = array.array("Q", (int(k) & _U64 for k in keys))
    if len(owner) == 0:
        return None, 0, 8, owner
    return owner.buffer_info()[0], len(owner), 8, owner


class PagedBitmap:
    """An exact set of unsigned integer keys.

    sparse_ratio: a page is a bitmap once it holds 1/sparse_ratio of its 8192 keys
    (default 16: 512 keys); below that it is sparse.
    entry_keys: keys from which a page holds 16-bit offsets instead of flat keys
    (2..255, at most 8192/sparse_ratio, default 16). memory_limit: bytes the bitmap may hold, 0 for no limit.

    Not safe for concurrent writes. Once finalize() has returned, reads may run from
    several threads.
    """

    def __init__(self, sparse_ratio=0, entry_keys=0, memory_limit=0, _ptr=None):
        self._ptr = None
        if _ptr is None:
            ptr = _vp()
            _check(_lib.pbitmap_create(ctypes.byref(ptr), sparse_ratio, entry_keys))
            _ptr = ptr.value
        self._ptr = _ptr
        self.memory_limit = memory_limit
        self._finalized = False

    def __del__(self):
        self.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        """Releases the bitmap's memory."""
        if getattr(self, "_ptr", None):
            _lib.pbitmap_free(self._ptr)
            self._ptr = None

    def _live(self):
        if not self._ptr:
            raise ValueError("pbitmap: bitmap is closed")
        return self._ptr

    def add(self, keys, start=0):
        """Adds keys[start:]. With a memory limit it may raise BudgetError."""
        ptr = self._live()
        data, n, size, owner = _keys_buffer(keys)
        self._finalized = False
        if start < 0:
            start = max(0, n + start)
        if start >= n:
            return
        status = _lib.pbitmap_add_fixed_from(ptr, data, n * size, size, n, None, 0, start, self.memory_limit)
        del owner
        _check(status, ptr)

    def merge(self, *others):
        """Adds the keys of others and finalizes; others are closed once it succeeds.

        When it raises, others stay open: call merge again (after BudgetError, with a
        larger memory_limit) or close them.
        """
        ptr = self._live()
        self._finalized = False
        for o in (self,) + others:
            _check(_lib.pbitmap_finish(o._live(), self.memory_limit), o._ptr)
        srcs = (_vp * max(len(others), 1))(*[o._ptr for o in others])
        _check(_lib.pbitmap_merge_all(ptr, srcs, len(others), self.memory_limit), ptr)
        self._finalized = True
        for o in others:
            o.close()

    def finalize(self):
        """Readies the bitmap for reads; reads finalize on first use."""
        ptr = self._live()
        if not self._finalized:
            _check(_lib.pbitmap_finalize(ptr, self.memory_limit), ptr)
            self._finalized = True

    def __contains__(self, key):
        self.finalize()
        return bool(_lib.pbitmap_contains(self._ptr, int(key) & _U64))

    def test(self, keys):
        """Returns one bool per key: True when the key is in the bitmap.

        A numpy array input gives a numpy bool array, else a list.
        """
        self.finalize()
        data, n, size, owner = _keys_buffer(keys)
        out = bytearray(n)
        if n:
            res = ctypes.addressof(ctypes.c_char.from_buffer(out))
            _lib.pbitmap_test_fixed(self._ptr, data, n * size, size, n, None, 0, res)
        del owner
        if type(keys).__module__ == "numpy":
            import numpy
            return numpy.frombuffer(out, dtype=numpy.bool_)
        return [b == 1 for b in out]

    def __len__(self):
        self.finalize()
        return _lib.pbitmap_count(self._ptr)

    def range(self):
        """Returns (smallest, largest) key, or None when empty."""
        lo, hi = _u64(), _u64()
        if not _lib.pbitmap_range(self._live(), ctypes.byref(lo), ctypes.byref(hi)):
            return None
        return lo.value, hi.value

    def keys(self):
        """Returns the keys in ascending order as an array.array('Q')."""
        n = len(self)
        out = array.array("Q", bytes(8 * n))
        if n and _lib.pbitmap_keys(self._ptr, out.buffer_info()[0], n) != n:
            raise MemoryError("pbitmap: out of memory")
        return out

    def __iter__(self):
        return iter(self.keys())

    @property
    def memory_bytes(self):
        """Memory the bitmap holds."""
        return _lib.pbitmap_bytes(self._live())

    def serialize(self):
        """Returns the serialized bitmap."""
        self.finalize()
        n = _lib.pbitmap_serialized_size(self._ptr)
        buf = bytearray(n)
        if not _lib.pbitmap_serialize_into(self._ptr, ctypes.addressof(ctypes.c_char.from_buffer(buf)), n):
            raise MemoryError("pbitmap: out of memory")
        return bytes(buf)

    @classmethod
    def load(cls, data):
        """Returns the bitmap serialized in data, read where it lies after one copy;
        it is read-only (add and merge raise ValueError)."""
        data = bytes(data)
        if not data:
            raise ValueError("pbitmap: invalid input")
        ptr = _vp()
        _check(_lib.pbitmap_load(data, len(data), ctypes.byref(ptr)))
        b = cls(_ptr=ptr.value)
        b._finalized = True
        return b
