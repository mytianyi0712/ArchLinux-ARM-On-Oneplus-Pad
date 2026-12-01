"""Tests for proc connector netlink message parsing.

The fixtures are built with the *kernel's* field layout (u64 aligned
timestamp_ns, struct cn_msg without trailing padding) so a regression back to
the old 12-byte body offset or the wrong PROC_EVENT_EXIT bit fails here.
"""

from __future__ import annotations

import struct
import unittest

from tests.helpers import ROOT  # noqa: F401  (sets sys.path)

from opd_sched.connector import (
    ConnectorError,
    ProcConnector,
    PROC_EVENT_EXEC,
    PROC_EVENT_EXIT,
    PROC_EVENT_FORK,
)

NLMSG_DONE = 3
NLMSG_ERROR = 2


def connector_message(
    what: int,
    body: bytes,
    msg_type: int = NLMSG_DONE,
    idx: int = 1,
    val: int = 1,
) -> bytes:
    # struct proc_event: what u32, cpu u32, timestamp_ns u64 (aligned at 8),
    # then event_data at 16.  build a 16-byte header explicitly.
    header = struct.pack("=IIQ", what, 0, 1000)
    payload = header + body
    # struct cn_msg: cb_id idx/val, seq, ack, len, flags; size == 20.
    cn_msg = struct.pack("=IIIIHH", idx, val, 0, 0, len(payload), 0) + payload
    nl = struct.pack("=IHHII", 16 + len(cn_msg), msg_type, 1, 0, 0)
    return nl + cn_msg


class ConnectorParseTests(unittest.TestCase):
    def setUp(self) -> None:
        self.connector = ProcConnector()

    def test_exec_event(self) -> None:
        data = connector_message(PROC_EVENT_EXEC, struct.pack("=II", 4242, 4242))
        events = self.connector.parse(data)
        self.assertEqual(len(events), 1)
        event = events[0]
        self.assertEqual(event.kind, PROC_EVENT_EXEC)
        self.assertEqual((event.pid, event.tgid), (4242, 4242))

    def test_fork_event_with_thread(self) -> None:
        data = connector_message(
            PROC_EVENT_FORK, struct.pack("=IIII", 100, 100, 4243, 100)
        )
        event = self.connector.parse(data)[0]
        self.assertEqual(event.kind, PROC_EVENT_FORK)
        self.assertEqual((event.parent_pid, event.parent_tgid), (100, 100))
        self.assertEqual((event.child_pid, event.child_tgid), (4243, 100))

    def test_exit_event_full_struct(self) -> None:
        # exit_proc_event is 24 bytes: pid, tgid, exit_code, exit_signal,
        # parent_pid, parent_tgid.
        body = struct.pack("=IIIIII", 7, 7, 0, 0, 1, 1)
        data = connector_message(PROC_EVENT_EXIT, body)
        event = self.connector.parse(data)[0]
        self.assertEqual(event.kind, PROC_EVENT_EXIT)
        self.assertEqual((event.pid, event.tgid), (7, 7))

    def test_exit_bit_is_not_uid(self) -> None:
        # 0x4 is PROC_EVENT_UID, not EXIT; the old parser mislabelled it.
        uid_payload = struct.pack("=II", 5, 5)
        data = connector_message(0x00000004, uid_payload)
        self.assertEqual(self.connector.parse(data), [])

    def test_netlink_error_raises(self) -> None:
        header = struct.pack("=IHHII", 20, NLMSG_ERROR, 0, 0, 0)
        data = header + struct.pack("=i", -3)
        with self.assertRaises(ConnectorError):
            self.connector.parse(data)

    def test_unrelated_connector_index_ignored(self) -> None:
        data = connector_message(
            PROC_EVENT_EXEC, struct.pack("=II", 1, 1), idx=9, val=9
        )
        self.assertEqual(self.connector.parse(data), [])

    def test_truncated_message_is_ignored(self) -> None:
        data = connector_message(PROC_EVENT_EXEC, struct.pack("=II", 1, 1))
        self.assertEqual(self.connector.parse(data[:-8]), [])

    def test_truncated_body_is_ignored(self) -> None:
        # Only 4 of the 8 bytes the exec body needs.
        data = connector_message(PROC_EVENT_EXEC, b"\x01\x00\x00\x00")
        self.assertEqual(self.connector.parse(data), [])


if __name__ == "__main__":  # pragma: no cover
    unittest.main()