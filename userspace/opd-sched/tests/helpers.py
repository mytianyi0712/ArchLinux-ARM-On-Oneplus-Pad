"""Shared test helpers: sys.path setup and fake cpufreq sysfs trees."""

from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

EXAMPLE_CONFIG = ROOT / "sched.toml"

DEFAULT_GOVERNORS = "ondemand userspace performance schedutil"


def write(path: pathlib.Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="ascii")


def make_policy(
    root: pathlib.Path,
    index: int,
    cpus: str,
    min_freq: int,
    max_freq: int,
    *,
    available: list[int] | None = None,
    governor: str = "schedutil",
    governors: str = DEFAULT_GOVERNORS,
) -> pathlib.Path:
    """Create a fake ``cpufreq/policyN`` directory with the files we use."""
    policy = root / f"policy{index}"
    write(policy / "related_cpus", cpus + "\n")
    write(policy / "cpuinfo_min_freq", f"{min_freq}\n")
    write(policy / "cpuinfo_max_freq", f"{max_freq}\n")
    write(policy / "scaling_min_freq", f"{min_freq}\n")
    write(policy / "scaling_max_freq", f"{max_freq}\n")
    write(policy / "scaling_governor", governor + "\n")
    write(policy / "scaling_available_governors", governors + "\n")
    if available:
        write(policy / "scaling_available_frequencies", " ".join(str(f) for f in available) + "\n")
    return policy
