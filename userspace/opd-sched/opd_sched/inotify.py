"""Minimal inotify wrapper (ctypes) used to reload the configuration.

Watches the directory containing the config file, so both in-place edits
(IN_CLOSE_WRITE) and atomic replacements (IN_MOVED_TO) are detected.  If
inotify is unavailable the daemon falls back to mtime polling.
"""

from __future__ import annotations

import ctypes
import logging
import os
import struct

IN_ACCESS = 0x00000001
IN_MODIFY = 0x00000002
IN_ATTRIB = 0x00000004
IN_CLOSE_WRITE = 0x00000008
IN_MOVED_FROM = 0x00000040
IN_MOVED_TO = 0x00000080
IN_CREATE = 0x00000100
IN_DELETE = 0x00000200
IN_DELETE_SELF = 0x00000400
IN_MOVE_SELF = 0x00000800
IN_IGNORED = 0x00008000
IN_Q_OVERFLOW = 0x00004000

WATCH_MASK = (
    IN_CLOSE_WRITE
    | IN_MOVED_TO
    | IN_MOVED_FROM
    | IN_CREATE
    | IN_DELETE
    | IN_ATTRIB
    | IN_DELETE_SELF
    | IN_MOVE_SELF
)

_EVENT_HEADER = struct.Struct("iIII")
_O_NONBLOCK = getattr(os, "O_NONBLOCK", 0o4000)
_O_CLOEXEC = getattr(os, "O_CLOEXEC", 0o2000000)


class InotifyWatcher:
    def __init__(self, logger: logging.Logger | None = None):
        self.logger = logger or logging.getLogger("opd-sched.inotify")
        self.fd: int | None = None
        self._paths: dict[int, str] = {}
        self._libc = None
        try:
            libc = ctypes.CDLL(None, use_errno=True)
            fd = libc.inotify_init1(_O_NONBLOCK | _O_CLOEXEC)
        except (OSError, AttributeError) as exc:
            self.logger.info("inotify unavailable (%s); using mtime polling", exc)
            return
        if fd < 0:
            error = ctypes.get_errno()
            self.logger.info(
                "inotify_init1 failed (%s); using mtime polling", os.strerror(error)
            )
            return
        self._libc = libc
        self.fd = fd

    @property
    def active(self) -> bool:
        return self.fd is not None

    def add(self, path: str) -> bool:
        if self.fd is None or self._libc is None:
            return False
        wd = self._libc.inotify_add_watch(self.fd, os.fsencode(path), WATCH_MASK)
        if wd < 0:
            error = ctypes.get_errno()
            self.logger.warning("cannot watch %s: %s", path, os.strerror(error))
            return False
        self._paths[wd] = path
        return True

    def read(self) -> list[tuple[str, int]]:
        """Return ``(path, mask)`` pairs; ``path`` is the watched path/name."""
        if self.fd is None:
            return []
        result: list[tuple[str, int]] = []
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return []
        except OSError as exc:
            self.logger.warning("inotify read failed: %s", exc)
            return []
        offset = 0
        while offset + _EVENT_HEADER.size <= len(data):
            wd, mask, _cookie, name_len = _EVENT_HEADER.unpack_from(data, offset)
            offset += _EVENT_HEADER.size
            name = data[offset : offset + name_len].split(b"\x00", 1)[0].decode(
                "utf-8", "replace"
            )
            offset += name_len
            base = self._paths.get(wd, "")
            path = os.path.join(base, name) if name and base else base
            result.append((path, mask))
            if mask & IN_IGNORED:
                self._paths.pop(wd, None)
        return result

    def close(self) -> None:
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
        self.fd = None
        self._paths.clear()
