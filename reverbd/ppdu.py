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
"""A PPDU as a chip hands it to its PHY (txe.py's `sent`): the six PLCP bytes
b43 and wl write, then the PSDU, with the encoding of the PHY control word
(b43's B43_TXH_PHY_ENC: 0 CCK, 1 OFDM, 2 HT; None where it is not known, as
on corerev 40+). decode() checks it against 802.11-2016 on its own, without
the model's air times, and gives what the medium needs: the rate, the
bandwidth, the air time and the SNR the rate needs.

    OFDM  RATE (bits 3:0), bit 4 reserved, LENGTH (bits 16:5) the PSDU's
    CCK   SIGNAL, SERVICE (bit 2 locked clocks, bit 7 length extension),
          LENGTH in microseconds
    HT    HT-SIG1 (MCS, CBW 20/40, HT length), HT-SIG2's first byte, its
          CRC-8 and tail

An HT PSDU with the aggregation bit is an A-MPDU: its delimiters (length,
CRC-8, signature 0x4E) give the MPDUs. Each MPDU has its FCS checked, and
its frame control and length against its type.
"""

import math
import zlib
from dataclasses import dataclass, field

ENC_CCK, ENC_OFDM, ENC_HT = 0, 1, 2
PLCP_LEN = 6
OFDM_MBPS = {0xB: 6, 0xF: 9, 0xA: 12, 0xE: 18, 0x9: 24, 0xD: 36, 0x8: 48, 0xC: 54}
CCK_MBPS = {0x0A: 1, 0x14: 2, 0x37: 5.5, 0x6E: 11}
HT_NDBPS = {20: (26, 52, 78, 104, 156, 208, 234, 260),
            40: (54, 108, 162, 216, 324, 432, 486, 540)}
HT_LTF = {1: 1, 2: 2, 3: 4, 4: 4}
SIGNAL_EXT_US = 6           # ERP-OFDM and HT in the 2.4 GHz band
# Minimum input sensitivity, dBm (Tables 17-18, 19-23, 16.3.8.2): the
# standard's reference receiver, noise figure 10 dB and 5 dB of margin.
SENS_OFDM = {6: -82, 9: -81, 12: -79, 18: -77, 24: -74, 36: -70, 48: -66, 54: -65}
SENS_CCK = {1: -80, 2: -79, 5.5: -77, 11: -76}
SENS_HT20 = (-82, -79, -77, -74, -70, -66, -65, -64)
REF_NF_DB = 10
AMPDU_SIG = 0x4E

FC_TYPE_MGMT, FC_TYPE_CTL, FC_TYPE_DATA = 0, 1, 2
CTL_LEN = {0xB: 20, 0xC: 14, 0xD: 14, 0xA: 20, 0x8: 24, 0x9: 24}     # RTS CTS ACK PS-Poll BAR BA (min)


@dataclass
class Ppdu:
    enc: int
    mbps: float = None
    mcs: int = None
    bw: int = 20
    sgi: bool = False
    preamble_us: float = None
    air_us: float = None
    mpdus: list = field(default_factory=list)
    errors: list = field(default_factory=list)

    @property
    def ok(self):
        return not self.errors

    @property
    def name(self):
        if self.enc == ENC_HT:
            return f"HT{self.bw} MCS {self.mcs}"
        return f"{'CCK' if self.enc == ENC_CCK else 'OFDM'} {self.mbps:g}"

    def snr_db(self):
        """The SNR the rate needs: the standard's sensitivity over the noise
        of its reference receiver."""
        if self.enc == ENC_HT:
            sens = SENS_HT20[self.mcs % 8] + 3 * math.log2(self.bw // 20)
        else:
            sens = (SENS_CCK if self.enc == ENC_CCK else SENS_OFDM)[self.mbps]
        return sens - noise_dbm(self.bw, REF_NF_DB)


def noise_dbm(bw_mhz, nf_db):
    return -174 + 10 * math.log10(bw_mhz * 1e6) + nf_db


def htsig_crc(bits):
    """HT-SIG's CRC-8 (x^8 + x^2 + x + 1, ones in, complemented out), its
    first bit first."""
    c = [1] * 8
    for b in bits:
        fb = b ^ c[7]
        c = [fb, c[0] ^ fb, c[1] ^ fb] + c[2:7]
    return [1 - x for x in reversed(c)]


def delimiter_crc(bits):
    """An A-MPDU delimiter's CRC-8 over its first 16 bits, the same
    polynomial."""
    return htsig_crc(bits)


def bits_of(data, n):
    return [(data[i // 8] >> (i % 8)) & 1 for i in range(n)]


def value(bits):
    return sum(b << i for i, b in enumerate(bits))


def check_mpdu(mpdu, errors, where=""):
    if len(mpdu) < 14:
        errors.append(f"{where}MPDU of {len(mpdu)} bytes")
        return
    if zlib.crc32(mpdu[:-4]) != int.from_bytes(mpdu[-4:], "little"):
        errors.append(f"{where}FCS")
    fc = mpdu[0] | mpdu[1] << 8
    ver, ftype, sub = fc & 3, fc >> 2 & 3, fc >> 4 & 0xF
    if ver:
        errors.append(f"{where}protocol version {ver}")
    if ftype == 3:
        errors.append(f"{where}frame type 3")
    elif ftype == FC_TYPE_CTL:
        need = CTL_LEN.get(sub)
        if need is None:
            errors.append(f"{where}control subtype {sub:#x}")
        elif len(mpdu) < need or (sub not in (0x8, 0x9) and len(mpdu) != need):
            errors.append(f"{where}control subtype {sub:#x} of {len(mpdu)} bytes")
    elif len(mpdu) < 28:
        errors.append(f"{where}{'management' if ftype == FC_TYPE_MGMT else 'data'} frame of "
                      f"{len(mpdu)} bytes")


def ampdu(psdu, errors):
    """The MPDUs of an A-MPDU, its delimiters checked."""
    out, i = [], 0
    while i + 4 <= len(psdu):
        d = psdu[i:i + 4]
        if d[3] != AMPDU_SIG or value(delimiter_crc(bits_of(d, 16))) != d[2]:
            errors.append(f"A-MPDU delimiter at {i}")
            return out
        n = (d[0] >> 4 | d[1] << 4) & 0xFFF
        i += 4
        if n:
            out.append(psdu[i:i + n])
        i += -(-n // 4) * 4
    return out


def air_ofdm(mbps, length, band):
    return 20 + 4 * -(-(22 + 8 * length) // (4 * mbps)) + (SIGNAL_EXT_US if band == 2 else 0)


def air_ht(mcs, bw, sgi, length, band):
    nss = mcs // 8 + 1
    nsym = -(-(22 + 8 * length) // (HT_NDBPS[bw][mcs % 8] * nss))
    data = 4 * -(-(36 * nsym) // 40) if sgi else 4 * nsym
    return 20 + 8 + 4 + 4 * HT_LTF[nss] + data + (SIGNAL_EXT_US if band == 2 else 0)


def decode(data, enc, band=2, short_preamble=False):
    """The PPDU of data, as a chip hands it to the PHY; enc None gives one
    whose rate and air time are not known and whose bytes after the PLCP
    are taken as one MPDU."""
    p = Ppdu(enc)
    if len(data) <= PLCP_LEN:
        p.errors.append(f"{len(data)} bytes")
        return p
    plcp, psdu = data[:PLCP_LEN], data[PLCP_LEN:]
    if enc == ENC_OFDM:
        word = int.from_bytes(plcp[:4], "little")
        p.mbps = OFDM_MBPS.get(word & 0xF)
        if p.mbps is None:
            p.errors.append(f"OFDM rate {word & 0xF:#x}")
        if word & 0x10:
            p.errors.append("OFDM reserved bit")
        if (word >> 5 & 0xFFF) != len(psdu):
            p.errors.append(f"OFDM length {word >> 5 & 0xFFF}, PSDU {len(psdu)}")
        if p.mbps:
            p.preamble_us, p.air_us = 20, air_ofdm(p.mbps, len(psdu), band)
    elif enc == ENC_CCK:
        p.mbps = CCK_MBPS.get(plcp[0])
        service, us = plcp[1], plcp[2] | plcp[3] << 8
        if p.mbps is None:
            p.errors.append(f"CCK signal {plcp[0]:#x}")
        else:
            octets = math.floor(us * p.mbps / 8) - (1 if p.mbps == 11 and service & 0x80 else 0)
            if us != math.ceil(8 * len(psdu) / p.mbps) or octets != len(psdu):
                p.errors.append(f"CCK length {us} us, service {service:#x}, PSDU {len(psdu)}")
            p.preamble_us = 96 if short_preamble else 192
            p.air_us = p.preamble_us + us
        if service & 0x7B:
            p.errors.append(f"CCK service {service:#x}")
    elif enc == ENC_HT:
        bits = bits_of(plcp, 48)
        p.mcs, p.bw = value(bits[0:7]), 40 if bits[7] else 20
        length, sig2 = value(bits[8:24]), plcp[3]
        p.sgi = bool(sig2 & 0x80)
        if value(htsig_crc(bits[:34])) != value(bits[34:42]):
            p.errors.append("HT-SIG CRC")
        if any(bits[42:48]):
            p.errors.append("HT-SIG tail")
        if p.mcs > 31:
            p.errors.append(f"MCS {p.mcs}")
        if length != len(psdu):
            p.errors.append(f"HT length {length}, PSDU {len(psdu)}")
        if not p.errors:
            p.preamble_us = 20 + 8 + 4 + 4 * HT_LTF[p.mcs // 8 + 1]
            p.air_us = air_ht(p.mcs, p.bw, p.sgi, len(psdu), band)
        if sig2 & 0x08:
            p.mpdus = ampdu(psdu, p.errors)
    elif enc is not None:
        p.errors.append(f"encoding {enc}")
    if not p.mpdus:
        p.mpdus = [psdu]
    for i, m in enumerate(p.mpdus):
        check_mpdu(m, p.errors, f"MPDU {i}: " if len(p.mpdus) > 1 else "")
    return p


def plcp_ofdm(psdu, mbps=6):
    code = next(k for k, v in OFDM_MBPS.items() if v == mbps)
    return (code | len(psdu) << 5).to_bytes(4, "little") + b"\0\0"


def fcs(mpdu):
    return mpdu + zlib.crc32(mpdu).to_bytes(4, "little")
