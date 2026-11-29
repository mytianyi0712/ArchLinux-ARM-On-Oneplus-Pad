"""Tests for proc connector netlink message parsing."""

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


def netlink_message(what: int, body: bytes, msg_type: int = NLMSG_DONE) -> bytes:
    payload = struct.pack("=III", 0, 1000, what) + body
    cn_msg = struct.pack("=IIHHIH", 1, 1, 0, 0, 0, len(payload)) + b"\x00\x00" + payload
    header = struct.pack("=IHHII", 16 + len(cn_msg), msg_type, 1, 0, 0)
    return header + cn_msg


class ConnectorParseTests(unittest.TestCase):
    def setUp(self) -> None:
        self.connector = ProcConnector()

    def test_exec_event(self) -> None:
        data = netlink_message(PROC_EVENT_EXEC, struct.pack("=II", 4242, 4242))
        events = self.connector.parse(data)
        self.assertEqual(len(events), 1)
        event = events[0]
        self.assertEqual(event.kind, PROC_EVENT_EXEC)
        self.assertEqual((event.pid, event.tgid), (4242, 4242))

    def test_fork_event_with_thread(self) -> None:
        data = netlink_message(
            PROC_EVENT_FORK, struct.pack("=IIII", 100, 100, 4243, 100)
        )
        event = self.connector.parse(data)[0]
        self.assertEqual(event.kind, PROC_EVENT_FORK)
        self.assertEqual((event.parent_pid, event.parent_tgid), (100, 100))
        self.assertEqual((event.child_pid, event.child_tgid), (4243, 100))

    def test_exit_event(self) -> None:
        data = netlink_message(PROC_EVENT_EXIT, struct.pack("=III", 7, 7, 9))
        event = self.connector.parse(data)[0]
        self.assertEqual(event.kind, PROC_EVENT_EXIT)
        self.assertEqual((event.pid, event.tgid), (7, 7))

    def test_netlink_error_raises(self) -> None:
        header = struct.pack("=IHHII", 20, NLMSG_ERROR, 0, 0, 0)
        data = header + struct.pack("=i", -3)
        with self.assertRaises(ConnectorError):
            self.connector.parse(data)

    def test_unrelated_connector_index_ignored(self) -> None:
        payload = struct.pack("=III", 0, 0, PROC_EVENT_EXEC) + struct.pack("=II", 1, 1)
        cn_msg = struct.pack("=IIHHIH", 9, 9, 0, 0, 0, len(payload)) + b"\x00\x00" + payload
        header = struct.pack("=IHHII", 16 + len(cn_msg), NLMSG_DONE, 1, 0, 0)
        self.assertEqual(self.connector.parse(header + cn_msg), [])

    def test_truncated_message_is_ignored(self) -> None:
        data = netlink_message(PROC_EVENT_EXEC, struct.pack("=II", 1, 1))
        self.assertEqual(self.connector.parse(data[:-8]), [])


if __name__ == "__main__":  # pragma: no cover
    unittest.main()
