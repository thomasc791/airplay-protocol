#!/usr/bin/env python3
"""Fake AirPlay PTP master for loopback testing of the receiver's PTP slave.

The master clock runs exactly OFFSET seconds ahead of the receiver's
CLOCK_MONOTONIC_RAW, so a correct slave reports offset = -OFFSET.

  --delay MS    simulated one-way path delay (one-way estimate is off by this,
                two-way estimate should cancel it)
  --jitter MS   extra random positive delay per packet (filter should hide it)
  --answer      answer Delay_Req with Delay_Resp (two-way mode)
  --drop P      drop this fraction of Follow_Ups
  --ip ADDR     address the master sends from (default 127.0.0.2, so the
                receiver's Delay_Req to it doesn't loop back to itself)
"""
import argparse, random, select, socket, struct, time

ap = argparse.ArgumentParser()
ap.add_argument("--offset", type=float, default=5.0)
ap.add_argument("--delay", type=float, default=0.0)
ap.add_argument("--jitter", type=float, default=0.0)
ap.add_argument("--answer", action="store_true")
ap.add_argument("--drop", type=float, default=0.0)
ap.add_argument("--seconds", type=float, default=8.0)
ap.add_argument("--ip", default="127.0.0.2")
ap.add_argument("--seq", type=int, default=0, help="first sequenceId (test wrap)")
ap.add_argument("--to", default="127.0.0.1")
ap.add_argument("--clock", type=lambda s: int(s, 0), default=0x1122334455667788)
a = ap.parse_args()

OFF = int(a.offset * 1e9)
def master_now(): return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW) + OFF

def hdr(mtype, length, seq, ctrl, flags=0x0200):
    return struct.pack(">BBHBBHq4sQHHBb", 0x10 | mtype, 2, length, 0, 0, flags, 0,
                       b"\0" * 4, a.clock, 1, seq, ctrl, -3)

def ts(ns):
    s, n = divmod(ns, 1_000_000_000)
    return struct.pack(">HII", s >> 32, s & 0xFFFFFFFF, n)

def sock(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((a.ip, port))
    return s

ev, gen = sock(319), sock(320)
end, seq, nxt = time.time() + a.seconds, a.seq, 0.0
announce = hdr(0xB, 64, 0, 5, 0) + ts(0) + bytes(9) + struct.pack(">Q", a.clock) + bytes(3)

while time.time() < end:
    now = time.time()
    if now >= nxt:
        nxt = now + 0.125
        d = a.delay + random.uniform(0, a.jitter)
        t1 = master_now() - int(d * 1e6)   # pretend the Sync left d ms ago
        ev.sendto(hdr(0x0, 44, seq, 0) + ts(0), (a.to, 319))
        if random.random() >= a.drop:
            gen.sendto(hdr(0x8, 44, seq, 2) + ts(t1), (a.to, 320))
        if seq % 8 == 0:
            gen.sendto(announce, (a.to, 320))
        seq = (seq + 1) & 0xFFFF
    r, _, _ = select.select([ev], [], [], max(0, nxt - time.time()))
    if r:
        pkt, src = ev.recvfrom(2048)
        if a.answer and len(pkt) >= 44 and pkt[0] & 0x0F == 0x1:
            d = a.delay + random.uniform(0, a.jitter)
            t4 = master_now() + int(d * 1e6)   # arrived d ms after it was sent
            rseq = struct.unpack(">H", pkt[30:32])[0]
            body = ts(t4) + pkt[20:30]          # requestingPortIdentity
            gen.sendto(hdr(0x9, 54, rseq, 3, 0) + body, (src[0], 320))
