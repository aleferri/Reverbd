#!/usr/bin/env python3
"""The guest's commands: the board's mailbox (airport.py) read by an agent
played by the test as agent.c reads it, and the air posting them at its
barriers."""

import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.dirname(HERE), HERE]

import spec                     # noqa: E402,F401  (b43-tools' interpreter/ on the path)

import air                      # noqa: E402
import airport                  # noqa: E402
from test_air import topology   # noqa: E402


class Board:
    def __init__(self):
        self.seen = []

    def mmio_read(self, off, bits):
        self.seen.append(("r", off))
        return 0

    def mmio_write(self, off, val, bits):
        self.seen.append(("w", off))


class Port:
    def __init__(self):
        self.sent = []

    def guest(self, n, kind, arg):
        self.sent.append((n, kind, arg))


def agent_step(board, run):
    """One look at the mailbox, as agent.c's loop: run(command) gives what
    it prints and its status."""
    seq = board.mmio_read(airport.MBOX_SEQ, 32)
    if not seq:
        return False
    cmd = b""
    while True:
        w = board.mmio_read(airport.MBOX_DATA, 32).to_bytes(4, "little")
        cmd += w
        if b"\0" in w:
            break
    board.mmio_write(airport.MBOX_ACK, seq, 32)
    printed, status = run(cmd.split(b"\0")[0].decode())
    for i in range(0, len(printed), 4):
        board.mmio_write(airport.MBOX_OUT, int.from_bytes(printed[i:i + 4].ljust(4, b"\0"), "little"), 32)
    board.mmio_write(airport.MBOX_DONE, seq << 8 | status, 32)
    return True


class Mailbox(unittest.TestCase):
    def test_command_round_trip(self):
        board, port = Board(), Port()
        box = airport.Mailbox(port)
        box.attach(board)
        self.assertFalse(agent_step(board, None))
        box.post(1, b"wl assoc")
        box.post(2, b"true")
        ran = []

        def run(cmd):
            ran.append(cmd)
            return (b"BSSID 02:00:00:00:00:01\nRSSI -40\n", 0) if cmd == "wl assoc" else (b"", 0)

        self.assertTrue(agent_step(board, run))
        self.assertTrue(agent_step(board, run))
        self.assertFalse(agent_step(board, run))
        self.assertEqual(ran, ["wl assoc", "true"])
        self.assertEqual(port.sent, [
            (1, "taken", "-"), (0, "out", b"BSSID 02:00:00:00:00:01".hex()),
            (0, "out", b"RSSI -40".hex()), (1, "done", "0"), (2, "taken", "-"), (2, "done", "0")])
        self.assertEqual([x for x in board.seen if 0x3F40 <= x[1] < 0x3F60], [])


class Air(unittest.TestCase):
    def test_posted_at_its_barrier(self):
        a = air.Air(topology("a", "b"), ["a", "b"])
        a.at(5000, lambda: a.post("a", "wl assoc"))
        for n in "ab":
            a.hello(n)
        now = {"a": 0, "b": 0}
        got = []
        while not got:
            for n in "ab":
                barrier = a.barriers[0][0] if a.barriers else None
                stop = now[n] + 1000 if barrier is None or barrier <= now[n] else min(now[n] + 1000, barrier)
                a.advance(n, now[n], stop, now[n])
            for n, lines in a.grants().items():
                got += [(now[n], line) for line in lines if line[0] == "K"]
                now[n] = a.nodes[n].stop
        self.assertEqual(got, [(5000, "K 1 " + b"wl assoc".hex())])
        a.guest("a", 7000, 1, "taken", "-")
        a.guest("a", 7000, 0, "out", b"BSSID x".hex())
        a.guest("a", 9000, 1, "done", "0")
        c = a.commands[("a", 1)]
        self.assertEqual((c.posted, c.taken, c.done), (5000, (7000, None), (9000, 0)))
        self.assertEqual(a.printed, [(7000, "a", "BSSID x")])


if __name__ == "__main__":
    unittest.main()
