#!/usr/bin/env python3
"""Byte carries, row index 255, validated input and full ordered pair counts."""
from pathlib import Path
import os
import random
import subprocess
import sys
import tempfile
import unittest
from levenshtein_support import encode_input, expected_output, generate_source, oracle
ROOT = Path(__file__).resolve().parent.parent
BIN = Path(sys.argv.pop(1) if len(sys.argv) > 1 else ROOT / ("bfpp.exe" if os.name == "nt" else "bfpp")).resolve()

class Levenshtein(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="bfpp-lev-test-")
        cls.bytecode = Path(cls.tmp.name) / "program.bfc"
        subprocess.run([str(BIN), "build", str(ROOT / "examples/levenshtein.bfpp"), "-o", str(cls.bytecode)], check=True, capture_output=True)
    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()
    def check_words(self, words):
        expected = oracle(words)
        for mode in ("--jit", "--no-jit"):
            r = subprocess.run([str(BIN), "exec", str(self.bytecode), mode], input=encode_input(words, True), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
            self.assertEqual(r.returncode, 0, r.stderr)
            lines = r.stdout.splitlines()
            actual = [int(h) * 256 + int(l) for h, l in (line.split() for line in lines[:-2])]
            self.assertEqual(actual, expected)
            self.assertEqual(b"\n".join(lines[-2:]) + b"\n", expected_output(expected))
    def test_generated_source(self):
        self.assertEqual((ROOT / "examples/levenshtein.bfpp").read_text(encoding="utf-8"), generate_source())
    def test_empty_single_and_duplicates(self):
        for words in ([], [""], ["", ""], ["kitten", "sitting", "", "kitten"]):
            self.check_words(words)
    def test_randomized_ascii(self):
        rng = random.Random(20261213)
        for _ in range(8):
            words = ["".join(chr(rng.randrange(1, 128)) for _ in range(rng.randrange(24))) for _ in range(6)]
            self.check_words(words)
    def test_byte_carry_and_maximum_column(self):
        for words in (["a" * 255, "b" * 258], ["a" * 255, "a" * 258], ["", "x" * 258], ["a" * 254, "b" * 255]):
            self.check_words(words)
    def test_comparison_counter_above_255(self):
        self.check_words(["a"] * 63)
    def test_reject_unrepresentable_protocol(self):
        for words in (["a"] * 64, ["a" * 259], ["a" * 256, "b" * 256], ["nul\0byte"], [chr(256)]):
            with self.assertRaises(ValueError): encode_input(words)

if __name__ == "__main__":
    unittest.main(verbosity=2)
