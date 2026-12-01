"""Linux proc connector (netlink, CN_IDX_PROC) event source.

The kernel only exposes this when built with CONFIG_CONNECTOR and
CONFIG_PROC_EVENTS.  ``open`` therefore fails cleanly on kernels without it
(the tablet's 7.3.4 kernel returns EPROTONOSUPPORT) and the daemon falls back
to 1 s polling.

Wire format (include/uapi/linux/connector.h + cn_proc.h):

    struct nlmsghdr       16 bytes
    struct cn_msg         20 bytes: cb_id{idx,val}, seq, ack, len, flags
    struct proc_event     16 bytes header + union body
        u32 what; u32 cpu; u64 timestamp_ns (8-byte aligned -> at offset 8)
        event_data at offset 16

The previous parser read the body at offset 12 (it modelled timestamp_ns as a
u32 and ignored the 8-byte alignment padding) and used 0x4 for PROC_EVENT_EXIT,
which is actually PROC_EVENT_UID; PROC_EVENT_EXIT is 0x80000000.  It worked only
because CONFIG_CONNECTOR is off on this kernel and the polling path hid it
(audit §16.2).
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
PROC_EVENT_UID = 0x00000004
PROC_EVENT_GID = 0x00000040
PROC_EVENT_SID = 0x00000080
PROC_EVENT_PTRACE = 0x00000100
PROC_EVENT_COMM = 0x00000200
PROC_EVENT_NONZERO_EXIT = 0x20000000
PROC_EVENT_COREDUMP = 0x40000000
PROC_EVENT_EXIT = 0x80000000

NLMSG_ERROR = 2
NLMSG_DONE = 3
NLM_F_REQUEST = 0x01

_NLMSGHDR = struct.Struct("=IHHII")
# cb_id(idx,val) seq ack len flags -- exactly sizeof(struct cn_msg) == 20 bytes.
_CN_MSG = struct.Struct("=IIIIHH")
_CN_MSG_SIZE = _CN_MSG.size  # 20, no trailing padding
# what, cpu, 8-byte-aligned timestamp_ns.  "=" disables alignment padding, so
# the explicit u64 keeps the total at 16 bytes matching the kernel struct.
_PROC_EVENT = struct.Struct("=IIQ")
_BODY_OFFSET = _PROC_EVENT.size  # 16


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
            f"ProcEvent(kind={self.kind:#x}, pid={self.pid}, tgid={self.tgid}, "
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
        # proc_cn_mcast_ctl accepts either a bare enum (len 4) or a
        # struct proc_input {mcast_op, event_type} (len 8).  Send the bare form,
        # which the kernel maps to PROC_EVENT_ALL.
        payload = struct.pack("=I", PROC_CN_MCAST_LISTEN)
        cn_msg = _CN_MSG.pack(
            CN_IDX_PROC, CN_VAL_PROC, 0, 0, len(payload), 0
        ) + payload
        header = _NLMSGHDR.pack(
            _NLMSGHDR.size + len(cn_msg), NLMSG_DONE, NLM_F_REQUEST, 0, os.getpid()
        )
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
                events.extend(
                    self._parse_connector(
                        data, offset + _NLMSGHDR.size, offset + msg_len
                    )
                )
            offset += (msg_len + 3) & ~3
        return events

    def _parse_connector(self, data: bytes, start: int, end: int) -> list[ProcEvent]:
        if start + _CN_MSG_SIZE > end:
            return []
        idx, val, _seq, _ack, payload_len, _flags = _CN_MSG.unpack_from(data, start)
        if idx != CN_IDX_PROC or val != CN_VAL_PROC:
            return []
        payload_start = start + _CN_MSG_SIZE
        payload_end = min(payload_start + payload_len, end)
        if payload_start + _BODY_OFFSET > payload_end:
            return []
        what, _cpu, _timestamp = _PROC_EVENT.unpack_from(data, payload_start)
        body = payload_start + _BODY_OFFSET
        body_len = payload_end - body
        events: list[ProcEvent] = []

        # `what` carries one event bit per message (the union has a single
        # member per event), so test the specific bit instead of masking.
        if what & PROC_EVENT_EXEC:
            if body_len < 8:
                return []
            pid, tgid = struct.unpack_from("=II", data, body)
            events.append(ProcEvent(PROC_EVENT_EXEC, pid=pid, tgid=tgid))
        elif what & PROC_EVENT_FORK:
            if body_len < 16:
                return []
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
            # exit_proc_event: process_pid, process_tgid, exit_code,
            # exit_signal, parent_pid, parent_tgid (24 bytes).  We only need
            # the first two fields, but require the full struct.
            if body_len < 24:
                return []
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