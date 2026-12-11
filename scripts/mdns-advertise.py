#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
"""Advertise a Spotify Connect device that lives behind NAT (the FreeBSD test VM)
on the LAN, pointing at a port forwarded on this host. Test tool only.

  python3 -I scripts/mdns-advertise.py --ip 192.0.2.20 --port 51797 --name slxvm
Answers _spotify-connect._tcp PTR/SRV/TXT/A queries and re-announces every 10 s.
Stdlib only; Ctrl-C (or kill) stops it.
"""
import argparse
import socket
import struct
import time

GROUP, PORT = "224.0.0.251", 5353
SERVICE = "_spotify-connect._tcp.local"


def enc(name):
    return b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\0"


def rr(name, rtype, rdata, ttl=120, cache_flush=False):
    cls = 0x8001 if cache_flush else 0x0001
    return enc(name) + struct.pack(">HHIH", rtype, cls, ttl, len(rdata)) + rdata


def build(a):
    inst = f"{a.name}.{SERVICE}"
    host = f"{a.name}.local"
    txt = b"".join(bytes([len(t)]) + t for t in (b"CPath=/zc", b"VERSION=1.0", b"Stack=SP"))
    answers = [
        rr(SERVICE, 12, enc(inst)),
        rr(inst, 33, struct.pack(">HHH", 0, 0, a.port) + enc(host), cache_flush=True),
        rr(inst, 16, txt, cache_flush=True),
        rr(host, 1, socket.inet_aton(a.ip), cache_flush=True),
    ]
    return struct.pack(">HHHHHH", 0, 0x8400, 0, len(answers), 0, 0) + b"".join(answers)


def asks_for_us(d, a):
    want = (SERVICE.lower(), f"{a.name}.{SERVICE}".lower(), f"{a.name}.local".lower())
    try:
        qd = struct.unpack(">H", d[4:6])[0]
        o = 12
        for _ in range(qd):
            labels = []
            while d[o]:
                if d[o] & 0xC0:
                    o += 1
                    break
                labels.append(d[o + 1 : o + 1 + d[o]].decode(errors="replace"))
                o += 1 + d[o]
            o += 5
            if ".".join(labels).lower() in want:
                return True
    except (IndexError, struct.error):
        pass
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ip", required=True)
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--name", default="slxvm")
    a = ap.parse_args()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, "SO_REUSEPORT"):
        try:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        except OSError:
            pass
    s.bind(("", PORT))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(GROUP) + socket.inet_aton(a.ip))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(a.ip))
    s.settimeout(1.0)
    pkt = build(a)
    last = 0.0
    print(f"advertising {a.name} -> {a.ip}:{a.port}", flush=True)
    while True:
        if time.time() - last > 10:
            s.sendto(pkt, (GROUP, PORT))
            last = time.time()
        try:
            d, src = s.recvfrom(9000)
        except socket.timeout:
            continue
        if len(d) > 12 and not (d[2] & 0x80) and asks_for_us(d, a):
            s.sendto(pkt, (GROUP, PORT))
            if src[1] != PORT:  # legacy unicast query: answer directly too
                s.sendto(pkt, src)


if __name__ == "__main__":
    main()
