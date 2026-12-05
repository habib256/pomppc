# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
"""Contrôles du comparateur PPM des sorties Core Image."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from cicmp import compare_rgb, read_ppm


SCRIPT = Path(__file__).with_name("cicmp.py")


class ComparePPMTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)

    def write(self, name, data):
        path = self.directory / name
        path.write_bytes(data)
        return path

    def test_raster_starting_with_whitespace_and_hash(self):
        image = self.write("valid.ppm", b"P6\n# Tiger\n1 1\n255\n\n#\r")
        dimensions, raster = read_ppm(image)
        self.assertEqual(dimensions, (1, 1))
        self.assertEqual(raster, b"\n#\r")

    def test_invalid_images(self):
        for data in (
            b"P3\n1 1\n255\nabc",
            b"P6\n1 1\n256\nabc",
            b"P6\n0 1\n255\n",
            b"P6\n2 1\n255\nabc",
            b"P6\n1 1\n255\nabcd",
        ):
            with self.subTest(data=data):
                image = self.write("invalid.ppm", data)
                with self.assertRaises(ValueError):
                    read_ppm(image)

    def test_channel_stats(self):
        stats = compare_rgb(bytes([2, 1, 0, 0, 0, 0]), bytes([0, 5, 0, 0, 0, 0]))
        self.assertEqual(stats, (4, 1.0, 1))

    def test_cli_threshold_and_bad_input(self):
        cpu = self.write("cpu.ppm", b"P6\n2 1\n255\nabcdef")
        gpu = self.write("gpu.ppm", b"P6\n2 1\n255\nabcdgf")
        swapped_dimensions = self.write("dimensions.ppm", b"P6\n1 2\n255\nabcdef")
        cases = (
            ([cpu, cpu], 0),
            ([cpu, gpu], 1),
            ([cpu, gpu, "--max-diff", "2"], 0),
            ([cpu, swapped_dimensions], 2),
            ([cpu, self.directory / "missing.ppm"], 2),
        )
        for args, expected in cases:
            with self.subTest(args=args):
                result = subprocess.run(
                    [sys.executable, SCRIPT, *args], capture_output=True, text=True
                )
                self.assertEqual(result.returncode, expected, result.stderr)


if __name__ == "__main__":
    unittest.main()
