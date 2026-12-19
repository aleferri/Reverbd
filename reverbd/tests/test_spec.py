#!/usr/bin/env python3
"""Phase 1's folders: every bus.txt as boardd takes it, every board's run line."""

import argparse
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import spec                     # noqa: E402

import backplane                # noqa: E402
import boardd                   # noqa: E402
import busfile                  # noqa: E402


def options(*argv):
    ap = argparse.ArgumentParser()
    boardd.add_options(ap)
    return ap.parse_args(list(argv))


class Buses(unittest.TestCase):
    def test_axi_bus_is_the_chip(self):
        for chip in spec.chips():
            c = spec.Chip(chip)
            if c.bus and c.bus.kind == "axi":
                args = options("--bus", c.bus_path)
                saved = dict(backplane.CHIPS)
                busfile.apply(args, c.bus)
                self.assertEqual(args.chip, c.bus.name)
                rom = backplane.cores(args.chip)[c.bus.chip["erom"]]
                if c.bus.name in saved:
                    self.assertTrue(busfile.same(saved[c.bus.name], c.bus.chip), chip)
                self.assertTrue(rom is not None)

    def test_ssb_bus(self):
        c = spec.Chip("bcm4312-rev1")
        args = options()
        busfile.apply(args, c.bus)
        self.assertEqual((args.d11, args.corerev), (0x18001000, 15))
        self.assertEqual(args.ssb_ids, [0x42439006, 0x4243812F, 0x424380DA, 0x42438209])


class Boards(unittest.TestCase):
    def test_every_board_loads(self):
        for name in spec.boards():
            b = spec.Board(name)
            if b.wl is not None:
                self.assertIn(b.wl, b.chip_spec.wl, name)

    def test_run_line(self):
        b = spec.Board("hp-550")
        line = b.command("/r/capture.mmiotrace", "/r", ["--air", "/r/air.sock", "--node", "sta"],
                         ["wl up", "wl join b43test"])
        self.assertIn(f"qemu/e1200/run.sh $E1200 /r --bus {b.chip_spec.bus_path} "
                      "--air /r/air.sock --node sta -- 'wl up' 'wl join b43test'", line)
        self.assertTrue(line.startswith("TRACE=/r/capture.mmiotrace "))

    def test_d11_run_line(self):
        self.assertEqual(spec.Board("rt-ax56u").command("/r/capture.mmiotrace", "/r"),
                         "qemu/rax50v2/run.sh $RTAX56U $RTAX56U/initramfs.cpio /r "
                         "/r/capture.mmiotrace --d11 0x84001000 --corerev 130")


if __name__ == "__main__":
    unittest.main()
