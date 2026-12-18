#!/usr/bin/env python3
"""Two virtual chips on the air, each behind its airport: one sends a data
frame to the other, which acknowledges it. Needs b43-fwcutter's output of a
driver with ucode30_mimo and its initvals in REVERBD_FW (STATUS.md: wl
6.30.223.271's wlc_hybrid.o_shipped)."""

import os
import sys
import threading
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.dirname(HERE)]

import spec                     # noqa: E402,F401  (b43-tools' interpreter/ on the path)

import air                      # noqa: E402
import airport                  # noqa: E402
import medium as med            # noqa: E402
import rxframe                  # noqa: E402
import txframe                  # noqa: E402

FW = os.environ.get("REVERBD_FW")
UCODE = "ucode30_mimo"
RUN_US = 3000


def macfilter(chip, offset, mac):
    """b43_macfilter_set(): the word, with the step bit, then three words."""
    chip.mmio_write(0x420, offset | 0x20, 16)
    for i in range(0, 6, 2):
        chip.mmio_write(0x422, mac[i] | mac[i + 1] << 8, 16)


@unittest.skipUnless(FW, "REVERBD_FW: b43-fwcutter's output with " + UCODE)
class TwoChips(unittest.TestCase):
    def test_data_and_ack(self):
        """ucode30_mimo to ucode30_mimo, on channel 1: the data frame
        decoded and acknowledged once, its TX status the ACK's."""
        m = med.Medium(seed=1)
        for n in ("ap", "sta"):
            m.add(med.Station(n, med.chanspec("1/20")))
        m.link("ap", "sta", atten_db=50)
        the_air = air.Air(m, ["ap", "sta"], until_ns=RUN_US * 1000)
        path = f"/tmp/airport-test-{os.getpid()}.sock"
        threading.Thread(target=air.serve, args=(the_air, path), daemon=True).start()
        while not os.path.exists(path):
            pass
        chips = {n: rxframe.setup(FW, UCODE)[0] for n in ("ap", "sta")}
        logs = {n: [] for n in chips}
        ports = {n: airport.AirPort(c, path, n, logs[n].append) for n, c in chips.items()}
        macfilter(chips["ap"], 0, rxframe.ME)
        macfilter(chips["sta"], 0, rxframe.PEER)
        ring, hdr, frame = txframe.synthetic(chips["ap"].phy.read(0) >> 8 & 0xF)
        chips["ap"].txe.tx_frame(ring, hdr + frame)
        chips["ap"].poke()

        def run(chip):
            try:
                while True:
                    chip.advance(10)
            except SystemExit:
                pass

        ts = [threading.Thread(target=run, args=(c,)) for c in chips.values()]
        for t in ts:
            t.start()
        for t in ts:
            t.join(600)
        the_air.oracle.report(sys.stdout)
        for n, c in chips.items():
            print(n, "TX status", [" ".join(f"{w:08x}" for w in s.words) for s in c.txe.status])
        self.assertTrue(ports)
        decoded = the_air.oracle.decoded
        self.assertEqual(decoded[("ap", "sta", "data")], 1)
        self.assertEqual(decoded[("sta", "ap", "ctl")], 1)
        self.assertEqual(len(chips["ap"].txe.status), 1)
        kinds = {k for _t, k, _n, _x in the_air.oracle.findings}
        self.assertFalse(kinds & {"causality", "malformed", "response", "retry"})


if __name__ == "__main__":
    unittest.main()
