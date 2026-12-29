#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A host on the gateway's LAN, over QEMU's socket network backend.

    lan.py PORT [--mac MAC] [--wait SECONDS] [--dhcp] [--arp IP]
           [--ping IP] [--pcap FILE] [--timeout SECONDS]

QEMU connects to PORT (`-nic socket,connect=127.0.0.1:PORT`) and the two
exchange ethernet frames, each behind its length in a big-endian word. The
steps run in the order above and each prints a line; the exit status is 1
if one of them does not finish within --timeout (20 s by default).

--wait holds the steps back until the gateway's first frame, which is
minutes after power-on; the gateway's other traffic is ignored throughout,
but a request for our own address is answered as a host on the LAN would.
--dhcp takes a lease from the gateway's server and uses it for what
follows; without it --arp and --ping go out from 192.168.1.64.
"""
import argparse
import os
import random
import socket
import struct
import sys
import time

BROADCAST = b'\xff' * 6
ETH_IP = 0x0800
ETH_ARP = 0x0806
STATIC = '192.168.1.64'


def checksum(data):
    if len(data) % 2:
        data += b'\0'
    total = sum(struct.unpack('>%dH' % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


def ip4(text):
    return socket.inet_aton(text)


class Lan:
    """The frames to and from QEMU, and the little of IPv4 the steps need."""

    def __init__(self, port, mac, pcap=None, timeout=20):
        self.mac = mac
        self.timeout = timeout
        self.ip = bytes(4)
        self.server = None
        listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listen.bind(('127.0.0.1', port))
        listen.listen(1)
        print('lan: waiting for QEMU on port %d' % port, flush=True)
        self.sock, _ = listen.accept()
        listen.close()
        self.pcap = open(pcap, 'wb') if pcap else None
        if self.pcap:
            self.pcap.write(struct.pack('<IHHiIII', 0xa1b2c3d4, 2, 4, 0, 0,
                                        65535, 1))
        self.rest = b''

    def dump(self, frame):
        if self.pcap:
            now = time.time()
            self.pcap.write(struct.pack('<IIII', int(now),
                                        int(now % 1 * 1000000), len(frame),
                                        len(frame)))
            self.pcap.write(frame)
            self.pcap.flush()

    def send(self, dst, proto, payload):
        frame = dst + self.mac + struct.pack('>H', proto) + payload
        frame += bytes(max(0, 60 - len(frame)))
        self.dump(frame)
        self.sock.sendall(struct.pack('>I', len(frame)) + frame)

    def answer_arp(self, frame):
        """A request for our address is answered, as a host on the LAN."""
        if (struct.unpack('>H', frame[12:14])[0] != ETH_ARP or
                frame[20:22] != b'\x00\x01' or frame[38:42] != self.ip or
                self.ip == bytes(4)):
            return False
        reply = struct.pack('>HHBBH', 1, ETH_IP, 6, 4, 2)
        reply += self.mac + self.ip + frame[22:28] + frame[28:32]
        self.send(frame[22:28], ETH_ARP, reply)
        return True

    def frames(self, deadline):
        """Every frame until the deadline, the ones we sent left out."""
        while True:
            while len(self.rest) >= 4:
                size, = struct.unpack('>I', self.rest[:4])
                if len(self.rest) < 4 + size:
                    break
                frame, self.rest = self.rest[4:4 + size], self.rest[4 + size:]
                self.dump(frame)
                if frame[6:12] != self.mac and not self.answer_arp(frame):
                    yield frame
            left = deadline - time.time()
            if left <= 0:
                return
            self.sock.settimeout(left)
            try:
                more = self.sock.recv(65536)
            except socket.timeout:
                return
            if not more:
                raise SystemExit('lan: QEMU closed the connection')
            self.rest += more

    def udp(self, dst, dst_ip, sport, dport, payload, src_ip=None):
        udp = struct.pack('>HHHH', sport, dport, 8 + len(payload), 0) + payload
        ip = struct.pack('>BBHHHBBH', 0x45, 0, 20 + len(udp),
                         random.getrandbits(16), 0, 64, 17, 0)
        ip += (self.ip if src_ip is None else src_ip) + dst_ip
        ip = ip[:10] + struct.pack('>H', checksum(ip)) + ip[12:]
        self.send(dst, ETH_IP, ip + udp)

    def icmp(self, dst, dst_ip, ident, seq):
        echo = struct.pack('>BBHHH', 8, 0, 0, ident, seq) + b'reverbd' * 4
        echo = echo[:2] + struct.pack('>H', checksum(echo)) + echo[4:]
        ip = struct.pack('>BBHHHBBH', 0x45, 0, 20 + len(echo),
                         random.getrandbits(16), 0, 64, 1, 0)
        ip += self.ip + dst_ip
        ip = ip[:10] + struct.pack('>H', checksum(ip)) + ip[12:]
        self.send(dst, ETH_IP, ip + echo)


def dhcp_options(payload):
    options, i = {}, 240
    while i < len(payload) and payload[i] != 255:
        if payload[i] == 0:
            i += 1
            continue
        options[payload[i]] = payload[i + 2:i + 2 + payload[i + 1]]
        i += 2 + payload[i + 1]
    return options


def dhcp_message(lan, xid, kind, options=b''):
    """A client's message, from 0.0.0.0 to the broadcast address."""
    body = struct.pack('>BBBBIHH', 1, 1, 6, 0, xid, 0, 0x8000)
    body += b'\0' * 4 + b'\0' * 12 + lan.mac + b'\0' * 10
    body += b'\0' * 192 + b'\x63\x82\x53\x63'
    body += bytes([53, 1, kind]) + options + b'\xff'
    lan.udp(BROADCAST, b'\xff\xff\xff\xff', 68, 67, body, bytes(4))


def dhcp(lan):
    """DISCOVER, REQUEST, and the lease the gateway's server gives."""
    xid = random.getrandbits(32)
    for kind, wanted in ((1, 2), (3, 5)):
        options = b''
        if kind == 3:
            options = bytes([50, 4]) + lan.ip + bytes([54, 4]) + lan.server
        dhcp_message(lan, xid, kind, options)
        deadline = time.time() + lan.timeout
        for frame in lan.frames(deadline):
            if (struct.unpack('>H', frame[12:14])[0] != ETH_IP or
                    frame[23] != 17 or frame[36:38] != b'\x00\x44'):
                continue
            payload = frame[42:]
            if struct.unpack('>I', payload[4:8])[0] != xid:
                continue
            options = dhcp_options(payload)
            if options.get(53) != bytes([wanted]):
                continue
            lan.ip = payload[16:20]
            lan.server = options.get(54, payload[20:24])
            lan.gateway = frame[6:12]
            break
        else:
            return False
        print('LAN dhcp %s from %s' %
              ('offer' if wanted == 2 else 'ack',
               socket.inet_ntoa(lan.server)), flush=True)
    print('LAN lease %s' % socket.inet_ntoa(lan.ip), flush=True)
    return True


def arp(lan, target):
    """Who has the gateway, and the address it answers with."""
    want = ip4(target)
    request = struct.pack('>HHBBH', 1, ETH_IP, 6, 4, 1)
    request += lan.mac + lan.ip + bytes(6) + want
    lan.send(BROADCAST, ETH_ARP, request)
    for frame in lan.frames(time.time() + lan.timeout):
        if (struct.unpack('>H', frame[12:14])[0] == ETH_ARP and
                frame[20:22] == b'\x00\x02' and frame[28:32] == want):
            lan.gateway = frame[22:28]
            print('LAN arp %s is at %s' %
                  (target, ':'.join('%02x' % b for b in lan.gateway)),
                  flush=True)
            return True
    return False


def ping(lan, target, count=4):
    """Echo requests to the gateway, and the replies that come back."""
    want = ip4(target)
    ident = random.getrandbits(16)
    seen = 0
    for seq in range(count):
        lan.icmp(lan.gateway, want, ident, seq)
        for frame in lan.frames(time.time() + lan.timeout):
            if (struct.unpack('>H', frame[12:14])[0] == ETH_IP and
                    frame[23] == 1 and frame[26:30] == want and
                    frame[34] == 0 and frame[38:40] ==
                    struct.pack('>H', ident)):
                seen += 1
                break
    print('LAN echo replies to %d of %d' % (seen, count), flush=True)
    return seen == count


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('port', type=int)
    ap.add_argument('--mac', default='02:00:00:aa:bb:cc')
    ap.add_argument('--wait', type=float, default=0)
    ap.add_argument('--dhcp', action='store_true')
    ap.add_argument('--arp')
    ap.add_argument('--ping')
    ap.add_argument('--pcap')
    ap.add_argument('--timeout', type=float, default=20)
    args = ap.parse_args()

    mac = bytes(int(b, 16) for b in args.mac.split(':'))
    lan = Lan(args.port, mac, args.pcap, args.timeout)
    lan.gateway = BROADCAST
    if not args.dhcp:
        lan.ip = ip4(STATIC)
    if args.wait:
        for frame in lan.frames(time.time() + args.wait):
            print('LAN the gateway is on the air', flush=True)
            break
        else:
            print('LAN nothing from the gateway in %gs' % args.wait,
                  flush=True)
            return 1
    ok = True
    if args.dhcp:
        ok = dhcp(lan) and ok
    if args.arp:
        ok = arp(lan, args.arp) and ok
    if args.ping:
        if lan.gateway == BROADCAST:
            ok = arp(lan, args.ping) and ok
        ok = ping(lan, args.ping) and ok
    if not (args.dhcp or args.arp or args.ping):
        for frame in lan.frames(time.time() + args.timeout):
            print('LAN frame %s' % frame[:32].hex(), flush=True)
    print('LAN over, %s' % ('all answered' if ok else 'something did not'),
          flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
