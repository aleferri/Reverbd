#!/usr/bin/env python3
#
#   Copyright (C) 2026  b43-tools contributors
#
#   This program is free software; you can redistribute it and/or modify
#   it under the terms of the GNU General Public License version 2
#   as published by the Free Software Foundation.
#
#   This program is distributed in the hope that it will be useful,
#   but WITHOUT ANY WARRANTY; without even the implied warranty of
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#   GNU General Public License for more details.
"""A Revèrbd run from a Lua script: the topology, the events, what must
happen. The script runs once, to declare; its event functions run in the
air at their times, every node stopped there.

    script.py SCRIPT.lua --traces DIR [--out DIR] [--manual] [--dry-run]

    air { seed = 1, lookahead_us = 1, react_us = 20, exponent = 3 }
    local ap = node "ap" { board = "compaq-cq57", chanspec = "6/20",
                           pos = {0, 0, 0}, txpower = 20, nf = 7,
                           boot = {"wl up", ...} }      -- the guest's commands
    beacons "neigh" { chanspec = "3/20", pos = {8, 0, 0}, ssid = "neigh",
                      bssid = "02:00:00:00:99:01", interval_tu = 100 }
    link(ap, sta, { atten_db = 60, loss = 0.01, mode = "fcs" })   -- or "drop"
    at(5, function() sta:move{30, 0, 0} end)          -- seconds of air time
    at(8, function() sta:sh("wl assoc") end)          -- a command for its guest
    every(1, function() log(now()) end)
    expect { from = sta, to = ap, kind = "data", min = 10 }
    expect { finding = "response", max = 0 }
    expect { node = sta, commands = "ok" }            -- every one run, status 0
    expect { node = sta, output = "BSSID", min = 1 }  -- a line it printed (a regex)
    run { until_s = 60 }

Each node is its board's folder (boards/BOARD/board.txt): the run line with
--air and --node added to the board's options, the capture made into an
mmiotrace in OUT/NODE/ first. A node's guest runs the commands of sh()
when its agent (reverbd/agent/agent.c) takes them from the board's mailbox; what
they print and their exit status come back the same way. --manual starts
nothing and waits for the nodes to connect to OUT/air.sock; --dry-run
prints the topology and the commands. The report is the oracle's (oracle.py), then each expectation;
the exit status is 1 when one fails.
"""

import argparse
import os
import re
import shlex
import subprocess
import sys

from lupa import LuaRuntime

import air
import medium as med
import spec

TOOLS = spec.ROOT
S_NS = 1_000_000_000


def table(t):
    return dict(t.items()) if t is not None else {}


def seq(t):
    return [t[i] for i in range(1, len(t) + 1)] if t is not None else []


def mac(text):
    return bytes.fromhex(text.replace(":", ""))


class Handle:
    """A node or a beacon source in the script."""

    def __init__(self, run, name):
        self.run, self.name = run, name

    def move(self, pos):
        self.run.medium.stations[self.name].pos = tuple(float(x) for x in seq(pos))

    def power(self, dbm):
        self.run.medium.stations[self.name].txpower = float(dbm)

    def sh(self, command):
        if self.name not in self.run.nodes:
            raise ValueError(f"{self.name} has no guest")
        if self.run.air is None:
            self.run.events.append((0, lambda: self.run.air.post(self.name, command)))
        else:
            self.run.air.post(self.name, command)


class Run:
    def __init__(self):
        self.opts = {}
        self.medium = None
        self.nodes, self.sources = {}, []
        self.events, self.expectations = [], []
        self.until_s = None
        self.air = None
        self.lines = []

    def station(self, name, o):
        if self.medium is None:
            self.declare_air({})
        pos = tuple(float(x) for x in seq(o.get("pos"))) or (0.0, 0.0, 0.0)
        self.medium.add(med.Station(name, med.chanspec(o.get("chanspec", "1/20")), pos,
                                    float(o.get("txpower", 20)), float(o.get("nf", 7))))
        return Handle(self, name)

    def declare_air(self, o):
        self.opts = o
        self.medium = med.Medium(seed=int(o.get("seed", 0)),
                                 exponent=float(o.get("exponent", 3.0)))

    def lua(self):
        L = LuaRuntime(unpack_returned_tuples=True)
        g = L.globals()
        run = self

        def node(name):
            def declare(t):
                o = table(t)
                run.nodes[name] = (spec.Board(o["board"]), seq(o.get("boot")))
                return run.station(name, o)
            return declare

        def beacons(name):
            def declare(t):
                o = table(t)
                h = run.station(name, o)
                run.sources.append(air.Beacons(name, o.get("ssid", name).encode(),
                                               mac(o["bssid"]), int(o.get("interval_tu", 100)),
                                               int(float(o.get("phase_us", 0)) * 1000)))
                return h
            return declare

        def link(a, b, t):
            run.medium.link(a.name, b.name, **{k: (v if k == "mode" else float(v))
                                               for k, v in table(t).items()})

        def at(t, fn):
            run.events.append((int(float(t) * S_NS), fn))

        def every(dt, fn, start=None):
            step = int(float(dt) * S_NS)

            def schedule(t):
                def again():
                    fn()
                    schedule(t + step)
                if run.air is None:
                    run.events.append((t, again))
                else:
                    run.air.at(t, again)
            schedule(int(float(start if start is not None else dt) * S_NS))

        def expect(t):
            o = table(t)
            for k in ("from", "to", "node"):
                if k in o:
                    o[k] = o[k].name
            run.expectations.append(o)

        def declare_run(t):
            run.until_s = float(table(t).get("until_s", 10))

        g.air = lambda t: run.declare_air(table(t))
        g.node, g.beacons, g.link = node, beacons, link
        g.at, g.every, g.expect, g.run = at, every, expect, declare_run
        g.now = lambda: run.air.low() / S_NS if run.air else 0.0
        g.log = lambda text: run.lines.append(f"{g.now():12.6f} s  {text}")
        return L

    def build(self):
        o = self.opts
        self.air = air.Air(self.medium, list(self.nodes),
                           lookahead_ns=int(float(o.get("lookahead_us", 1)) * 1000),
                           react_ns=int(float(o.get("react_us", 20)) * 1000),
                           until_ns=int(self.until_s * S_NS) if self.until_s else None)
        for src in self.sources:
            self.air.source(src)
        for t, fn in self.events:
            self.air.at(t, fn)

    def commands(self, out, traces):
        sock = os.path.join(out, "air.sock")
        for name, (board, boot) in self.nodes.items():
            d = os.path.join(out, name)
            trace = os.path.join(d, "capture.mmiotrace")
            make = None
            if board.capture:
                path, tool = board.capture
                src = shlex.quote(os.path.join(traces, path))
                words = [w.replace("{file}", src) for w in tool]
                if words[0].endswith(".py"):
                    words.insert(0, "python3")
                make = " ".join(words) + " > " + shlex.quote(trace)
            yield name, d, make, board.command(trace, d, ["--air", sock, "--node", name], boot)

    def check(self):
        failed = 0
        decoded, findings = self.air.oracle.decoded, self.air.oracle.findings
        for e in self.expectations:
            if "finding" in e:
                n = sum(1 for _t, k, _n, _x in findings if k == e["finding"])
                ok, what = n <= int(e.get("max", 0)), f"{e['finding']} findings: {n}"
            elif "commands" in e:
                cmds = [c for (node, _n), c in self.air.commands.items() if node == e["node"]]
                bad = [c.text for c in cmds if c.done is None or c.done[1] != 0]
                ok, what = not bad, f"{e['node']} commands: {len(cmds) - len(bad)} of {len(cmds)} ok"
            elif "output" in e:
                n = sum(1 for _t, node, line in self.air.printed
                        if node == e["node"] and re.search(e["output"], line))
                ok = n >= int(e.get("min", 1))
                what = f"{e['node']} printed /{e['output']}/: {n}"
            else:
                n = decoded[(e["from"], e["to"], e.get("kind", "data"))]
                ok = n >= int(e.get("min", 1))
                what = f"{e['from']} -> {e['to']} {e.get('kind', 'data')} decoded: {n}"
            print(f"expect {'ok  ' if ok else 'FAIL'} {what}")
            failed += not ok
        return failed


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("script")
    ap.add_argument("--traces", help="a checkout of b43-next-traces")
    ap.add_argument("--out", default="reverbd-run")
    ap.add_argument("--manual", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    run = Run()
    run.lua().execute(open(args.script).read())
    if not run.nodes:
        raise SystemExit(f"{args.script}: no node")
    run.build()
    out = os.path.abspath(args.out)
    cmds = list(run.commands(out, os.path.abspath(args.traces or ".")))
    if args.dry_run:
        for name, st in run.medium.stations.items():
            print(f"{name}: {st.chan} at {st.pos}, {st.txpower:g} dBm")
        for name, d, make, cmd in cmds:
            print(f"{name}:\n  {make or '(no capture)'}\n  {cmd}")
        return
    os.makedirs(out, exist_ok=True)
    procs = []
    if not args.manual:
        if not args.traces:
            raise SystemExit("--traces: the nodes' captures are there")
        for name, d, make, cmd in cmds:
            os.makedirs(d, exist_ok=True)
            if make:
                subprocess.run(make, shell=True, check=True, cwd=TOOLS)
            procs.append(subprocess.Popen(cmd, shell=True, cwd=TOOLS,
                                          stdout=open(os.path.join(d, "run.log"), "w"),
                                          stderr=subprocess.STDOUT))
    air.serve(run.air, os.path.join(out, "air.sock"), lambda text: print(text, file=sys.stderr))
    for p in procs:
        p.wait()
    for line in run.lines:
        print(line)
    for (node, n), c in run.air.commands.items():
        state = f"status {c.done[1]}" if c.done else "taken" if c.taken else "not taken"
        print(f"{c.posted / S_NS:12.6f} s  {node} #{n} {c.text!r}: {state}")
    for t, node, line in run.air.printed:
        print(f"{t / S_NS:12.6f} s  {node}| {line}")
    run.air.oracle.report(sys.stdout)
    sys.exit(1 if run.check() else 0)


if __name__ == "__main__":
    main()
