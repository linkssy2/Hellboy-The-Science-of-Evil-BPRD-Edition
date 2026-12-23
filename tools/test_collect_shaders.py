"""Synthetic shader collector checks. No game files or GPU required."""
import struct
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import collect_shaders as collector


def variant(options, key=123):
    data = struct.pack("<QIB182s", key, 3, 1, options)
    checksum = 14695981039346656037
    for b in data:
        checksum = (checksum ^ b) * 1099511628211 & collector.MASK
    return struct.pack("<Q", checksum) + data


def pipeline(samples=1):
    vs, driver = b"private-code", b"private-driver"
    state = [0] * 20
    state[5] = samples
    header = struct.pack("<4sI", b"XSP3", collector.PIPELINE.size)
    record = collector.PIPELINE.pack(collector.hash64(vs), 0, *state, len(vs), 0, len(driver), 0)
    return header + record + vs + driver


class CollectorTests(unittest.TestCase):
    def test_comparison_requires_unplayed_cache(self):
        cache = Path(self.enterContext(TemporaryDirectory())).resolve() / "cache"
        cache.mkdir()
        (cache / collector.RECEIPT).write_text('{"pipelines":true,"files":{"shaders.bin":[3,"test"]}}')
        with patch.object(collector, "verify_shaders", return_value=True):
            (cache / "shaders.bin").write_bytes(b"abc")
            collector.verify_unplayed(cache)
            (cache / "shaders.bin").write_bytes(b"abc + missed shader")
            with self.assertRaises(ValueError):
                collector.verify_unplayed(cache)
            with self.assertRaises(ValueError):
                collector.verify_unplayed(cache.parent / "copy")

    def test_variant_checksum_and_unsupported_options(self):
        opt = bytearray(182)
        opt[:16] = range(16)
        opt[16], opt[17], opt[179] = 6, 1, 1
        programs, unknown = {(123, 1, 3): 5}, set()
        data = variant(opt)
        read = collector.variants(data + data, programs, unknown)
        self.assertEqual(list(read.values()), [(123, 1, (5, 6, 1))])
        self.assertFalse(unknown)
        with self.assertRaises(ValueError):
            collector.variants(bytes([data[0] ^ 1]) + data[1:], programs, unknown)
        opt[18] = 7
        self.assertEqual(list(collector.variants(variant(opt), programs, unknown).values()), [None])
        self.assertIn("000000000000007b/1/3 options", unknown)

    def test_record_validation(self):
        data = b"local"
        record = struct.pack("<4sIQQII", b"DXIL", 2, 0, 0, len(data), collector.hash64(data) & 0xffffffff)
        self.assertEqual(collector.shader_keys(record + data), {(0, 0, collector.hash64(data))})
        with self.assertRaises(ValueError):
            collector.shader_keys(record + b"wrong")
        for samples in (1, 2, 4, 8):
            records = list(collector.pipelines(pipeline(samples)))
            self.assertEqual(records[0][1][2][5], samples)
        for data in (pipeline(3), pipeline()[:-1], pipeline().replace(b"code", b"oops")):
            with self.assertRaises(ValueError):
                list(collector.pipelines(data))

    def test_deduplication_preserves_existing_ids(self):
        header = "kVariants[] = {\n};\nkStates[] = {\n};\nkDraws[] = {\n};\n"
        jobs = {(0, -1, 0): (0, collector.hash64(b"private-code"))}
        draws = [next(collector.pipelines(pipeline(n)))[1] for n in (1, 2, 2)]
        first = collector.merge(header, [0, 1], jobs, draws)
        self.assertEqual(collector.rows(first, "kDraws"), [(0, -1, 0), (0, -1, 1)])
        jobs[(1, -1, 0)] = jobs.pop((0, -1, 0))
        jobs[(0, -1, 0)] = jobs[1, -1, 0]
        self.assertEqual(collector.merge(first, [0, 1], jobs, reversed(draws)), first)
        self.assertNotIn("private", first)


if __name__ == "__main__":
    unittest.main()
