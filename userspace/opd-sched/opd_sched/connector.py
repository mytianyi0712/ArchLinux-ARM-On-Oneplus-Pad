"""Linux proc connector (netlink, CN_IDX_PROC) event source.

The kernel only exposes this when built with CONFIG_CONNECTOR and
CONFIG_PROC_EVENTS.  ``open`` therefore fails cleanly on kernels without it
(the tablet's 7.3.4 kernel returns EPROTONOSUPPORT) and the daemon falls back
to 1 s polling.
"""

from __future__ import annotations

import logging
import os
import socket
import struct

NETLINK_CONNECTOR = 11
CN_IDX_PROC = 1
CN_VAL_PROC = 1
PROC_CN_MCAST_LISTEN = 1

PROC_EVENT_NONE = 0x00000000
PROC_EVENT_FORK = 0x00000001
PROC_EVENT_EXEC = 0x00000002
PROC_EVENT_EXIT = 0x00000004

NLMSG_ERROR = 2
NLMSG_DONE = 3
NLM_F_REQUEST = 0x01

_NLMSGHDR = struct.Struct("=IHHII")
_CN_MSG = struct.Struct("=IIHHIH")
_CN_MSG_SIZE = 20  # sizeof(struct cn_msg), 4-byte aligned
_PROC_EVENT = struct.Struct("=III")


class ConnectorError(Exception):
    pass


class ProcEvent:
    __slots__ = ("kind", "pid", "tgid", "parent_pid", "parent_tgid", "child_pid", "child_tgid")

    def __init__(
        self,
        kind: int,
        pid: int = 0,
        tgid: int = 0,
        parent_pid: int = 0,
        parent_tgid: int = 0,
        child_pid: int = 0,
        child_tgid: int = 0,
    ):
        self.kind = kind
        self.pid = pid
        self.tgid = tgid
        self.parent_pid = parent_pid
        self.parent_tgid = parent_tgid
        self.child_pid = child_pid
        self.child_tgid = child_tgid

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return (
            f"ProcEvent(kind={self.kind}, pid={self.pid}, tgid={self.tgid}, "
            f"child=({self.child_pid},{self.child_tgid}))"
        )


class ProcConnector:
    """Subscribes to process events and parses netlink messages."""

    def __init__(self, logger: logging.Logger | None = None):
        self.logger = logger or logging.getLogger("opd-sched.connector")
        self.sock: socket.socket | None = None
        self.fd: int | None = None

    @property
    def active(self) -> bool:
        return self.sock is not None

    def open(self) -> bool:
        try:
            sock = socket.socket(socket.AF_NETLINK, socket.SOCK_DGRAM, NETLINK_CONNECTOR)
        except OSError as exc:
            self.logger.info("proc connector unavailable (%s); falling back to polling", exc)
            return False
        try:
            sock.bind((os.getpid(), CN_IDX_PROC))
            sock.settimeout(1.0)
            self._subscribe(sock)
        except OSError as exc:
            self.logger.info("proc connector subscribe failed (%s); falling back to polling", exc)
            try:
                sock.close()
            except OSError:
                pass
            return False
        sock.setblocking(False)
        self.sock = sock
        self.fd = sock.fileno()
        self.logger.info("proc connector active (CN_IDX_PROC)")
        return True

    def _subscribe(self, sock: socket.socket) -> None:
        payload = struct.pack("=I", PROC_CN_MCAST_LISTEN)
        cn_msg = (
            _CN_MSG.pack(CN_IDX_PROC, CN_VAL_PROC, 0, 0, 0, len(payload))
            + b"\x00\x00"
            + payload
        )
        header = _NLMSGHDR.pack(16 + len(cn_msg), NLMSG_DONE, NLM_F_REQUEST, 0, os.getpid())
        sock.send(header + cn_msg)

    def parse(self, data: bytes) -> list[ProcEvent]:
        events: list[ProcEvent] = []
        offset = 0
        length_total = len(data)
        while offset + _NLMSGHDR.size <= length_total:
            msg_len, msg_type, _flags, _seq, _pid = _NLMSGHDR.unpack_from(data, offset)
            if msg_len < _NLMSGHDR.size or offset + msg_len > length_total:
                break
            if msg_type == NLMSG_ERROR:
                if msg_len >= _NLMSGHDR.size + 4:
                    error = struct.unpack_from("=i", data, offset + _NLMSGHDR.size)[0]
                    if error != 0:
                        raise ConnectorError(f"netlink error {error}")
            else:
                # Connector messages (including process events) use NLMSG_DONE.
                events.extend(self._parse_connector(data, offset + _NLMSGHDR.size, offset + msg_len))
            offset += (msg_len + 3) & ~3
        return events

    def _parse_connector(self, data: bytes, start: int, end: int) -> list[ProcEvent]:
        if start + _CN_MSG.size > end:
            return []
        idx, val, _flags, _seq, _ack, payload_len = _CN_MSG.unpack_from(data, start)
        if idx != CN_IDX_PROC or val != CN_VAL_PROC:
            return []
        payload_start = start + _CN_MSG_SIZE
        payload_end = min(payload_start + payload_len, end)
        if payload_start + _PROC_EVENT.size > payload_end:
            return []
        _cpu, _timestamp, what = _PROC_EVENT.unpack_from(data, payload_start)
        body = payload_start + _PROC_EVENT.size
        events: list[ProcEvent] = []
        if what & PROC_EVENT_EXEC:
            pid, tgid = struct.unpack_from("=II", data, body)
            events.append(ProcEvent(PROC_EVENT_EXEC, pid=pid, tgid=tgid))
        elif what & PROC_EVENT_FORK:
            parent_pid, parent_tgid, child_pid, child_tgid = struct.unpack_from(
                "=IIII", data, body
            )
            events.append(
                ProcEvent(
                    PROC_EVENT_FORK,
                    parent_pid=parent_pid,
                    parent_tgid=parent_tgid,
                    child_pid=child_pid,
                    child_tgid=child_tgid,
                )
            )
        elif what & PROC_EVENT_EXIT:
            pid, tgid = struct.unpack_from("=II", data, body)
            events.append(ProcEvent(PROC_EVENT_EXIT, pid=pid, tgid=tgid))
        return events

    def read(self) -> list[ProcEvent]:
        if self.sock is None:
            return []
        try:
            data = self.sock.recv(65536)
        except BlockingIOError:
            return []
        except OSError as exc:
            self.logger.warning("proc connector read failed: %s", exc)
            self.close()
            return []
        try:
            return self.parse(data)
        except (ConnectorError, struct.error) as exc:
            self.logger.warning("proc connector message rejected: %s", exc)
            return []

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None
        self.fd = None
