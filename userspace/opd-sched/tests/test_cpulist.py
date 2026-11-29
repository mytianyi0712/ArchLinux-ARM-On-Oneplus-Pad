"""Tests for CPU list / cluster alias parsing."""

from __future__ import annotations

import unittest

from tests.helpers import ROOT  # noqa: F401  (sets sys.path)

from opd_sched.cpulist import (
    CpuListError,
    default_clusters,
    expand_clusters,
    format_cpu_list,
    parse_cpu_list,
)


class CpuListTests(unittest.TestCase):
    def test_single_and_range(self) -> None:
        self.assertEqual(parse_cpu_list("3"), (3,))
        self.assertEqual(parse_cpu_list("0-3"), (0, 1, 2, 3))
        self.assertEqual(parse_cpu_list("0-3,5"), (0, 1, 2, 3, 5))
        self.assertEqual(parse_cpu_list(" 1 , 3-4 "), (1, 3, 4))

    def test_aliases(self) -> None:
        self.assertEqual(parse_cpu_list("little"), (0, 1, 2, 3))
        self.assertEqual(parse_cpu_list("big"), (7,))
        self.assertEqual(parse_cpu_list("all"), tuple(range(8)))
        self.assertEqual(parse_cpu_list("little,7"), (0, 1, 2, 3, 7))

    def test_nested_aliases(self) -> None:
        clusters = {"a": "0-1", "b": "a,3"}
        self.assertEqual(parse_cpu_list("b", clusters), (0, 1, 3))

    def test_alias_cycle_rejected(self) -> None:
        clusters = {"a": "b", "b": "a"}
        with self.assertRaises(CpuListError):
            parse_cpu_list("a", clusters)

    def test_unknown_alias(self) -> None:
        with self.assertRaises(CpuListError):
            parse_cpu_list("huge")

    def test_reversed_range_rejected(self) -> None:
        with self.assertRaises(CpuListError):
            parse_cpu_list("5-2")

    def test_garbage_rejected(self) -> None:
        with self.assertRaises(CpuListError):
            parse_cpu_list("0-3,x")
        with self.assertRaises(CpuListError):
            parse_cpu_list("")

    def test_max_cpu_bound(self) -> None:
        with self.assertRaises(CpuListError):
            parse_cpu_list("0-9", max_cpu=7)

    def test_format_compresses(self) -> None:
        self.assertEqual(format_cpu_list([3, 0, 1, 2, 5]), "0-3,5")
        self.assertEqual(format_cpu_list([0]), "0")
        self.assertEqual(format_cpu_list([]), "")

    def test_expand_clusters(self) -> None:
        expanded = expand_clusters(default_clusters())
        self.assertEqual(expanded["big"], (7,))
        self.assertEqual(expanded["medium"], (4, 5, 6))


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
