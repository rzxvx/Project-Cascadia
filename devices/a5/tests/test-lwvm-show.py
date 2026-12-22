#!/usr/bin/env python3
"""Verify offline inspection and the installer size check with synthetic headers."""
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

VOLUME_TOOLS = Path(__file__).resolve().parents[1] / "tools/nand-volume"
sys.path.insert(0, str(VOLUME_TOOLS))
import lwvm


def header(media_size, chunk_size):
    raw = bytearray(lwvm.BLOCK)
    raw[:16] = lwvm.MAGIC
    raw[16:32] = bytes(range(16))
    struct.pack_into("<QII", raw, 0x20, media_size, 1, 0)
    part = lwvm.Part(bytes(128))
    part.type = lwvm.HFS_TYPE
    part.uuid = bytes(range(16, 32))
    part.name = "System"
    part.start = lwvm.LOW
    part.end = part.start + chunk_size + lwvm.BLOCK
    raw[lwvm.ENTRIES:lwvm.ENTRIES + 128] = part.pack()
    chunks = media_size // chunk_size
    entries = [lwvm.M_HEADER, 0, 1]
    entries.extend([lwvm.M_FREE] * (chunks - len(entries)))
    entries.extend([lwvm.M_PAST] * (1024 - chunks))
    struct.pack_into("<1024H", raw, lwvm.MAP, *entries)
    struct.pack_into("<I", raw, 0x2c, zlib.crc32(raw))
    return raw


class LwvmShowTest(unittest.TestCase):
    def run_lwvm(self, *args):
        return subprocess.run(
            [sys.executable, "-BI", str(VOLUME_TOOLS / "lwvm.py"), *args],
            capture_output=True, text=True, timeout=5,
        )

    def test_show_uses_media_geometry(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "header.bin"
            for gb, chunk_mib, backup_lba in [(32, 32, 8191), (64, 64, 16383)]:
                with self.subTest(gb=gb):
                    size = gb * 10**9
                    chunk_size = chunk_mib << 20
                    path.write_bytes(header(size, chunk_size))
                    result = self.run_lwvm("show", path)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(f"chunk size {chunk_size} bytes, backup LBA {backup_lba}", result.stdout)
                    self.assertRegex(result.stdout, r"System\s+\d+ \.\.\s+\d+\s+2 chunks")

    def test_validation_and_planning_default_to_16gb(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "header.bin"
            plan = Path(tmp) / "plan.bin"
            for gb in (32, 64):
                path.write_bytes(header(gb * 10**9, gb << 20))
                for args in (("validate", path), ("create", path, plan, "--size", "1G"),
                             ("remove", path, plan)):
                    with self.subTest(gb=gb, command=args[0]):
                        result = self.run_lwvm(*args)
                        self.assertEqual(result.returncode, 1)
                        self.assertIn("expected 16000000000", result.stderr)
                        self.assertFalse(plan.exists())

    def test_backup_lba_requires_a_supported_size_and_valid_crc(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "header.bin"
            for gb, lba in [(16, 4095), (32, 8191), (64, 16383)]:
                with self.subTest(gb=gb):
                    raw = header(gb * 10**9, gb << 20)
                    path.write_bytes(raw)
                    result = self.run_lwvm("backup-lba", path)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout.strip(), str(lba))
                    raw[-1] ^= 1
                    path.write_bytes(raw)
                    result = self.run_lwvm("backup-lba", path)
                    self.assertEqual(result.returncode, 1)
                    self.assertIn("CRC mismatch", result.stderr)

    def test_other_media_remain_inspection_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "header.bin"
            path.write_bytes(header(24 * 10**9, 32 << 20))
            result = self.run_lwvm("show", path)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("media size 24000000000", result.stdout)
            for args in (("backup-lba", path), ("validate", path, "--ios-build", "13G36")):
                result = self.run_lwvm(*args)
                self.assertEqual(result.returncode, 1)
                self.assertIn("unsupported media size", result.stderr)


if __name__ == "__main__":
    unittest.main()
