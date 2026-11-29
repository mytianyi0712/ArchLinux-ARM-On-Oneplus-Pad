"""Small shared helpers: logging, slugging and atomic file writes."""

from __future__ import annotations

import logging
import os
import re
import sys
import tempfile
import time
from datetime import datetime, timezone

LOG_FORMAT = "%(asctime)s %(levelname)-7s %(name)s: %(message)s"
LOGGER_NAME = "opd-sched"


def get_logger(level: str = "info", stream=None) -> logging.Logger:
    logger = logging.getLogger(LOGGER_NAME)
    numeric = getattr(logging, str(level).upper(), logging.INFO)
    logger.setLevel(numeric)
    if not logger.handlers:
        handler = logging.StreamHandler(stream or sys.stderr)
        handler.setFormatter(logging.Formatter(LOG_FORMAT, "%Y-%m-%d %H:%M:%S"))
        logger.addHandler(handler)
    else:
        logger.setLevel(numeric)
    logger.propagate = False
    return logger


def parse_log_level(value: str) -> str:
    allowed = {"debug", "info", "warning", "error", "critical"}
    text = str(value).lower()
    if text not in allowed:
        raise ValueError(f"invalid log level {value!r} (expected one of {', '.join(sorted(allowed))})")
    return text


def slugify(text: str, maxlen: int = 28) -> str:
    """Turn arbitrary text into a cgroup-safe name fragment."""
    slug = re.sub(r"[^A-Za-z0-9_.-]+", "-", str(text)).strip("-._")
    slug = re.sub(r"-{2,}", "-", slug)
    return slug[:maxlen] or "rule"


def atomic_write_text(path: str, text: str, mode: int = 0o644) -> None:
    """Write *text* to *path* via rename so readers never see a partial file."""
    directory = os.path.dirname(os.path.abspath(path)) or "."
    os.makedirs(directory, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".tmp-", dir=directory)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(text)
        os.chmod(tmp, mode)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat()


def monotonic() -> float:
    return time.monotonic()
