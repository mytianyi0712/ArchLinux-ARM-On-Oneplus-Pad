"""Procfs readers: process metadata, thread lists, pid enumeration."""

from __future__ import annotations

import os
from dataclasses import dataclass, field


@dataclass
class ProcInfo:
    pid: int
    comm: str = ""
    exe: str | None = None
    cmdline: str = ""
    uid: int | None = None
    starttime: int | None = None
    threads: tuple[int, ...] = field(default_factory=tuple)


def _read_text(path: str) -> str | None:
    try:
        with open(path, "rb") as handle:
            return handle.read().decode("utf-8", "replace")
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return None
    except OSError:
        return None


def read_comm(pid: int) -> str | None:
    text = _read_text(f"/proc/{pid}/comm")
    return text.strip() if text is not None else None


def read_cmdline(pid: int) -> str | None:
    text = _read_text(f"/proc/{pid}/cmdline")
    if text is None:
        return None
    return text.replace("\x00", " ").strip()


def read_exe(pid: int) -> str | None:
    try:
        target = os.readlink(f"/proc/{pid}/exe")
    except (FileNotFoundError, ProcessLookupError, PermissionError, OSError):
        return None
    if target.endswith(" (deleted)"):
        target = target[: -len(" (deleted)")]
    return target


def read_uid(pid: int) -> int | None:
    text = _read_text(f"/proc/{pid}/status")
    if text is None:
        return None
    for line in text.splitlines():
        if line.startswith("Uid:"):
            fields = line.split()
            if len(fields) >= 2 and fields[1].isdigit():
                return int(fields[1])
    return None


def read_starttime(pid: int) -> int | None:
    text = _read_text(f"/proc/{pid}/stat")
    if text is None:
        return None
    end = text.rfind(")")
    if end < 0:
        return None
    rest = text[end + 2 :].split()
    # rest[0] is field 3 (state); field 22 (starttime) is rest[19].
    if len(rest) <= 19:
        return None
    try:
        return int(rest[19])
    except ValueError:
        return None


def read_threads(pid: int) -> tuple[int, ...]:
    try:
        entries = os.listdir(f"/proc/{pid}/task")
    except (FileNotFoundError, ProcessLookupError, PermissionError, OSError):
        return ()
    tids: list[int] = []
    for entry in entries:
        if entry.isdigit():
            tids.append(int(entry))
    return tuple(sorted(tids))


def read_proc(pid: int) -> ProcInfo | None:
    comm = read_comm(pid)
    if comm is None:
        return None
    return ProcInfo(
        pid=pid,
        comm=comm,
        exe=read_exe(pid),
        cmdline=read_cmdline(pid) or "",
        uid=read_uid(pid),
        starttime=read_starttime(pid),
        threads=read_threads(pid),
    )


def list_pids() -> list[int]:
    pids: list[int] = []
    try:
        entries = os.listdir("/proc")
    except OSError:
        return pids
    for entry in entries:
        if entry.isdigit():
            pids.append(int(entry))
    return pids
