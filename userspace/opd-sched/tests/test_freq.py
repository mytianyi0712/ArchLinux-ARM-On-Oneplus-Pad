"""Frequency aggregation / restore tests against a fake cpufreq sysfs tree."""

from __future__ import annotations

import logging
import tempfile
import unittest
from pathlib import Path

from tests.helpers import ROOT, make_policy  # noqa: F401  (sets sys.path)

from opd_sched.freq import Constraint, FreqManager

LOGGER = logging.getLogger("test.freq")
LOGGER.addHandler(logging.NullHandler())

TABLE = [400000, 500000, 1000000, 1200000, 1800000, 2000000, 2200000]


def read(policy: Path, name: str) -> str:
    return (policy / name).read_text(encoding="ascii").strip()


class FreqTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.policy = make_policy(
            self.root, 0, "0-3", 400000, 2200000, available=TABLE
        )

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def manager(self) -> FreqManager:
        return FreqManager(self.root, LOGGER)

    def test_strictest_intersection_per_policy(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [
                Constraint("r1", 0, (0, 1, 2, 3), min=1000000, max=2200000, priority=1),
                Constraint("r2", 1, (0, 1, 2, 3), min=1200000, max=1800000, priority=2),
            ]
        )
        self.assertEqual(read(self.policy, "scaling_min_freq"), "1200000")
        self.assertEqual(read(self.policy, "scaling_max_freq"), "1800000")
        state = manager.state[str(self.policy)]
        self.assertEqual((state.orig_min, state.orig_max), (400000, 2200000))
        self.assertEqual(state.sources, {"r1", "r2"})

    def test_restore_original_after_rules_disappear(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), min=1200000, max=1800000)]
        )
        manager.reconcile([])
        self.assertEqual(read(self.policy, "scaling_min_freq"), "400000")
        self.assertEqual(read(self.policy, "scaling_max_freq"), "2200000")
        state = manager.state[str(self.policy)]
        self.assertIsNone(state.orig_min)
        self.assertIsNone(state.applied_min)

    def test_conflicting_bounds_are_pinned_to_strictest_min(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [
                Constraint("high", 0, (0, 1, 2, 3), min=2000000),
                Constraint("low", 1, (0, 1, 2, 3), max=1000000),
            ]
        )
        self.assertEqual(read(self.policy, "scaling_min_freq"), "2000000")
        self.assertEqual(read(self.policy, "scaling_max_freq"), "2000000")

    def test_max_only_keeps_original_min(self) -> None:
        manager = self.manager()
        manager.reconcile([Constraint("r1", 0, (0, 1, 2, 3), max=1800000)])
        self.assertEqual(read(self.policy, "scaling_min_freq"), "400000")
        self.assertEqual(read(self.policy, "scaling_max_freq"), "1800000")
        manager.reconcile([])
        self.assertEqual(read(self.policy, "scaling_max_freq"), "2200000")

    def test_snaps_to_available_frequencies(self) -> None:
        policy = make_policy(
            self.root, 1, "4-7", 400000, 2200000,
            available=[400000, 1000000, 2200000],
        )
        manager = FreqManager(self.root, LOGGER)
        manager.reconcile(
            [Constraint("r1", 0, (4, 5, 6, 7), min=900000, max=2000000)]
        )
        # 900k rounds up to 1.0 GHz, 2.0 GHz rounds down to 1.0 GHz.
        self.assertEqual(read(policy, "scaling_min_freq"), "1000000")
        self.assertEqual(read(policy, "scaling_max_freq"), "1000000")

    def test_no_available_table_does_not_round(self) -> None:
        policy = make_policy(self.root, 1, "4-7", 400000, 2200000)
        manager = FreqManager(self.root, LOGGER)
        manager.reconcile(
            [Constraint("r1", 0, (4, 5, 6, 7), min=900000, max=2100000)]
        )
        self.assertEqual(read(policy, "scaling_min_freq"), "900000")
        self.assertEqual(read(policy, "scaling_max_freq"), "2100000")

    def test_governor_applied_and_restored(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), governor="performance")]
        )
        self.assertEqual(read(self.policy, "scaling_governor"), "performance")
        manager.reconcile([])
        self.assertEqual(read(self.policy, "scaling_governor"), "schedutil")

    def test_degraded_governor_is_still_restored(self) -> None:
        # A transient write failure marks a policy degraded; that mark used to
        # short-circuit _restore_governor, so the rule's governor stuck until
        # reboot (audit §16.1: degradation may rate-limit, never block restore).
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), governor="performance")]
        )
        self.assertEqual(read(self.policy, "scaling_governor"), "performance")
        manager.degraded.add(str(self.policy))
        manager.reconcile([])
        self.assertEqual(read(self.policy, "scaling_governor"), "schedutil")

    def test_restore_all_works_while_degraded(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), governor="performance")]
        )
        manager.degraded.add(str(self.policy))
        # A real failure also sets a cooldown; the final restore must ignore it.
        manager._cooldown[str(self.policy)] = float("inf")
        manager.restore_all()
        self.assertEqual(read(self.policy, "scaling_governor"), "schedutil")

    def test_governor_from_highest_priority_rule(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [
                Constraint("low", 0, (0, 1, 2, 3), governor="ondemand", priority=1),
                Constraint("high", 1, (0, 1, 2, 3), governor="performance", priority=9),
            ]
        )
        self.assertEqual(read(self.policy, "scaling_governor"), "performance")

    def test_unknown_governor_is_skipped(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), governor="does-not-exist")]
        )
        self.assertEqual(read(self.policy, "scaling_governor"), "schedutil")
        self.assertFalse(manager.state[str(self.policy)].has_governor_state())

    def test_external_change_not_clobbered(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), min=1200000, max=1800000)]
        )
        # Somebody else raises max behind our back.
        (self.policy / "scaling_max_freq").write_text("2100000", encoding="ascii")
        manager.reconcile([])
        self.assertEqual(read(self.policy, "scaling_min_freq"), "400000")
        self.assertEqual(read(self.policy, "scaling_max_freq"), "2100000")

    def test_multiple_policies_are_independent(self) -> None:
        big = make_policy(
            self.root, 7, "7", 400000, 3350000,
            available=[400000, 1000000, 3350000],
        )
        manager = FreqManager(self.root, LOGGER)
        manager.reconcile([Constraint("r1", 0, (0, 1, 2, 3), min=1200000)])
        self.assertEqual(read(self.policy, "scaling_min_freq"), "1200000")
        self.assertEqual(read(big, "scaling_min_freq"), "400000")
        self.assertEqual(read(big, "scaling_max_freq"), "3350000")

    def test_restore_all(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), min=1200000, max=1800000)]
        )
        manager.restore_all()
        self.assertEqual(read(self.policy, "scaling_min_freq"), "400000")
        self.assertEqual(read(self.policy, "scaling_max_freq"), "2200000")
        self.assertFalse(manager.state[str(self.policy)].has_freq_state())

    def test_snapshot_reports_values(self) -> None:
        manager = self.manager()
        manager.reconcile(
            [Constraint("r1", 0, (0, 1, 2, 3), min=1200000, max=1800000)]
        )
        snapshot = manager.snapshot()
        self.assertEqual(len(snapshot), 1)
        entry = snapshot[0]
        self.assertEqual(entry["cpus"], "0-3")
        self.assertEqual(entry["min"], 1200000)
        self.assertEqual(entry["max"], 1800000)
        self.assertEqual(entry["original"], {"min": 400000, "max": 2200000, "governor": None})
        self.assertEqual(entry["sources"], ["r1"])


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
