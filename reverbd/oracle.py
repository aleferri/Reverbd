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
"""What the air sees, held against 802.11: Revèrbd's measure of the model.
Two chips that talk on the bench talk here too, by the standard's rules; a
place where they do not is a finding, with the time and the nodes:

  malformed     a PPDU decode() rejects: it never reaches the air
  airtime       the chip's TX engine ends a frame more than AIRTIME_TOL_US
                from where its PLCP says it ends
  causality     a frame that starts before its sender's promise (air.py),
                which a ucode that kept SIFS could not have sent
  response      an ACK, CTS or Block Ack that does not start SIFS (+-
                SIFS_TOL_US) after the end of the frame it answers, the last
                one its sender decoded from the ACK's RA, as its sender
                heard it: the air's delay later
  retry         a frame sent again (same TA, RA, sequence and fragment
                number) without the Retry bit

and it counts the frames each node decoded from each other, by type, for
the script's expectations.
"""

from collections import Counter

SIFS_US = {2: 10, 5: 16}
SIFS_TOL_US = 0.9               # +-10% of a 9 us slot (aSIFSTime's tolerance)
AIRTIME_TOL_US = 1.0
KINDS = {0: "mgmt", 1: "ctl", 2: "data"}
RESPONSES = {0xD: "ACK", 0xC: "CTS", 0x9: "BA"}


def mpdu_fields(m):
    fc = m[0] | m[1] << 8
    a1 = m[4:10] if len(m) >= 10 else None
    a2 = m[10:16] if len(m) >= 16 else None
    seq = (m[22] | m[23] << 8) if len(m) >= 24 and (fc >> 2 & 3) != 1 else None
    return fc, a1, a2, seq


class Oracle:
    def __init__(self, delay_ns):
        self.delay_ns = delay_ns
        self.findings = []
        self.decoded = Counter()        # (sender, receiver, kind) -> frames decoded
        self.last_ok = {}               # receiver -> (frame, its TA)
        self.seen = {}                  # (TA, RA, seq) -> retry bit of the first

    def finding(self, t_ns, kind, node, text):
        self.findings.append((t_ns, kind, node, text))

    def malformed(self, t_ns, node, errors):
        self.finding(t_ns, "malformed", node, "; ".join(errors))

    def transmitted(self, f, model_end):
        if f.ppdu.air_us is not None and model_end is not None:
            d = (model_end - f.end) / 1000
            if abs(d) > AIRTIME_TOL_US:
                self.finding(f.start, "airtime", f.sender,
                             f"{f.ppdu.name}: the TX engine ends it {d:+.1f} us from its PLCP")
        m = f.ppdu.mpdus[0]
        fc, ra, ta, seq = mpdu_fields(m)
        if fc >> 2 & 3 == 1 and fc >> 4 & 0xF in RESPONSES:
            self.response(f, fc >> 4 & 0xF, ra)
        if seq is not None and ra is not None and ra[0] & 1 == 0:
            key = (ta, ra, seq)
            retry = bool(fc & 0x0800)
            if key in self.seen and not retry:
                self.finding(f.start, "retry", f.sender, f"seq {seq >> 4} sent again without Retry")
            self.seen.setdefault(key, retry)

    def response(self, f, sub, ra):
        prev = self.last_ok.get(f.sender)
        if prev is None or prev[1] != ra:
            self.finding(f.start, "response", f.sender,
                         f"{RESPONSES[sub]} to {ra.hex(':')} answers nothing it decoded")
            return
        g = prev[0]
        gap = (f.start - g.end - self.delay_ns) / 1000
        want = SIFS_US[f.chan.band]
        if abs(gap - want) > SIFS_TOL_US:
            self.finding(f.start, "response", f.sender,
                         f"{RESPONSES[sub]} {gap:.1f} us after the frame it answers, SIFS {want}")

    def fate(self, f, rx, fate):
        if fate != "ok":
            return
        fc, _ra, ta, _seq = mpdu_fields(f.ppdu.mpdus[0])
        self.decoded[(f.sender, rx, KINDS.get(fc >> 2 & 3, "?"))] += 1
        self.last_ok[rx] = (f, ta)

    def causality(self, t_ns, node, promised):
        self.finding(t_ns, "causality", node,
                     f"starts {(promised - t_ns) / 1000:.1f} us before its promise")

    def report(self, out):
        kinds = Counter(k for _t, k, _n, _x in self.findings)
        out.write(f"findings: {len(self.findings)}" +
                  "".join(f", {k} {n}" for k, n in sorted(kinds.items())) + "\n")
        for t, kind, node, text in self.findings:
            out.write(f"  {t / 1e9:12.6f} s  {kind:9} {node}: {text}\n")
        out.write("decoded:\n")
        for (s, r, k), n in sorted(self.decoded.items()):
            out.write(f"  {s} -> {r} {k}: {n}\n")
