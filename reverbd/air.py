#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026  b43-tools contributors
"""Revèrbd's air: the one medium the nodes' virtual chips transmit on, each
node a board process (boardd.py --air, airport.py) with its own clock. The
air keeps those clocks together, conservatively, so that no chip ever runs
past a frame it should have heard, and a run repeats.

A node runs its chip in stretches. Before each it tells the air where it is
(now), where it wants to stop, and the earliest time it could transmit
before stopping if it hears nothing (e). A frame that starts at s on one
antenna starts at s + L on the others (L, the lookahead:
aAirPropagationTime, 1 us by default), and a chip cannot answer a frame
sooner than R after it starts (its preamble; 20 us by default). So a node j
will transmit no sooner than

    E_j = min(e_j, min(e_k for k != j, frames on their way to j) + L + R)

and node i may run to its stop once every other node's E_j + L reaches it:
by then every frame that starts on i's antenna before the stop is on the
air. The stop is the node's, min(target, e + L, the next barrier), never
the air's: the air only decides when, so the chips run in the same
stretches in every run. With e = now the node furthest behind can always
go on. A node that promised more (airport.py's chip whose PSM does not run,
or that is idle until its next event) may have asked for a stop past what
the others' promises cover, while a frame on its way to it holds its
sender back: then no node can go. Once every node waits and none may go,
the air lets the one furthest behind go to its horizon, shorter than its
stop, in its go (G with the stop). That is still the same in every run:
every node waits, on requests that are the same in every run.

Before the go the air hands the node the frames that reach it before its
stop (D), and the fate of each it was given that ends by the stop (C),
known by then since every frame that may overlap it is on the air.

    node -> air                         air -> node
    H <name>                            L <lookahead_ns> <react_ns> <barrier or ->
    X <start> <end> <phyctl> <final> <hex>
                                        (a frame the TX engine launches;
                                         end the TX engine's, phyctl - if
                                         the encoding is not known, final
                                         0 if its MPDU may still change)
    U <start> <hex>|=                   (that frame as it streams)
    O <time> <n> taken|done|out <arg>   (the guest took command n, finished
                                         it with exit status arg, printed
                                         the line arg, hex)
    A <now> <stop> <e>                  D <id> <at> <dbm> <enc> <plcp_us> <air_us> <hex>
                                        U <id> <hex>
                                        C <id> ok|fcs
                                        K <n> <hex>  (command n for the guest)
                                        G <next barrier or -> [<stop>]
                                        E (the run is over)

Times in nanoseconds. Barriers are the script's event times: a node stops
at each, and the script's events at T apply once every node is there,
before any frame that starts after T goes on the air. A command an event
posts for a guest reaches its board with the go past T, in its mailbox
(airport.py) before the guest can read past T.
"""

import heapq
import os
import selectors
import socket
import struct

import medium as med
import oracle
import ppdu

LOOKAHEAD_NS = 1000
REACT_NS = 20000
PHY_CTL_SHORTPRMBL = 0x0010
INF = float("inf")


class Node:
    def __init__(self, name):
        self.name = name
        self.now = self.stop = self.e = 0
        self.bound = 0                  # no frame of its stretch may start before
        self.waiting = False
        self.seq = 0
        self.given = {}                 # frame -> fate sent
        self.versions = {}              # frame -> the version it was given
        self.launched = {}              # start -> its frame not yet final
        self.outbox = []                # commands for the guest not yet sent
        self.gone = False               # its board left the air


class Command:
    def __init__(self, text, posted):
        self.text, self.posted = text, posted
        self.taken = self.done = None       # (time, exit status)


class Beacons:
    """A BSS that is not a chip: its beacons, legacy OFDM at 6 Mb/s, every
    interval from phase on, for traffic on a channel of its own or
    overlapping. It hears nothing and answers nothing."""

    def __init__(self, name, ssid, bssid, interval_tu=100, phase_ns=0):
        self.name, self.ssid, self.bssid = name, ssid, bssid
        self.interval, self.next, self.seq = interval_tu * 1024 * 1000, phase_ns, 0

    def frame(self, chan):
        self.seq = (self.seq + 1) & 0xFFF
        body = struct.pack("<QHH", 0, self.interval // 1024000, 0x0401) + \
            bytes([0, len(self.ssid)]) + self.ssid + bytes([1, 4, 0x8C, 0x12, 0x98, 0x24]) + \
            bytes([3, 1, chan.primary])
        mpdu = ppdu.fcs(struct.pack("<HH", 0x0080, 0) + b"\xff" * 6 + self.bssid + self.bssid +
                        struct.pack("<H", self.seq << 4) + body)
        return ppdu.plcp_ofdm(mpdu, 6) + mpdu

    def due(self, until):
        while self.next < until:
            yield self.next
            self.next += self.interval


class Air:
    def __init__(self, medium, names, lookahead_ns=LOOKAHEAD_NS, react_ns=REACT_NS,
                 until_ns=None):
        self.medium, self.L, self.R, self.until = medium, lookahead_ns, react_ns, until_ns
        self.nodes = {n: Node(n) for n in names}
        self.joined = set()
        self.oracle = oracle.Oracle(lookahead_ns)
        self.barriers = []              # heap of (time, order, event)
        self.next_id = 0
        self.unknown_rate = 0
        self.sources = []
        self.commands = {}              # (node, n) -> Command
        self.printed = []               # (time, node, line) of the guests
        self.on_guest = []              # f(node, time, n, kind, arg)

    def post(self, name, text):
        """A command for a node's guest, at the barrier being applied; its
        number."""
        n = len([k for k in self.commands if k[0] == name]) + 1
        self.commands[(name, n)] = Command(text, self.low())
        self.nodes[name].outbox.append(f"K {n} {text.encode().hex()}")
        return n

    def guest(self, name, t, n, kind, arg):
        if kind == "out":
            self.printed.append((t, name, bytes.fromhex(arg).decode(errors="replace")
                                 if arg != "-" else ""))
        elif (name, n) in self.commands:
            setattr(self.commands[(name, n)], kind, (t, None if kind == "taken" else int(arg)))
        for f in self.on_guest:
            f(name, t, n, kind, arg)

    def source(self, src):
        self.sources.append((src, Node(src.name)))

    def emit(self, until):
        for src, node in self.sources:
            for start in src.due(until):
                self.tx_from(node, start, None, 0x1, src.frame(self.medium.stations[src.name].chan))

    def at(self, t_ns, event):
        self.next_id += 1
        heapq.heappush(self.barriers, (t_ns, self.next_id, event))

    def hello(self, name):
        if name not in self.nodes:
            raise KeyError(f"no node {name} in the topology")
        self.joined.add(name)
        return [f"L {self.L} {self.R} {self.barrier_text()}"]

    def barrier_text(self):
        return self.barriers[0][0] if self.barriers else "-"

    def decode(self, name, data, phyctl):
        band = self.medium.stations[name].chan.band
        enc = None if phyctl is None else phyctl & 3
        return ppdu.decode(data, enc, band, bool(phyctl and phyctl & PHY_CTL_SHORTPRMBL))

    def tx(self, name, start, end, phyctl, data, final=True):
        self.tx_from(self.nodes[name], start, end, phyctl, data, final)

    def tx_from(self, node, start, end, phyctl, data, final=True):
        name = node.name
        node.seq += 1
        p = self.decode(name, data, phyctl)
        if start < node.bound:
            self.oracle.causality(start, name, node.bound)
        if not p.ok:
            self.oracle.malformed(start, name, p.errors)
            return
        if p.air_us is None:
            self.unknown_rate += 1
        self.next_id += 1
        f = med.OnAir(self.next_id, name, node.seq, start,
                      end if p.air_us is None else start + int(p.air_us * 1000),
                      self.medium.stations[name].chan, p, data, phyctl=phyctl, model_end=end)
        self.medium.place(f)
        if final:
            self.oracle.transmitted(f, end)
        else:
            node.launched[start] = f

    def update(self, name, start, data):
        """The MPDU of a frame launched at start, as it streams; None if
        it did not change."""
        f = self.nodes[name].launched.pop(start, None)
        if f is None:
            return
        if data is not None:
            p = self.decode(name, data, f.phyctl)
            if not p.ok:
                self.oracle.malformed(start, name, ["as it streams: " + "; ".join(p.errors)])
                f.lost = {rx: "fcs" for rx in f.rx}
                return
            f.data, f.ppdu, f.version = data, p, f.version + 1
        self.oracle.transmitted(f, f.model_end)

    def advance(self, name, now, stop, e):
        node = self.nodes[name]
        node.now, node.stop, node.e, node.waiting = now, stop, max(e, now), True

    def leave(self, name):
        """A node's board left: it transmits nothing more, and nothing waits
        for it."""
        self.nodes[name].gone = True

    def live(self):
        return [n for n in self.nodes.values() if not n.gone]

    def promises(self):
        """E of every node, the frames already on the air that are still
        to reach it counted as the transmissions they are; a node gone
        promises silence for good."""
        es = sorted((INF if n.gone else n.e, n.name) for n in self.nodes.values())
        out = {}
        for n in self.nodes.values():
            if n.gone:
                out[n.name] = INF
                continue
            other = next((e for e, name in es if name != n.name), INF)
            pending = min((f.start for f in self.medium.frames
                           if f.sender != n.name and f not in n.given
                           and self.medium.delivered(f, n.name)), default=INF)
            out[n.name] = min(n.e, min(other, pending) + self.L + self.R)
        return out

    def low(self):
        return min((n.now for n in self.live()), default=INF)

    def apply_barriers(self):
        while self.barriers and self.barriers[0][0] <= self.low():
            _t, _o, event = heapq.heappop(self.barriers)
            event()

    def grants(self):
        """The lines for every waiting node that may go now."""
        if self.joined != set(self.nodes):
            return {}
        self.apply_barriers()
        waiting = [n.stop for n in self.nodes.values() if n.waiting]
        if waiting:
            self.emit(max(waiting) + self.L)
        out = {}
        if self.until is not None and self.low() >= self.until:
            for n in self.nodes.values():
                if n.waiting:
                    n.waiting = False
                    out[n.name] = ["E"]
            return out
        E = self.promises()
        horizons = {}
        for n in self.live():
            if not n.waiting:
                continue
            horizon = horizons[n.name] = \
                min((E[m] for m in self.nodes if m != n.name), default=INF) + self.L
            if horizon < n.stop or (self.barriers and n.stop > self.barriers[0][0]):
                continue
            out[n.name] = self.go(n)
        if not out and self.live() and all(n.waiting for n in self.live()):
            n = min((n for n in self.live() if horizons[n.name] > n.now),
                    key=lambda n: (n.now, n.name), default=None)
            if n is not None:
                n.stop = horizons[n.name]
                out[n.name] = self.go(n, shortened=True)
        self.forget(self.low() - 10 * self.R)
        return out

    def go(self, n, shortened=False):
        """The lines of n's go, to its stop."""
        lines = self.lines(n)
        first = min((int(x.split()[2]) for x in lines if x[0] == "D"), default=INF)
        n.bound = min(n.e, first + self.R)
        out = n.outbox + lines + [f"G {self.barrier_text()}" + (f" {n.stop}" if shortened else "")]
        n.outbox = []
        n.waiting = False
        return out

    def forget(self, before):
        self.medium.forget(before)
        kept = set(self.medium.frames)
        for n in self.nodes.values():
            n.given = {f: v for f, v in n.given.items() if f in kept}
            n.versions = {f: v for f, v in n.versions.items() if f in kept}

    def lines(self, n):
        events = []
        for f in self.medium.frames:
            if f.sender == n.name:
                continue
            at = f.start + self.L
            if f not in n.given and at < n.stop and self.medium.delivered(f, n.name):
                n.given[f], n.versions[f] = None, f.version
                p = f.ppdu
                events.append((at, f.id, 0,
                               f"D {f.id} {at} {f.rx[n.name]:.1f} "
                               f"{'-' if p.enc is None else p.enc} {p.preamble_us or 0:g} "
                               f"{(f.end - f.start) / 1000:g} {f.data.hex()}"))
            elif f in n.given and n.given[f] is None and n.versions[f] != f.version:
                n.versions[f] = f.version
                events.append((at, f.id, 1, f"U {f.id} {f.data.hex()}"))
            if f in n.given and n.given[f] is None and f.end + self.L <= n.stop:
                fate = n.given[f] = self.medium.fate(f, n.name)
                self.oracle.fate(f, n.name, fate)
                events.append((f.end + self.L, f.id, 2, f"C {f.id} {fate}"))
        return [text for *_k, text in sorted(events)]


def serve(air, path, log=lambda text: None):
    """The air on a UNIX socket, until every node is gone."""
    if os.path.exists(path):
        os.unlink(path)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(path)
    srv.listen(len(air.nodes))
    sel = selectors.DefaultSelector()
    sel.register(srv, selectors.EVENT_READ)
    conns, bufs, names = {}, {}, {}
    while True:
        for key, _ in sel.select():
            if key.fileobj is srv:
                c, _ = srv.accept()
                sel.register(c, selectors.EVENT_READ)
                bufs[c] = b""
                continue
            c = key.fileobj
            data = c.recv(1 << 16)
            if not data:
                sel.unregister(c)
                c.close()
                name = names.pop(c, None)
                if name:
                    log(f"{name} gone")
                    del conns[name]
                    air.leave(name)
                    if not conns:
                        return
                    for gone_name, lines in air.grants().items():
                        if gone_name in conns:
                            reply(conns[gone_name], lines)
                continue
            bufs[c] += data
            while b"\n" in bufs[c]:
                line, bufs[c] = bufs[c].split(b"\n", 1)
                req = line.decode().split()
                if not req:
                    continue
                if req[0] == "H":
                    names[c], conns[req[1]] = req[1], c
                    reply(c, air.hello(req[1]))
                elif req[0] == "X":
                    air.tx(names[c], int(req[1]), int(req[2]),
                           None if req[3] == "-" else int(req[3], 16), bytes.fromhex(req[5]),
                           final=req[4] == "1")
                elif req[0] == "U":
                    air.update(names[c], int(req[1]),
                               None if req[2] == "=" else bytes.fromhex(req[2]))
                elif req[0] == "O":
                    air.guest(names[c], int(req[1]), int(req[2]), req[3], req[4])
                elif req[0] == "A":
                    air.advance(names[c], *map(int, req[1:4]))
            for name, lines in air.grants().items():
                reply(conns[name], lines)


def reply(conn, lines):
    conn.sendall(("".join(line + "\n" for line in lines)).encode())
