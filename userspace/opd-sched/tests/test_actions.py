"""Tests for scheduling action helpers and restoration logic."""

from __future__ import annotations

import logging
import os
import unittest

from tests.helpers import ROOT  # noqa: F401  (sets sys.path)

from opd_sched.actions import (
    ProcessState,
    ioprio_value,
    restore_process,
)

LOGGER = logging.getLogger("test.actions")
LOGGER.addHandler(logging.NullHandler())


class IoprioValueTests(unittest.TestCase):
    def test_class_and_data_packing(self) -> None:
        self.assertEqual(ioprio_value(2, 4), (2 << 13) | 4)
        self.assertEqual(ioprio_value(1, 0), 1 << 13)
        self.assertEqual(ioprio_value(3, 0), 3 << 13)


class RestoreTests(unittest.TestCase):
    @unittest.skipUnless(os.geteuid() == 0, "lowering nice needs CAP_SYS_NICE")
    def test_nice_restored(self) -> None:
        original = os.getpriority(os.PRIO_PROCESS, 0)
        if original >= 19:
            self.skipTest("nice already at maximum")
        target = original + 1
        os.setpriority(os.PRIO_PROCESS, 0, target)
        try:
            state = ProcessState(nice_applied=target)
            state.nice_original[0] = original
            restore_process(0, state, LOGGER)
            self.assertEqual(os.getpriority(os.PRIO_PROCESS, 0), original)
        finally:
            os.setpriority(os.PRIO_PROCESS, 0, original)

    def test_nice_not_restored_when_changed_externally(self) -> None:
        original = os.getpriority(os.PRIO_PROCESS, 0)
        state = ProcessState(nice_applied=original + 1)
        state.nice_original[0] = original
        restore_process(0, state, LOGGER)
        self.assertEqual(os.getpriority(os.PRIO_PROCESS, 0), original)

    def test_nice_original_scalar_is_accepted(self) -> None:
        # Backwards compatibility with the historical scalar nice_original.
        state = ProcessState(nice_applied=5, nice_original=3)  # type: ignore[arg-type]
        self.assertEqual(state.nice_original[0], 3)

    def test_affinity_restored(self) -> None:
        original = os.sched_getaffinity(0)
        if len(original) < 2:
            self.skipTest("needs at least two CPUs")
        first = sorted(original)[0]
        os.sched_setaffinity(0, {first})
        try:
            state = ProcessState(
                affinity_applied=(first,),
                affinity_original={0: frozenset(original)},
            )
            restore_process(0, state, LOGGER)
            self.assertEqual(os.sched_getaffinity(0), original)
        finally:
            os.sched_setaffinity(0, original)

    def test_affinity_skipped_when_changed_externally(self) -> None:
        original = os.sched_getaffinity(0)
        if len(original) < 2:
            self.skipTest("needs at least two CPUs")
        state = ProcessState(
            affinity_applied=(sorted(original)[0],),
            affinity_original={0: frozenset(original)},
        )
        restore_process(0, state, LOGGER)
        self.assertEqual(os.sched_getaffinity(0), original)


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
