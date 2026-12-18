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
"""Revèrbd's phase 1: a folder for every chip of b43-next-traces, and the
check of the boards' folders.

    prepare.py TRACES [--check]

For each chip directory of TRACES (bcmNNNN-revR) it makes chips/bcmNNNN-revR/:
bus.txt from backplane.py's CHIPS where it has the chip and the file is not
there yet, and in wl.txt the `captured` lines, one for each radio of each
board's wl-revinfo.txt, the rest of the file left as it is. With --check it
writes nothing and reports instead: a bus.txt that gives another backplane
than CHIPS, a captured line that differs, and each board whose folder names
a chip, wl, host or path that is not there.
"""

import argparse
import os
import re
import sys

import spec

import backplane                # noqa: E402  (spec put interpreter/ on the path)
import busfile                  # noqa: E402

QEMU = os.path.join(spec.ROOT, "qemu")


def revinfo(path):
    """Each radio of a wl-revinfo.txt as a dict, numbers where they are."""
    radios, cur = [], {}
    for line in open(path):
        words = line.split()
        if not words:
            continue
        if words[0] == "===":
            cur = {}
            radios.append(cur)
        elif len(words) == 2:
            if not radios:
                radios.append(cur)
            try:
                cur[words[0]] = int(words[1], 0)
            except ValueError:
                cur[words[0]] = words[1]
    return radios


def captured_line(board, r):
    drv = r.get("driverrev")
    driver = ".".join(str(drv >> s & 0xFF) for s in (24, 16, 8, 0)) if drv is not None else "-"
    ucode = r.get("ucoderev")
    return (f"captured {board} driver={driver} "
            f"ucode={'-' if ucode is None else f'{ucode >> 16}.{ucode & 0xFFFF}'} "
            f"corerev={r.get('corerev', '-')} deviceid={r.get('deviceid', 0):#06x}")


def chip_name(chipid):
    num = chipid & 0xFFFF
    return f"bcm{num:x}-rev{chipid >> 16 & 0xF}" if num < 0xA000 else f"bcm{num}-rev{chipid >> 16 & 0xF}"


def wl_text(path, captured):
    keep = []
    if os.path.exists(path):
        keep = [line for line in open(path).read().splitlines() if not line.startswith("captured ")]
    while keep and not keep[-1].strip():
        keep.pop()
    lines = keep + ([""] if keep and captured else []) + captured
    return "\n".join(lines) + "\n" if lines else ""


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("traces")
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    problems = []
    known = {chip_name(c["chipid"]): (n, c) for n, c in backplane.CHIPS.items()}
    names = sorted(d for d in os.listdir(args.traces) if re.fullmatch(r"bcm\w+-rev\d+", d))
    for chip in names:
        d = os.path.join(spec.CHIPS, chip)
        bus = os.path.join(d, "bus.txt")
        if chip in known:
            name, entry = known[chip]
            if os.path.exists(bus):
                if not busfile.same(entry, busfile.load(bus).chip):
                    problems.append(f"{chip}: bus.txt is not backplane.CHIPS[{name!r}]")
            elif args.check:
                problems.append(f"{chip}: no bus.txt")
            else:
                os.makedirs(d, exist_ok=True)
                with open(bus, "w") as f:
                    f.write(f"# backplane.CHIPS[{name!r}]: its sources are given there\n")
                    f.write(busfile.dumps(name, entry))
        captured = []
        for board in sorted(os.listdir(os.path.join(args.traces, chip))):
            info = os.path.join(args.traces, chip, board, "wl-revinfo.txt")
            if os.path.exists(info):
                captured += [captured_line(board, r) for r in revinfo(info)]
        wl = os.path.join(d, "wl.txt")
        text = wl_text(wl, captured)
        if args.check:
            if not os.path.exists(wl) or open(wl).read() != text:
                problems.append(f"{chip}: wl.txt's captured lines are not the traces'")
        else:
            os.makedirs(d, exist_ok=True)
            with open(wl, "w") as f:
                f.write(text)

    for name in spec.boards():
        try:
            b = spec.Board(name)
        except (SystemExit, OSError, ValueError) as e:
            problems.append(f"board {name}: {e}")
            continue
        if not os.path.isdir(b.chip_spec.dir):
            problems.append(f"board {name}: no chip {b.chip}")
        elif b.wl not in b.chip_spec.wl:
            problems.append(f"board {name}: {b.chip}'s wl.txt has no wl {b.wl}")
        if not os.path.exists(os.path.join(QEMU, f"{b.host}.md")) and b.host != "pc":
            problems.append(f"board {name}: no host {b.host} in qemu/")
        if not b.chip_spec.bus_path and not b.d11:
            problems.append(f"board {name}: {b.chip} has no bus.txt and the board no d11")
        for path in filter(None, (b.capture and b.capture[0], b.dump, b.nvram and b.nvram[0])):
            if not os.path.exists(os.path.join(args.traces, path)) and \
                    path not in tracked(args.traces):
                problems.append(f"board {name}: {path} is not in the traces")
    for p in problems:
        print(p)
    sys.exit(1 if problems and args.check else 0)


def tracked(traces):
    """The traces' files, from git where a sparse or blobless checkout does
    not have them on disk."""
    if not hasattr(tracked, "files"):
        out = os.popen(f"git -C '{traces}' ls-tree -r --name-only HEAD 2>/dev/null").read()
        tracked.files = set(out.split("\n"))
    return tracked.files


if __name__ == "__main__":
    main()
