"""Tests for TOML configuration parsing, validation and inheritance."""

from __future__ import annotations

import unittest

from tests.helpers import EXAMPLE_CONFIG, ROOT  # noqa: F401  (sets sys.path)

from opd_sched.config import ConfigError, load_config, parse_config, parse_ioprio


def parse(text: str):
    return parse_config(text, "test.toml")


class ConfigParsingTests(unittest.TestCase):
    def test_minimal_defaults(self) -> None:
        config = parse('[[rules]]\nname = "^foo$"\ncpus = "little"\n')
        self.assertTrue(config.whitelist_only)
        self.assertTrue(config.use_cgroup)
        self.assertEqual(config.poll_interval, 1.0)
        self.assertEqual(len(config.rules), 1)
        rule = config.rules[0]
        self.assertEqual(rule.cpus, (0, 1, 2, 3))
        self.assertEqual(rule.cpus_spec, "little")
        self.assertEqual(rule.priority, 0)
        self.assertTrue(rule.enabled)

    def test_global_settings(self) -> None:
        config = parse(
            """
[global]
whitelist_only = false
poll_interval = 0.5
reconcile_interval = 9
use_cgroup = false
cgroup_root = "/tmp/cg"
state_dir = "/tmp/state"
active_profiles = ["p"]
log_level = "debug"

[clusters]
little = "0-1"
all = "0-3"

[profiles.p]
[[profiles.p.rules]]
name = "^bar$"
cpus = "all"
"""
        )
        self.assertFalse(config.whitelist_only)
        self.assertFalse(config.use_cgroup)
        self.assertEqual(config.poll_interval, 0.5)
        self.assertEqual(config.reconcile_interval, 9.0)
        self.assertEqual(config.cgroup_root, "/tmp/cg")
        self.assertEqual(config.active_profiles, ["p"])
        self.assertEqual(config.log_level, "debug")
        self.assertEqual(config.clusters["little"], "0-1")
        selected = config.selected_rules()
        self.assertEqual([rule.key for rule in selected], ["p:bar"])

    def test_extra_profile_rules_are_appended(self) -> None:
        config = parse(
            """
[[rules]]
name = "^global$"

[profiles.extra]
[[profiles.extra.rules]]
name = "^extra$"
"""
        )
        self.assertEqual([r.key for r in config.selected_rules()], ["global"])
        selected = config.selected_rules(["extra"])
        self.assertEqual([r.key for r in selected], ["global", "extra:extra"])

    def test_unknown_profile_rejected(self) -> None:
        config = parse("[[rules]]\nname = \"^x$\"\n")
        with self.assertRaises(ConfigError):
            config.selected_rules(["nope"])

    def test_defaults_inherited(self) -> None:
        config = parse(
            """
[global.defaults]
nice = 5
governor = "performance"
[global.defaults.freq]
little = { min = 1000000, max = 1500000 }

[[rules]]
name = "^foo$"
cpus = "little"
"""
        )
        rule = config.rules[0]
        self.assertEqual(rule.nice, 5)
        self.assertEqual(rule.governor, "performance")
        self.assertEqual(rule.freq["little"].min, 1000000)
        self.assertEqual(rule.freq["little"].max, 1500000)

    def test_rule_priority_and_matchers(self) -> None:
        config = parse(
            """
[[rules]]
priority = 7
name = "^(foo|bar)$"
exe = "^/usr/bin/"
cmdline = "--flag"
uid = [0, 1000]
cpus = "0-7"
sched = "batch"
ioprio = "be:4"
nice = -3
"""
        )
        rule = config.rules[0]
        self.assertEqual(rule.priority, 7)
        self.assertEqual(rule.uids, frozenset({0, 1000}))
        self.assertEqual(rule.sched, "batch")
        self.assertEqual(rule.ioprio.value(), (2 << 13) | 4)
        self.assertEqual(rule.nice, -3)
        self.assertEqual(rule.cpus, tuple(range(8)))

    def test_disabled_rule_may_have_no_matchers(self) -> None:
        config = parse('[[rules]]\nenabled = false\ncpus = "big"\n')
        self.assertFalse(config.rules[0].enabled)

    def test_enabled_rule_requires_matcher(self) -> None:
        with self.assertRaises(ConfigError):
            parse('[[rules]]\ncpus = "big"\n')

    def test_governor_requires_target(self) -> None:
        with self.assertRaises(ConfigError):
            parse('[[rules]]\nname = "^x$"\ngovernor = "performance"\n')

    def test_duplicate_rule_id(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse(
                '[[rules]]\nid = "same"\nname = "^a$"\n'
                '[[rules]]\nid = "same"\nname = "^b$"\n'
            )
        self.assertIn("duplicate", str(ctx.exception))

    def test_bad_regex_reports_line(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse('[[rules]]\nname = "([unclosed"\n')
        self.assertEqual(ctx.exception.line, 2)
        self.assertIn("invalid name regex", str(ctx.exception))

    def test_unknown_rule_key_reports_line(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse('[[rules]]\nname = "^x$"\nbogus = 1\n')
        self.assertEqual(ctx.exception.line, 3)
        self.assertIn("unknown key 'bogus'", str(ctx.exception))

    def test_unknown_global_key_reports_line(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse("[global]\nnope = true\n")
        self.assertEqual(ctx.exception.line, 2)

    def test_invalid_toml_reports_line(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse("[global]\nwhitelist_only = \n")
        self.assertIsNotNone(ctx.exception.line)
        self.assertIn("invalid TOML", str(ctx.exception))

    def test_freq_errors_report_line(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse(
                '[[rules]]\nname = "^x$"\n[rules.freq]\n'
                'little = { min = 2000000, max = 1000000 }\n'
            )
        self.assertEqual(ctx.exception.line, 4)
        with self.assertRaises(ConfigError) as ctx:
            parse(
                '[[rules]]\nname = "^x$"\n[rules.freq]\n'
                'huge = { min = 1000000 }\n'
            )
        self.assertEqual(ctx.exception.line, 4)

    def test_freq_requires_known_alias(self) -> None:
        with self.assertRaises(ConfigError) as ctx:
            parse('[[rules]]\nname = "^x$"\n[rules.freq]\nunknown = { max = 1000000 }\n')
        self.assertIn("unknown cluster alias", str(ctx.exception))

    def test_invalid_cluster_alias(self) -> None:
        with self.assertRaises(ConfigError):
            parse('[clusters]\n"bad alias" = "0-1"\n')
        with self.assertRaises(ConfigError):
            parse('[clusters]\nlittle = "nope"\n')

    def test_nice_range(self) -> None:
        with self.assertRaises(ConfigError):
            parse('[[rules]]\nname = "^x$"\nnice = 30\n')

    def test_ioprio_forms(self) -> None:
        self.assertEqual(parse_ioprio("be:4").value(), (2 << 13) | 4)
        self.assertEqual(parse_ioprio("rt:1").value(), (1 << 13) | 1)
        self.assertEqual(parse_ioprio("idle").value(), 3 << 13)
        self.assertEqual(parse_ioprio("none").value(), 0)
        self.assertEqual(parse_ioprio((2 << 13) | 6).value(), (2 << 13) | 6)
        with self.assertRaises(ConfigError):
            parse_ioprio("be:9")
        with self.assertRaises(ConfigError):
            parse_ioprio("bogus")

    def test_example_configuration_parses(self) -> None:
        config = load_config(EXAMPLE_CONFIG)
        self.assertTrue(config.whitelist_only)
        keys = [rule.key for rule in config.rules]
        self.assertIn("compositor", keys)
        self.assertIn("game", keys)
        self.assertIn("throughput", config.profiles)
        self.assertIn("throughput:compile", [rule.key for rule in config.profiles["throughput"]])
        self.assertEqual(config.clusters["big"], "7")
        self.assertFalse(config.rules[0].enabled)


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
