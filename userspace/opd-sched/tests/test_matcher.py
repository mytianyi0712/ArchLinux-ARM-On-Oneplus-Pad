"""Tests for rule matching and priority selection."""

from __future__ import annotations

import unittest

from tests.helpers import ROOT  # noqa: F401  (sets sys.path)

from opd_sched.config import parse_config
from opd_sched.matcher import rule_matches, select_rule
from opd_sched.procfs import ProcInfo


def rules(text: str):
    return parse_config(text, "test.toml").rules


def info(**kwargs) -> ProcInfo:
    base = dict(
        pid=100,
        comm="foo",
        exe="/usr/bin/foo",
        cmdline="foo --bar",
        uid=1000,
        starttime=1234,
        threads=(100,),
    )
    base.update(kwargs)
    return ProcInfo(**base)  # type: ignore[arg-type]


class MatcherTests(unittest.TestCase):
    def test_name_match(self) -> None:
        rule = rules('[[rules]]\nname = "^fo+$"\n')[0]
        self.assertTrue(rule_matches(rule, info(comm="foo")))
        self.assertFalse(rule_matches(rule, info(comm="bar")))

    def test_exe_match_requires_readable_exe(self) -> None:
        rule = rules('[[rules]]\nexe = "^/usr/bin/foo$"\n')[0]
        self.assertTrue(rule_matches(rule, info()))
        self.assertFalse(rule_matches(rule, info(exe=None)))
        self.assertFalse(rule_matches(rule, info(exe="/opt/foo")))

    def test_cmdline_match(self) -> None:
        rule = rules('[[rules]]\ncmdline = "--bar"\n')[0]
        self.assertTrue(rule_matches(rule, info()))
        self.assertFalse(rule_matches(rule, info(cmdline="foo")))

    def test_uid_match(self) -> None:
        rule = rules('[[rules]]\nuid = [0, 1000]\n')[0]
        self.assertTrue(rule_matches(rule, info(uid=0)))
        self.assertTrue(rule_matches(rule, info(uid=1000)))
        self.assertFalse(rule_matches(rule, info(uid=1001)))
        self.assertFalse(rule_matches(rule, info(uid=None)))

    def test_all_matchers_must_match(self) -> None:
        rule = rules('[[rules]]\nname = "^foo$"\nuid = 1000\n')[0]
        self.assertTrue(rule_matches(rule, info()))
        self.assertFalse(rule_matches(rule, info(uid=0)))

    def test_disabled_rule_never_matches(self) -> None:
        rule = rules('[[rules]]\nenabled = false\nname = "^foo$"\n')[0]
        self.assertFalse(rule_matches(rule, info()))

    def test_priority_wins(self) -> None:
        parsed = rules(
            """
[[rules]]
id = "low"
name = "^foo$"
priority = 1
[[rules]]
id = "high"
name = "^foo$"
priority = 5
"""
        )
        self.assertEqual(select_rule(parsed, info()).key, "high")

    def test_equal_priority_earlier_rule_wins(self) -> None:
        parsed = rules(
            """
[[rules]]
id = "first"
name = "^foo$"
[[rules]]
id = "second"
name = "^foo$"
"""
        )
        self.assertEqual(select_rule(parsed, info()).key, "first")

    def test_no_match(self) -> None:
        parsed = rules('[[rules]]\nname = "^bar$"\n')
        self.assertIsNone(select_rule(parsed, info()))

    def test_profile_rules_take_part_after_global_rules(self) -> None:
        config = parse_config(
            """
[[rules]]
id = "global"
name = "^foo$"
priority = 1

[profiles.p]
[[profiles.p.rules]]
id = "profile"
name = "^foo$"
priority = 2
""",
            "test.toml",
        )
        selected = config.selected_rules(["p"])
        self.assertEqual(select_rule(selected, info()).key, "p:profile")


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
