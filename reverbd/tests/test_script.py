#!/usr/bin/env python3
"""The Lua runtime: a topology and its events, with nodes played by the test."""

import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.dirname(HERE), HERE]

import script                   # noqa: E402
from test_air import A, B, data_frame  # noqa: E402

LUA = """
air { seed = 3, lookahead_us = 1 }
local a = node "a" { board = "hp-550", chanspec = "6/20", pos = {0, 0, 0} }
local b = node "b" { board = "compaq-cq57", chanspec = "6/20", pos = {5, 0, 0} }
at(0.002, function() log("b leaves"); b:move{5000, 0, 0}; a:sh("wl assoc") end)
every(0.001, function() log("tick") end)
expect { from = a, to = b, kind = "data", min = 1 }
expect { finding = "malformed", max = 0 }
expect { node = a, commands = "ok" }
expect { node = a, output = "^BSSID", min = 1 }
run { until_s = 0.004 }
"""


def drive(run, frames):
    """Both nodes step 1 us at a time; a sends frames at their times."""
    a = run.air
    for n in a.nodes:
        a.hello(n)
    now = dict.fromkeys(a.nodes, 0)
    while True:
        for n in a.nodes:
            for start, data in frames:
                if n == "a" and now[n] <= start < now[n] + 1000:
                    a.tx(n, start, None, 0x1, data)
            barrier = a.barriers[0][0] if a.barriers else None
            stop = now[n] + 1000 if barrier is None or barrier <= now[n] else min(now[n] + 1000, barrier)
            a.advance(n, now[n], stop, now[n])
        g = a.grants()
        if any(v == ["E"] for v in g.values()):
            return
        for n, lines in g.items():
            for line in lines:
                if line[0] == "K":
                    k = int(line.split()[1])
                    a.guest(n, now[n] + 500, k, "taken", "-")
                    a.guest(n, now[n] + 500, 0, "out", b"BSSID 02:00:00:00:00:02".hex())
                    a.guest(n, now[n] + 900, k, "done", "0")
            now[n] = a.nodes[n].stop


class Script(unittest.TestCase):
    def test_events_and_expectations(self):
        run = script.Run()
        run.lua().execute(LUA)
        run.build()
        drive(run, [(1_000_000, data_frame(B, A, seq=1)), (3_000_000, data_frame(B, A, seq=2))])
        self.assertEqual(run.check(), 0)
        self.assertEqual(run.air.oracle.decoded[("a", "b", "data")], 1)
        self.assertEqual([line.split("s  ")[1] for line in run.lines],
                         ["tick", "b leaves", "tick", "tick", "tick"])


if __name__ == "__main__":
    unittest.main()
