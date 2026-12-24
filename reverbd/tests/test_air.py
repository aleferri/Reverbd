#!/usr/bin/env python3
"""The air, the medium and the PPDU checks, with nodes played by the test."""

import os
import socket
import sys
import threading
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.dirname(HERE)]

import spec                     # noqa: E402,F401  (b43-tools' interpreter/ on the path)

import air                      # noqa: E402
import medium as med            # noqa: E402
import ppdu                     # noqa: E402
import rxframe                  # noqa: E402

A, B, C = (bytes.fromhex(x) for x in ("020000000001", "020000000002", "020000000003"))


def data_frame(ra, ta, seq=1, retry=False, length=40):
    fc = 0x0108 | (0x0800 if retry else 0)
    m = ppdu.fcs(fc.to_bytes(2, "little") + b"\x2c\x00" + ra + ta + ra +
                 (seq << 4).to_bytes(2, "little") + bytes(length))
    return ppdu.plcp_ofdm(m, 24) + m


def ack(ra):
    m = ppdu.fcs(b"\xd4\x00\x00\x00" + ra)
    return ppdu.plcp_ofdm(m, 6) + m


def topology(*names, chans=None, **links):
    m = med.Medium(seed=7)
    for i, n in enumerate(names):
        m.add(med.Station(n, med.chanspec((chans or {}).get(n, "6/20")), pos=(5.0 * i, 0, 0)))
    for pair, opts in links.items():
        m.link(*pair.split("_"), **opts)
    return m


class Ppdu(unittest.TestCase):
    def test_ofdm(self):
        p = ppdu.decode(ack(A), ppdu.ENC_OFDM, band=2)
        self.assertTrue(p.ok, p.errors)
        self.assertEqual(p.air_us, 20 + 4 * 6 + 6)
        self.assertEqual(ppdu.decode(ack(A), ppdu.ENC_OFDM, band=5).air_us, 44)

    def test_cck_at_5ghz(self):
        m = ack(A)[ppdu.PLCP_LEN:]
        cck = bytes((0x0A, 0x04)) + (8 * len(m)).to_bytes(2, "little") + b"\0\0" + m
        self.assertEqual(ppdu.decode(cck, ppdu.ENC_CCK, band=2).errors, [])
        self.assertEqual(ppdu.decode(cck, ppdu.ENC_CCK, band=5).errors, ["CCK at 5 GHz"])

    def test_bad_fcs_and_length(self):
        bad = bytearray(ack(A))
        bad[-1] ^= 1
        self.assertIn("FCS", ppdu.decode(bytes(bad), ppdu.ENC_OFDM).errors)
        self.assertTrue(any("length" in e for e in
                            ppdu.decode(ack(A) + b"\0", ppdu.ENC_OFDM).errors))

    def test_ht_sig_of_the_captures(self):
        m = data_frame(A, B)[6:]
        p = ppdu.decode(rxframe.htsig(7, len(m)) + m, ppdu.ENC_HT, band=2)
        self.assertTrue(p.ok, p.errors)
        self.assertEqual((p.mcs, p.bw), (7, 20))
        broken = bytearray(rxframe.htsig(7, len(m)))
        broken[4] ^= 0x10
        self.assertIn("HT-SIG CRC", ppdu.decode(bytes(broken) + m, ppdu.ENC_HT).errors)

    def test_cck(self):
        m = data_frame(A, B)[6:]
        plcp = bytes([0x0A, 0x04]) + (8 * len(m)).to_bytes(2, "little") + b"\0\0"
        p = ppdu.decode(plcp + m, ppdu.ENC_CCK)
        self.assertTrue(p.ok, p.errors)
        self.assertEqual(p.air_us, 192 + 8 * len(m))

    def test_ampdu(self):
        ms = [data_frame(A, B, seq=s)[6:] for s in (1, 2)]
        psdu = b""
        for i, m in enumerate(ms):
            n = len(m)
            d = bytes([(n & 0xF) << 4, n >> 4])
            d += bytes([ppdu.value(ppdu.delimiter_crc(ppdu.bits_of(d, 16))), ppdu.AMPDU_SIG])
            psdu += d + m + (bytes(-len(m) % 4) if i == 0 else b"")
        p = ppdu.decode(rxframe.htsig(7, len(psdu), 0x0E) + psdu, ppdu.ENC_HT)
        self.assertTrue(p.ok, p.errors)
        self.assertEqual(len(p.mpdus), 2)


class Medium(unittest.TestCase):
    def test_chanspecs(self):
        self.assertEqual(med.chanspec("36/80").center, 5210)
        self.assertEqual(med.chanspec("40/40").center, 5190)
        self.assertEqual(med.chanspec("149/40").center, 5755)
        self.assertEqual(med.chanspec("6/40l").center, 2427)

    def test_leak(self):
        c = {n: med.chanspec(f"{n}/20") for n in (1, 2, 6, 11)}
        self.assertGreater(med.leak_db(c[1], c[1]), -0.5)
        self.assertTrue(-10 < med.leak_db(c[1], c[2]) < 0)
        self.assertTrue(-40 < med.leak_db(c[1], c[6]) < -20)
        self.assertLess(med.leak_db(c[1], c[11]), -38)


class Clocks(unittest.TestCase):
    def test_idle_node_waits_for_busy_one(self):
        a = air.Air(topology("a", "b"), ["a", "b"])
        a.hello("a"), a.hello("b")
        a.advance("a", 0, 1000, 0)
        a.advance("b", 0, 1_000_000, 1_000_000)
        g = a.grants()
        self.assertIn("a", g)
        self.assertNotIn("b", g)
        a.advance("a", 1000, 2000, 1000)
        self.assertNotIn("b", a.grants())

    def test_least_promise_always_goes(self):
        a = air.Air(topology("a", "b", "c"), ["a", "b", "c"])
        for n in "abc":
            a.hello(n)
        a.advance("a", 0, 50_000, 49_000)
        a.advance("b", 0, 30_000, 29_500)
        a.advance("c", 0, 90_000, 90_000)
        self.assertIn("b", a.grants())

    def test_promise_and_frame_on_its_way_do_not_lock(self):
        a = air.Air(topology("a", "b"), ["a", "b"])
        a.hello("a"), a.hello("b")
        a.advance("b", 0, 1_000_000, 1_000_000)
        now, g = 0, {}
        while "b" not in g:
            if now == 1000:
                a.tx("a", 500, 500 + 84_000, 0x1, data_frame(B, A))
            a.advance("a", now, now + 1000, now)
            g = a.grants()
            if "a" in g:
                now += 1000
            else:
                self.assertIn("b", g)
        self.assertLess(now, 1_000_000)
        stop = int(g["b"][-1].split()[2])
        self.assertLess(stop, 1_000_000)
        self.assertTrue(g["b"][0].startswith("D "))

    def test_node_gone_holds_nobody(self):
        a = air.Air(topology("a", "b"), ["a", "b"])
        a.hello("a"), a.hello("b")
        a.advance("a", 0, 1000, 0)
        a.advance("b", 0, 1000, 0)
        a.grants()
        a.advance("a", 1000, 500_000, 1000)
        self.assertNotIn("a", a.grants())
        a.leave("b")
        self.assertIn("a", a.grants())

    def test_delivery_and_fate(self):
        a = air.Air(topology("a", "b"), ["a", "b"])
        a.hello("a"), a.hello("b")
        a.advance("a", 0, 1000, 0)
        a.advance("b", 0, 1000, 0)
        a.grants()
        a.tx("a", 500, 500 + 84_000, 0x1, data_frame(B, A))
        a.advance("a", 1000, 2000, 1000)
        a.advance("b", 1000, 200_000, 200_000)
        a.grants()
        a.advance("a", 2000, 200_000, 200_000)
        lines = a.grants()["b"]
        self.assertTrue(lines[0].startswith("D "))
        self.assertEqual(int(lines[0].split()[2]), 500 + a.L)
        self.assertEqual(lines[1].split()[2], "ok")


def run_pair(m, frames, names=("a", "b", "c")):
    """Every node steps 1 us at a time to 1 ms, the frames of the test going
    out at their times; the fates each node got."""
    a = air.Air(m, list(names), until_ns=1_000_000)
    for n in names:
        a.hello(n)
    now = dict.fromkeys(names, 0)
    fates = {n: {} for n in names}
    ids = {}
    while True:
        for n in names:
            for f_n, start, data in frames:
                if f_n == n and now[n] <= start < now[n] + 1000:
                    a.tx(n, start, None, 0x1, data)
                    ids[a.next_id] = (n, start)
            a.advance(n, now[n], now[n] + 1000, now[n])
        g = a.grants()
        if any(lines == ["E"] for lines in g.values()):
            return fates, a
        for n, lines in g.items():
            for line in lines:
                if line[0] == "C":
                    fates[n][ids[int(line.split()[1])]] = line.split()[2]
            now[n] += 1000


class Collisions(unittest.TestCase):
    def test_overlap_same_channel(self):
        fates, _ = run_pair(topology("a", "b", "c"), [("a", 10_000, data_frame(B, A)),
                                                     ("c", 12_000, data_frame(B, C))])
        self.assertEqual(fates["b"][("a", 10_000)], "fcs")

    def test_alone(self):
        fates, _ = run_pair(topology("a", "b", "c"), [("a", 10_000, data_frame(B, A))])
        self.assertEqual(fates["b"][("a", 10_000)], "ok")

    def test_far_channel_does_not_collide(self):
        m = topology("a", "b", "c", chans={"c": "11/20"})
        fates, _ = run_pair(m, [("a", 10_000, data_frame(B, A)), ("c", 12_000, data_frame(B, C))])
        self.assertEqual(fates["b"][("a", 10_000)], "ok")

    def test_loss_repeats(self):
        frames = [("a", 10_000 + 200_000 * k, data_frame(B, A, seq=k)) for k in range(4)]
        runs = [run_pair(topology("a", "b", "c", a_b={"loss": 0.5}), frames)[0]["b"]
                for _ in range(2)]
        self.assertEqual(runs[0], runs[1])
        self.assertIn("fcs", runs[0].values())


class Sources(unittest.TestCase):
    def test_neighbour_beacons(self):
        m = topology("a", "b", "n", chans={"n": "3/20"})
        a = air.Air(m, ["a", "b"], until_ns=250_000_000)
        a.source(air.Beacons("n", b"neighbour", C))
        for n in "ab":
            a.hello(n)
        now = 0
        while True:
            for n in "ab":
                a.advance(n, now, now + 1_000_000, now + 1_000_000)
            if any(v == ["E"] for v in a.grants().values()):
                break
            now += 1_000_000
        self.assertEqual(a.nodes["a"].seq, 0)
        self.assertEqual(sum(1 for (s, r, k) in a.oracle.decoded if s == "n"), 0)
        self.assertEqual(a.sources[0][1].seq, 3)

    def test_same_channel_beacons_decoded(self):
        m = topology("a", "n")
        a = air.Air(m, ["a"], until_ns=250_000_000)
        a.source(air.Beacons("n", b"neighbour", C))
        a.hello("a")
        now = 0
        while not any(v == ["E"] for v in a.grants().values()):
            a.advance("a", now, now + 1_000_000, now + 1_000_000)
            now += 1_000_000
        self.assertEqual(a.oracle.decoded[("n", "a", "mgmt")], 3)


class Oracle(unittest.TestCase):
    def test_response_timing(self):
        end = 10_000 + int(ppdu.decode(data_frame(B, A), 1).air_us * 1000)
        for late, findings in ((0, []), (5_000, ["response"])):
            at = end + air.LOOKAHEAD_NS + 10_000 + late
            fates, a = run_pair(topology("a", "b", "c"),
                                [("a", 10_000, data_frame(B, A)), ("b", at, ack(A))])
            self.assertEqual(fates["a"][("b", at)], "ok")
            self.assertEqual([k for _t, k, _n, _x in a.oracle.findings], findings)

    def test_retry_bit(self):
        frames = [("a", 10_000, data_frame(B, A, seq=3)), ("a", 300_000, data_frame(B, A, seq=3))]
        _f, a = run_pair(topology("a", "b", "c"), frames)
        self.assertEqual([k for _t, k, _n, _x in a.oracle.findings], ["retry"])

    def test_malformed_never_on_air(self):
        a = air.Air(topology("a", "b"), ["a", "b"])
        bad = bytearray(ack(A))
        bad[-1] ^= 1
        a.tx("a", 0, None, 0x1, bytes(bad))
        self.assertEqual(a.medium.frames, [])
        self.assertEqual(a.oracle.findings[0][1], "malformed")


class Socket(unittest.TestCase):
    def test_two_nodes(self):
        path = os.path.join("/tmp", f"air-test-{os.getpid()}.sock")
        a = air.Air(topology("a", "b"), ["a", "b"], until_ns=5000)
        t = threading.Thread(target=air.serve, args=(a, path), daemon=True)
        t.start()
        while not os.path.exists(path):
            pass
        got = {}

        def node(name):
            s = socket.socket(socket.AF_UNIX)
            s.connect(path)
            rx, tx = s.makefile("r"), s.makefile("w")
            tx.write(f"H {name}\n")
            tx.flush()
            look = int(rx.readline().split()[1])
            now = 0
            while True:
                tx.write(f"A {now} {now + look} {now}\n")
                tx.flush()
                line = rx.readline().split()
                if line[0] == "E":
                    got[name] = now
                    s.close()
                    return
                now += look

        ts = [threading.Thread(target=node, args=(n,)) for n in "ab"]
        for x in ts:
            x.start()
        for x in ts:
            x.join(5)
        t.join(5)
        self.assertEqual(got, {"a": 5000, "b": 5000})


if __name__ == "__main__":
    unittest.main()
