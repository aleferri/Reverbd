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
"""The radio medium between Revèrbd's nodes: who hears a frame, how strong,
and whether it survives.

A node sits on a chanspec, "CH/BW" with u or l for the 2.4 GHz 40 MHz
secondary above or below ("6/20", "1/40u", "36/80"), at a position in
metres, with a transmit power. A frame reaches every other node: its power
there is the transmit power less the path loss (log-distance from the free
space loss at 1 m, or the link's attenuation where the script gives one)
less what of the transmit spectrum falls outside the receiver's band
(leak_db(), the 802.11 transmit spectral masks). A node's PHY syncs on it when it
came on its primary channel at a bandwidth it receives, above the noise by
what the lowest rate needs; it decodes it when its SINR, against every
other frame on the air meanwhile at its leaked power, reaches what the
frame's rate needs (ppdu.py). A link may also lose frames at random: `loss`, the probability,
drawn from a generator seeded by the script's seed, the sender, its frame
number and the receiver, the same in every run; `mode` drop (the receiver
hears nothing) or fcs (it hears the frame with a bad FCS).
"""

import functools
import math
import random
from dataclasses import dataclass, field

import ppdu

# 802.11 transmit spectral masks, (offset from the centre in MHz, dBr),
# linear between the points; the OFDM ones scale with the bandwidth.
MASK_OFDM20 = ((0, 0), (9, 0), (11, -20), (20, -28), (30, -40), (1000, -40))
MASK_DSSS = ((0, 0), (11, 0), (11.01, -30), (22, -30), (22.01, -50), (1000, -50))
STEP_MHZ = 0.25
BLOCKS_80 = (36, 52, 100, 116, 132, 149)
# A frame whose rate the PHY control word does not give (corerev 40+) needs
# what 6 Mb/s OFDM does; air.py counts such frames.
LOWEST_RATE_SNR_DB = ppdu.SENS_OFDM[6] - ppdu.noise_dbm(20, ppdu.REF_NF_DB)


def band_of(ch):
    return 2 if ch <= 14 else 5


def freq_mhz(ch):
    if ch == 14:
        return 2484
    return 2407 + 5 * ch if ch <= 14 else 5000 + 5 * ch


@dataclass(frozen=True)
class Chanspec:
    primary: int
    bw: int
    center: float           # MHz

    @property
    def band(self):
        return band_of(self.primary)

    @property
    def edges(self):
        return self.center - self.bw / 2, self.center + self.bw / 2

    def __str__(self):
        return f"{self.primary}/{self.bw}"


def chanspec(text):
    ch, _, bw = text.partition("/")
    side = bw[-1] if bw and bw[-1] in "ul" else ""
    ch, bw = int(ch), int(bw.rstrip("ul") or 20)
    f = freq_mhz(ch)
    if bw == 20:
        return Chanspec(ch, 20, f)
    if ch <= 14:
        if bw != 40 or not side:
            raise ValueError(f"{text}: 2.4 GHz takes 20 or 40u/40l")
        return Chanspec(ch, 40, f + (10 if side == "u" else -10))
    base = next((b for b in reversed(BLOCKS_80) if ch >= b), None)
    if base is None or ch > base + 12 or (ch - base) % 4:
        raise ValueError(f"{text}: not a 5 GHz channel with a wider block")
    if bw == 40:
        return Chanspec(ch, 40, f + (10 if (ch - base) % 8 == 0 else -10))
    if bw == 80:
        return Chanspec(ch, 80, freq_mhz(base) + 30)
    raise ValueError(f"{text}: bandwidth {bw}")


def mask_dbr(offset, bw, dsss):
    pts = MASK_DSSS if dsss else tuple((x * bw / 20 if x < 1000 else x, y) for x, y in MASK_OFDM20)
    o = abs(offset)
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        if o <= x1:
            return y0 + (y1 - y0) * (o - x0) / (x1 - x0)
    return pts[-1][1]


@functools.lru_cache(maxsize=None)
def leak_db(tx, rx, dsss=False):
    """dB of a transmission on tx that falls inside rx's band, against its
    whole power: 0 or nearly so on the same band, -20 and less on an
    adjacent one, -inf where no point of the mask reaches it."""
    span = (tx.bw / 2 + 60) if not dsss else 60
    lo, hi = rx.edges
    inside = total = 0.0
    n = int(2 * span / STEP_MHZ)
    for i in range(n):
        f = tx.center - span + (i + 0.5) * STEP_MHZ
        p = 10 ** (mask_dbr(f - tx.center, tx.bw, dsss) / 10)
        total += p
        if lo <= f < hi:
            inside += p
    return 10 * math.log10(inside / total) if inside else -math.inf


def path_loss_db(d_m, f_mhz, exponent):
    fspl1 = 20 * math.log10(f_mhz) - 27.55
    return fspl1 + 10 * exponent * math.log10(max(d_m, 1.0))


def dbm_sum(values):
    mw = sum(10 ** (v / 10) for v in values if v > -math.inf)
    return 10 * math.log10(mw) if mw else -math.inf


@dataclass
class Station:
    name: str
    chan: Chanspec
    pos: tuple = (0.0, 0.0, 0.0)
    txpower: float = 20.0       # dBm
    nf: float = 7.0             # the receiver's noise figure, dB


@dataclass
class Link:
    atten_db: float = None
    loss: float = 0.0
    mode: str = "fcs"


@dataclass(eq=False)
class OnAir:
    id: int
    sender: str
    seq: int                    # the sender's frame number
    start: int                  # ns, at the sender's antenna
    end: int
    chan: Chanspec
    ppdu: object                # ppdu.Ppdu
    data: bytes
    rx: dict = field(default_factory=dict)      # receiver -> dBm at its antenna
    heard: set = field(default_factory=set)     # receivers whose PHY syncs on it
    lost: dict = field(default_factory=dict)    # receiver -> drop or fcs
    version: int = 0                            # changes of its MPDU since its launch
    phyctl: int = None
    model_end: int = None                       # where the chip's TX engine ends it


class Medium:
    """The stations and links as they are now; place() fixes what a frame
    meets when it goes on the air, so that a later change of the topology
    applies to the frames after it."""

    def __init__(self, seed=0, exponent=3.0):
        self.seed, self.exponent = seed, exponent
        self.stations, self.links = {}, {}
        self.frames = []

    def add(self, st):
        self.stations[st.name] = st

    def link(self, a, b, **opts):
        lk = self.links.setdefault(frozenset((a, b)), Link())
        for k, v in opts.items():
            setattr(lk, k, v)
        return lk

    def link_of(self, a, b):
        return self.links.get(frozenset((a, b)), Link())

    def noise_dbm(self, rx):
        st = self.stations[rx]
        return ppdu.noise_dbm(st.chan.bw, st.nf)

    def place(self, f):
        sender = self.stations[f.sender]
        for name, st in self.stations.items():
            if name == f.sender:
                continue
            lk = self.link_of(f.sender, name)
            pl = lk.atten_db if lk.atten_db is not None else \
                path_loss_db(math.dist(sender.pos, st.pos), f.chan.center, self.exponent)
            f.rx[name] = sender.txpower - pl + leak_db(f.chan, st.chan, f.ppdu.enc == ppdu.ENC_CCK)
            on_primary = f.chan.primary == st.chan.primary and f.ppdu.bw <= st.chan.bw
            if on_primary and f.rx[name] - self.noise_dbm(name) >= LOWEST_RATE_SNR_DB:
                f.heard.add(name)
            if lk.loss and random.Random(f"{self.seed}:{f.sender}:{f.seq}:{name}").random() < lk.loss:
                f.lost[name] = lk.mode
        self.frames.append(f)

    def delivered(self, f, rx):
        """Whether rx's PHY gets f at all."""
        return rx in f.heard and f.lost.get(rx) != "drop"

    def fate(self, f, rx):
        """ok or fcs for a frame rx got, once every frame that may overlap
        it is on the air."""
        if rx in f.lost:
            return "fcs"
        others = [g.rx[rx] for g in self.frames
                  if g is not f and g.sender != rx and g.start < f.end and f.start < g.end]
        sinr = f.rx[rx] - dbm_sum(others + [self.noise_dbm(rx)])
        need = f.ppdu.snr_db() if f.ppdu.mbps or f.ppdu.mcs is not None else LOWEST_RATE_SNR_DB
        return "ok" if sinr >= need else "fcs"

    def forget(self, before):
        self.frames = [f for f in self.frames if f.end >= before]
