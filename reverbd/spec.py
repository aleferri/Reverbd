#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026  b43-tools contributors
"""Revèrbd's folders, a chip's and a board's, as text files: an entry a
line, `#` to the end of the line a comment (busfile.parse()).

    chips/CHIP/bus.txt      the backplane (b43-tools' interpreter/busfile.py)
    chips/CHIP/wl.txt       the wl builds that drive the chip:
        wl VERSION host=HOST [KEY=VALUE ...]     one that attaches it here
        captured BOARD driver=VERSION ucode=MAJOR.MINOR corerev=N
                                                 one the board's capture was
                                                 made with (prepare.py)
    boards/BOARD/board.txt
        chip CHIP               a folder of chips/
        host HOST               the QEMU machine: qemu/HOST.md and HOST/,
                                or pc, pmap's x86 guest (b43-tools/pmap/boot.sh)
        wl VERSION              one of the chip's wl lines; none on a board for
                                b43-next
        pci DEVID SUBVENDOR SUBID REVISION
        traces URL COMMIT       the b43-next-traces the paths are in
        capture PATH [TOOL ARGS...]     the capture the board's reads come
                                from; with a tool, the command that writes
                                its mmiotrace, {file} the capture
        dump PATH               an efw-bpdump dump in place of a capture: {trace}
        d11-efw PATH            with a dump, the chip's own firmware's trace of its
                                D11 core (boardd.py --d11-efw)
        nvram PATH [PREFIX]     the variables wl takes, the lines of PREFIX
        nvram-set KEY=VALUE ... more variables
        d11 ADDR COREREV        the D11 to model, where the chip's bus.txt has none
        srom PATH               the board's SROM words (boardd.py --srom), in
                                the board's folder
        set INPUT=VALUE[@READS] boardx.py's --set: an active permutation
        rand INPUT, rand-kind KIND, seed N      boardx.py's generator
        run COMMAND...          the host's run line, from its HOST.md, from
                                the repository's top: {trace} the mmiotrace, {dir}
                                the run's directory, {board} the board's
                                options, {cmds} the guest's commands
"""

import os
import shlex
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
B43_TOOLS = os.environ.get("B43_TOOLS", os.path.join(ROOT, "b43-tools"))
sys.path.insert(0, os.path.join(B43_TOOLS, "interpreter"))

import busfile                  # noqa: E402

CHIPS, BOARDS = os.path.join(HERE, "chips"), os.path.join(HERE, "boards")


def entries(path):
    with open(path) as f:
        return list(busfile.parse(f.read()))


def options(words):
    return dict(w.split("=", 1) for w in words if "=" in w)


class Chip:
    def __init__(self, name):
        self.name, self.dir = name, os.path.join(CHIPS, name)
        bus = os.path.join(self.dir, "bus.txt")
        self.bus_path = bus if os.path.exists(bus) else None
        self.bus = busfile.load(bus) if self.bus_path else None
        self.wl, self.captured = {}, {}
        wl = os.path.join(self.dir, "wl.txt")
        for key, v in entries(wl) if os.path.exists(wl) else ():
            if key == "wl":
                self.wl[v[0]] = options(v[1:])
            elif key == "captured":
                self.captured[v[0]] = options(v[1:])


class Board:
    def __init__(self, name):
        self.name, self.dir = name, os.path.join(BOARDS, name)
        self.sets, self.rands, self.rand_kinds, self.nvram_set = [], [], [], []
        self.seed = self.capture = self.dump = self.nvram = self.d11 = self.run = None
        self.d11_efw = None
        self.pci = self.traces = self.srom = self.wl = None
        for key, v in entries(os.path.join(self.dir, "board.txt")):
            if key in ("chip", "host", "wl"):
                setattr(self, key, v[0])
            elif key == "pci":
                self.pci = tuple(int(x, 0) for x in v)
            elif key == "traces":
                self.traces = tuple(v)
            elif key == "capture":
                self.capture = (v[0], v[1:])
            elif key == "dump":
                self.dump = v[0]
            elif key == "d11_efw":
                self.d11_efw = v[0]
            elif key == "nvram":
                self.nvram = tuple(v)
            elif key == "nvram_set":
                self.nvram_set += v
            elif key == "d11":
                self.d11 = (int(v[0], 0), int(v[1], 0))
            elif key == "srom":
                self.srom = os.path.join(self.dir, v[0])
            elif key == "set":
                self.sets += v
            elif key == "rand":
                self.rands += v
            elif key == "rand_kind":
                self.rand_kinds += v
            elif key == "seed":
                self.seed = int(v[0], 0)
            elif key == "run":
                self.run = " ".join(v)
            else:
                raise SystemExit(f"{self.name}/board.txt: unknown entry {key}")
        self.chip_spec = Chip(self.chip)

    def board_args(self):
        """boardx.py's options for the board: the chip's bus, the D11 where
        the chip's bus has none, the active permutations."""
        out = []
        if self.chip_spec.bus_path:
            out += ["--bus", self.chip_spec.bus_path]
        if self.d11 and not (self.chip_spec.bus and "d11" in self.chip_spec.bus.chip):
            out += ["--d11", hex(self.d11[0]), "--corerev", str(self.d11[1])]
        if self.srom:
            out += ["--srom", self.srom]
        for s in self.sets:
            out += ["--set", s]
        for r in self.rands:
            out += ["--rand", r]
        for k in self.rand_kinds:
            out += ["--rand-kind", k]
        if self.seed is not None:
            out += ["--seed", str(self.seed)]
        return out

    def command(self, trace, rundir, extra=(), cmds=()):
        """The run line with the board's options, extra ones after them,
        and the guest's commands."""
        if self.run is None:
            raise SystemExit(f"{self.name}: no run line")
        quote = lambda args: " ".join(shlex.quote(a) for a in args)
        return self.run.format(trace=shlex.quote(trace), dir=shlex.quote(rundir),
                               board=quote([*self.board_args(), *extra]), cmds=quote(cmds))


def boards():
    return sorted(d for d in os.listdir(BOARDS) if os.path.exists(os.path.join(BOARDS, d, "board.txt")))


def chips():
    return sorted(os.listdir(CHIPS))
