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

import array
import random
import unittest

from pbitmap import BudgetError, PagedBitmap


def shapes():
    r = random.Random(1)
    n = 100000
    return {
        "dense": [i * 2 for i in range(n)],
        "sparse": [i << 20 for i in range(n)],
        "random": [r.getrandbits(64) for _ in range(n)],
        "clustered": [(i // 100) << 16 | i % 100 for i in range(n)],
    }


class PagedBitmapTest(unittest.TestCase):
    def check(self, b, keys):
        want = sorted(set(keys))
        self.assertEqual(len(b), len(want))
        self.assertEqual(list(b.keys()), want)
        self.assertEqual(b.range(), (want[0], want[-1]))
        probe = [k for w in want[:2000] for k in (w, w + 1)]
        wanted = set(want)
        self.assertEqual(b.test(probe), [k in wanted for k in probe])
        for k in probe[:200]:
            self.assertEqual(k in b, k in wanted)

    def test_shapes(self):
        for name, keys in shapes().items():
            with self.subTest(name), PagedBitmap() as b:
                for i in range(0, len(keys), 8192):
                    b.add(keys[i:i + 8192])
                self.check(b, keys)

    def test_merge(self):
        for name, keys in shapes().items():
            with self.subTest(name):
                parts = [PagedBitmap() for _ in range(4)]
                for i in range(0, len(keys), 8192):
                    parts[(i // 8192) % 4].add(keys[i:i + 8192])
                parts[0].merge(*parts[1:])
                self.check(parts[0], keys)
                parts[0].close()

    def test_buffers(self):
        with PagedBitmap() as b:
            b.add(array.array("b", [-1, 3]))
            b.add(array.array("I", [1 << 20]))
            b.add(bytes([7]))
            self.check(b, [3, 7, 255, 1 << 20])
            self.assertEqual(b.test(array.array("b", [-1, 2])), [True, False])

    def test_numpy(self):
        try:
            import numpy as np
        except ImportError:
            self.skipTest("numpy not installed")
        keys = np.arange(0, 300000, 3, dtype=np.int64)
        with PagedBitmap() as b:
            b.add(keys)
            res = b.test(np.array([0, 1, 3], dtype=np.uint64))
            self.assertEqual(res.dtype, np.bool_)
            self.assertEqual(res.tolist(), [True, False, True])
            self.assertEqual(len(b), len(keys))
            self.assertTrue(np.array_equal(np.frombuffer(b.keys(), dtype=np.uint64), keys.astype(np.uint64)))

    def test_memory_limit(self):
        keys = shapes()["random"]
        with PagedBitmap(memory_limit=64 << 10) as b:
            start, stops = 0, 0
            while True:
                try:
                    b.add(keys, start)
                    break
                except BudgetError as e:
                    stops += 1
                    self.assertLessEqual(b.memory_bytes, b.memory_limit)
                    start = e.next
                    b.memory_limit = e.need * 2
            self.assertGreater(stops, 0)
            b.memory_limit = 0
            self.check(b, keys)

    def test_options_and_serialization(self):
        with self.assertRaises(ValueError):
            PagedBitmap(entry_keys=1)
        keys = shapes()["clustered"]
        with PagedBitmap(sparse_ratio=128, entry_keys=4) as b:
            b.add(keys)
            data = b.serialize()
        with PagedBitmap.load(data) as c:
            self.check(c, keys)
            self.assertEqual(c.serialize(), data)
            with self.assertRaises(ValueError):
                c.add([1])
        with self.assertRaises(ValueError):
            PagedBitmap.load(data[:-3])


    def test_byte_order_keeps_width(self):
        try:
            import numpy as np
        except ImportError:
            self.skipTest("numpy not installed")
        for dtype in ("<i2", ">i2"):
            values = np.array([-1, 3], dtype=dtype)
            with PagedBitmap() as b:
                b.add(values)
                self.assertEqual(list(b.keys()), [3, 65535])
                self.assertEqual(b.test(values).tolist(), [True, True])

    def test_negative_start(self):
        with PagedBitmap() as b:
            b.add([1, 2, 3], start=-1)
            self.assertEqual(list(b.keys()), [3])

    def test_merge_resumes_after_memory_limit(self):
        with PagedBitmap() as dst, PagedBitmap() as src:
            dst.add([1])
            src.add([2, 3, 4])
            dst.memory_limit = 1
            with self.assertRaises(BudgetError):
                dst.merge(src)
            dst.memory_limit = 0
            dst.merge(src)
            self.assertEqual(list(dst.keys()), [1, 2, 3, 4])


if __name__ == "__main__":
    unittest.main()
