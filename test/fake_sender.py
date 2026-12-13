import hashlib, os, plistlib, socket, struct, sys, threading, time

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives.hashes import SHA512
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives import serialization

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
PORT = 7000
N = int(
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B"
    "302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE6"
    "49286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D"
    "670C354E4ABC9804F1746C08CA18217C32905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF695581718"
    "3995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7D"
    "B3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
    "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF", 16)
G = 5
NLEN = 384
RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok)))
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  " + str(detail)), flush=True)


def H(*parts):
    return hashlib.sha512(b"".join(parts)).digest()


def nb(i, pad=0):
    b = i.to_bytes((i.bit_length() + 7) // 8 or 1, "big")
    return b.rjust(pad, b"\0") if pad else b


def hkdf(key, salt, info):
    return HKDF(SHA512(), 32, salt.encode(), info.encode()).derive(key)


def tlv(*items):
    out = b""
    for t, v in items:
        if not v:
            out += bytes([t, 0])
        for i in range(0, len(v), 255):
            c = v[i:i + 255]
            out += bytes([t, len(c)]) + c
    return out


def untlv(b):
    d, i = {}, 0
    while i + 2 <= len(b):
        t, l = b[i], b[i + 1]
        d[t] = d.get(t, b"") + b[i + 2:i + 2 + l]
        i += 2 + l
    return d


def pub_raw(k):
    return k.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


class Rtsp:
    def __init__(self):
        self.s = socket.create_connection((HOST, PORT), timeout=10)
        self.cseq = 0
        self.enc = None
        self.buf = b""

    def raw(self, data):
        self.s.sendall(data)

    def request(self, method, path, body=b"", ctype="application/octet-stream", headers=()):
        self.cseq += 1
        h = f"{method} {path} RTSP/1.0\r\nCSeq: {self.cseq}\r\n"
        if body:
            h += f"Content-Type: {ctype}\r\nContent-Length: {len(body)}\r\n"
        for x in headers:
            h += x + "\r\n"
        msg = h.encode() + b"\r\n" + body
        self.s.sendall(self.enc.seal(msg) if self.enc else msg)
        return self.response()

    def fill(self):
        chunk = self.s.recv(65536)
        if not chunk:
            raise ConnectionError("closed")
        self.buf += self.enc.open(chunk) if self.enc else chunk

    def response(self):
        while b"\r\n\r\n" not in self.buf:
            self.fill()
        head, _, rest = self.buf.partition(b"\r\n\r\n")
        hdr = {}
        lines = head.decode().split("\r\n")
        for l in lines[1:]:
            k, _, v = l.partition(":")
            hdr[k.strip().lower()] = v.strip()
        n = int(hdr.get("content-length", 0))
        while len(rest) < n:
            self.fill()
            head, _, rest = self.buf.partition(b"\r\n\r\n")
        self.buf = rest[n:]
        return lines[0], hdr, rest[:n]


class Hap:
    def __init__(self, shared):
        self.w = ChaCha20Poly1305(hkdf(shared, "Control-Salt", "Control-Write-Encryption-Key"))
        self.r = ChaCha20Poly1305(hkdf(shared, "Control-Salt", "Control-Read-Encryption-Key"))
        self.wc = self.rc = 0
        self.pending = b""
        self.maxframe = 0

    def seal(self, data):
        out = b""
        for i in range(0, len(data), 1024):
            c = data[i:i + 1024]
            aad = struct.pack("<H", len(c))
            out += aad + self.w.encrypt(b"\0" * 4 + struct.pack("<Q", self.wc), c, aad)
            self.wc += 1
        return out

    def open(self, data):
        self.pending += data
        out = b""
        while len(self.pending) >= 2:
            n = struct.unpack("<H", self.pending[:2])[0]
            if len(self.pending) < n + 18:
                break
            self.maxframe = max(self.maxframe, n)
            out += self.r.decrypt(b"\0" * 4 + struct.pack("<Q", self.rc), self.pending[2:18 + n], self.pending[:2])
            self.rc += 1
            self.pending = self.pending[18 + n:]
        return out


def pair_setup(c, ident, ltsk, pin=b"3939", bad_A=False):
    _, _, b = c.request("POST", "/pair-setup", tlv((0, b"\0"), (6, b"\1")))
    m2 = untlv(b)
    if 3 not in m2:
        return None
    salt, B = m2[2], int.from_bytes(m2[3], "big")
    k = int.from_bytes(H(nb(N), nb(G, NLEN)), "big")
    x = int.from_bytes(H(salt, H(b"Pair-Setup:" + pin)), "big")
    a = int.from_bytes(os.urandom(64), "big")
    A = 0 if bad_A else pow(G, a, N)
    u = int.from_bytes(H(nb(A, NLEN), nb(B, NLEN)), "big")
    S = 0 if bad_A else pow((B - k * pow(G, x, N)) % N, a + u * x, N)
    K = H(nb(S))
    hx = bytes(p ^ q for p, q in zip(H(nb(N)), H(nb(G))))
    M1 = H(hx, H(b"Pair-Setup"), salt, nb(A), nb(B), K)
    _, _, b = c.request("POST", "/pair-setup", tlv((6, b"\3"), (3, nb(A)), (4, M1)))
    m4 = untlv(b)
    if m4.get(7) or m4.get(4) != H(nb(A), M1, K):
        return {"error": m4.get(7), "m4": m4}
    ek = hkdf(K, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info")
    ctrl_x = hkdf(K, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info")
    ltpk = pub_raw(ltsk)
    sub = tlv((1, ident), (3, ltpk), (10, ltsk.sign(ctrl_x + ident + ltpk)))
    enc = ChaCha20Poly1305(ek).encrypt(b"\0\0\0\0PS-Msg05", sub, None)
    _, _, b = c.request("POST", "/pair-setup", tlv((6, b"\5"), (5, enc)))
    m6 = untlv(b)
    if 5 not in m6:
        return {"error": m6.get(7), "m6": m6}
    inner = untlv(ChaCha20Poly1305(ek).decrypt(b"\0\0\0\0PS-Msg06", m6[5], None))
    acc_x = hkdf(K, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info")
    Ed25519PublicKey.from_public_bytes(inner[3]).verify(inner[10], acc_x + inner[1] + inner[3])
    return {"accessory_id": inner[1], "accessory_ltpk": inner[3]}


def pair_verify(c, ident, ltsk, acc_ltpk):
    eph = X25519PrivateKey.generate()
    epub = pub_raw(eph)
    _, _, b = c.request("POST", "/pair-verify", tlv((6, b"\1"), (3, epub)))
    m2 = untlv(b)
    if 3 not in m2:
        return None
    shared = eph.exchange(X25519PublicKey.from_public_bytes(m2[3]))
    key = hkdf(shared, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info")
    inner = untlv(ChaCha20Poly1305(key).decrypt(b"\0\0\0\0PV-Msg02", m2[5], None))
    Ed25519PublicKey.from_public_bytes(acc_ltpk).verify(inner[10], m2[3] + inner[1] + epub)
    sig = ltsk.sign(epub + ident + m2[3])
    enc = ChaCha20Poly1305(key).encrypt(b"\0\0\0\0PV-Msg03", tlv((1, ident), (10, sig)), None)
    _, _, b = c.request("POST", "/pair-verify", tlv((6, b"\3"), (5, enc)))
    m4 = untlv(b)
    if m4.get(6) != b"\4" or 7 in m4:
        return None
    return shared


def bplist(obj):
    return plistlib.dumps(obj, fmt=plistlib.FMT_BINARY)


def mono_raw_ns():
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)


class FakePtpMaster(threading.Thread):
    OFFSET = 5_000_000_000
    CLOCK = 0x1122334455667788

    def __init__(self):
        super().__init__(daemon=True)
        self.stop = False

    def hdr(self, mtype, length, seq, flags, ctrl):
        return struct.pack(">BBHBBHq4sQHHBb", mtype, 2, length, 0, 0, flags, 0, b"\0" * 4, self.CLOCK, 1, seq, ctrl, -3)

    def run(self):
        ev = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        seq = 0
        while not self.stop:
            ev.sendto(self.hdr(0, 44, seq, 0x0200, 0) + b"\0" * 10, (HOST, 319))
            t1 = mono_raw_ns() + self.OFFSET
            ts = struct.pack(">HIL", (t1 // 10**9) >> 32, (t1 // 10**9) & 0xFFFFFFFF, t1 % 10**9)
            ev.sendto(self.hdr(8, 44, seq, 0, 2) + ts, (HOST, 320))
            seq = (seq + 1) & 0xFFFF
            time.sleep(0.125)


class Bits:
    def __init__(self):
        self.v, self.n = 0, 0

    def put(self, val, bits):
        self.v = (self.v << bits) | (val & ((1 << bits) - 1))
        self.n += bits

    def bytes(self):
        pad = (-self.n) % 8
        return (self.v << pad).to_bytes((self.n + pad) // 8, "big")


def alac_frame(frames=352, phase=0):
    b = Bits()
    b.put(1, 3); b.put(0, 4); b.put(0, 12); b.put(0, 1); b.put(0, 2); b.put(1, 1)
    for i in range(frames):
        s = int(8000 * ((i + phase) % 100) / 100) - 4000
        b.put(s, 16); b.put(s, 16)
    b.put(7, 3)
    return b.bytes()


def rtp_packet(shk, seq, ts, payload):
    hdr = struct.pack(">BBHII", 0x80, 0x60, seq, ts, 0x12345678)
    nonce8 = os.urandom(8)
    ct = ChaCha20Poly1305(shk).encrypt(b"\0" * 4 + nonce8, payload, hdr[4:12])
    return hdr + ct + nonce8


def main():
    os.environ.setdefault("PYTHONUNBUFFERED", "1")
    ident = b"11111111-2222-3333-4444-555555555555"
    ltsk = Ed25519PrivateKey.generate()

    c = Rtsp()
    st, hdr, body = c.request("GET", "/info")
    info = plistlib.loads(body) if body.startswith(b"bplist") else {}
    check("GET /info returns a binary plist", "features" in info, body[:60])
    check("/info pk is 32 bytes", len(info.get("pk", b"")) == 32)
    check("/info pi is a valid UUID", len(info.get("pi", "")) == 36 and info.get("pi", "").count("-") == 4)

    _, _, b = c.request("POST", "/pair-verify", tlv((6, b"\1"), (3, pub_raw(X25519PrivateKey.generate()))))
    check("pair-verify M2 answered before pairing", 3 in untlv(b))

    c2 = Rtsp()
    c2.s.settimeout(3)
    try:
        r = pair_setup(c2, b"attacker", Ed25519PrivateKey.generate(), pin=b"0000", bad_A=True)
        check("SRP rejects A = 0 with a well-formed error", not r or "error" in r, r)
    except Exception as e:
        check("SRP rejects A = 0 with a well-formed error", False, repr(e))
    try:
        c4 = Rtsp()
        c4.request("GET", "/info")
        check("server survives malicious SRP input", True)
    except Exception as e:
        check("server survives malicious SRP input", False, e)

    c3 = Rtsp()
    c3.s.settimeout(3)
    try:
        r = pair_setup(c3, ident, ltsk, pin=b"1234")
        check("wrong PIN is rejected at M4 with a well-formed error", not r or "error" in r, r)
    except Exception as e:
        check("wrong PIN is rejected at M4 with a well-formed error", False, repr(e))

    r = pair_setup(c, ident, ltsk)
    check("pair-setup M1-M6 completes", r and "accessory_ltpk" in r, r)
    if not r or "accessory_ltpk" not in r:
        return
    check("M6 accessory LTPK matches /info pk", r["accessory_ltpk"] == info.get("pk"))
    c.s.close()

    c = Rtsp()
    shared = pair_verify(c, ident, ltsk, r["accessory_ltpk"])
    check("pair-verify M1-M4 completes", shared is not None)
    if not shared:
        return
    c.enc = Hap(shared)

    st, hdr, body = c.request("GET", "/info")
    check("encrypted GET /info", body.startswith(b"bplist"), st)

    c.request("SET_PARAMETER", f"rtsp://{HOST}/1", b"volume: -15.000000\r\n", "text/parameters")
    st, hdr, body = c.request("GET_PARAMETER", f"rtsp://{HOST}/1", b"volume\r\n", "text/parameters")
    check("SET_PARAMETER volume is reported back", body.startswith(b"volume: -15.0"), body)

    fm = FakePtpMaster()
    fm.start()
    peer = {"timingProtocol": "PTP", "timingPeerInfo": {"Addresses": ["127.0.0.1", "::1"], "ID": "127.0.0.1",
            "ClockID": FakePtpMaster.CLOCK, "SupportsClockPortMatchingOverride": True},
            "timingPeerList": [], "groupUUID": "0E9CA2C8-6C6E-4B42-9C59-2D1B6E1C1D10", "isMultiSelectAirPlay": True}
    st, hdr, body = c.request("SETUP", f"rtsp://{HOST}/1", bplist(peer), "application/x-apple-binary-plist")
    sres = plistlib.loads(body) if body else {}
    check("SETUP (timing) returns eventPort", "eventPort" in sres, sres)
    check("SETUP (timing) returns our timingPeerInfo", "timingPeerInfo" in sres, sres)

    ev = socket.create_connection((HOST, sres.get("eventPort", 1)), timeout=5)
    ev.close()

    st, _, _ = c.request("SETPEERS", f"rtsp://{HOST}/1", bplist(["127.0.0.1"]), "/peer-list-changed")
    check("SETPEERS ok", "200" in st)

    shk = os.urandom(32)
    stream = {"streams": [{"type": 96, "audioFormat": 0x40000, "shk": shk, "spf": 352, "ct": 2, "sr": 44100,
              "controlPort": 0, "latencyMin": 11025, "latencyMax": 88200, "audioMode": "default", "isMedia": True,
              "streamConnectionID": 1}]}
    st, hdr, body = c.request("SETUP", f"rtsp://{HOST}/1", bplist(stream), "application/x-apple-binary-plist")
    sres = plistlib.loads(body) if body else {}
    s0 = (sres.get("streams") or [{}])[0]
    check("SETUP (realtime) returns data and control ports", s0.get("dataPort") and s0.get("controlPort"), sres)

    st, _, _ = c.request("RECORD", f"rtsp://{HOST}/1")
    check("RECORD ok", "200" in st)

    time.sleep(1.5)
    if s0.get("dataPort"):
        ctl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ctl.bind(("127.0.0.1", 0))
        ctl.settimeout(0.001)
        data = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        rtp0, seq0 = 1000, 500
        due = mono_raw_ns() + FakePtpMaster.OFFSET + 400_000_000
        resends = []
        for i in range(120):
            if i % 25 == 0:
                fr = rtp0 + 352 * i
                pkt = struct.pack(">BBHIQIQ", 0x90, 0xD7, 4, fr + 11025, due + (352 * i * 10**9) // 44100, fr + 11025 + 77175, FakePtpMaster.CLOCK)
                ctl.sendto(pkt, (HOST, s0["controlPort"]))
            if i != 40:
                data.sendto(rtp_packet(shk, seq0 + i, rtp0 + 352 * i, alac_frame(phase=i)), (HOST, s0["dataPort"]))
            try:
                while True:
                    m, _ = ctl.recvfrom(64)
                    if len(m) >= 8 and m[1] == 0xD5:
                        resends.append(struct.unpack(">HH", m[4:8]))
                        f, n = resends[-1]
                        for q in range(f, f + n):
                            j = q - seq0
                            ctl.sendto(b"\x80\xd6\x00\x00" + rtp_packet(shk, q, rtp0 + 352 * j, alac_frame(phase=j)),
                                       (HOST, s0["controlPort"]))
            except socket.timeout:
                pass
            time.sleep(352 / 44100 * 0.9)
        check("lost packet 540 triggers a 0xD5 resend request", (seq0 + 40, 1) in resends, resends)

    anchor = {"rate": 1, "rtpTime": 1000, "networkTimeSecs": 100, "networkTimeFrac": 0,
              "networkTimeTimelineID": FakePtpMaster.CLOCK, "networkTimeFlags": 0}
    st, _, _ = c.request("SETRATEANCHORTIME", f"rtsp://{HOST}/1", bplist(anchor), "application/x-apple-binary-plist")
    check("SETRATEANCHORTIME ok", "200" in st)
    st, _, _ = c.request("FLUSHBUFFERED", f"rtsp://{HOST}/1", bplist({"flushUntilSeq": 700, "flushUntilTS": 1234567}),
                         "application/x-apple-binary-plist")
    check("FLUSHBUFFERED ok", "200" in st)
    st, hdr, body = c.request("GET_PARAMETER", f"rtsp://{HOST}/1", b"volume\r\n", "text/parameters")
    check("GET_PARAMETER volume", b"volume" in body, body)

    if not os.environ.get("SKIP_CRASH"):
        st, _, _ = c.request("FLUSHBUFFERED", f"rtsp://{HOST}/1")
        check("body-less FLUSHBUFFERED does not crash", "200" in st)
        st, _, _ = c.request("SETRATEANCHORTIME", f"rtsp://{HOST}/1", b"\x00" * 5, "application/x-apple-binary-plist")
        check("garbage plist body does not crash", "200" in st or "400" in st)

    t0 = time.time()
    st, _, _ = c.request("TEARDOWN", f"rtsp://{HOST}/1", bplist({"streams": [{"type": 96, "streamID": s0.get("streamID", 1)}]}),
                         "application/x-apple-binary-plist")
    check("TEARDOWN of realtime stream ok", "200" in st)
    check("TEARDOWN answers in under 0.5 s", time.time() - t0 < 0.5, f"{time.time() - t0:.2f}s")
    check("all encrypted frames <= 1024 bytes", c.enc.maxframe <= 1024, c.enc.maxframe)

    big = {"streams": [{"type": 103, "audioFormat": 0x1000000 >> 2, "shk": shk, "spf": 1024, "ct": 4, "sr": 44100}]}
    st, hdr, body = c.request("SETUP", f"rtsp://{HOST}/1", bplist(big), "application/x-apple-binary-plist")
    sres = plistlib.loads(body) if body else {}
    s1 = (sres.get("streams") or [{}])[0]
    check("SETUP (buffered) returns a TCP data port", s1.get("dataPort"), sres)
    if s1.get("dataPort"):
        d = socket.create_connection((HOST, s1["dataPort"]), timeout=5)
        d.close()
    st, _, _ = c.request("TEARDOWN", f"rtsp://{HOST}/1", bplist({"streams": [{"type": 103, "streamID": s1.get("streamID", 2)}]}),
                         "application/x-apple-binary-plist")
    check("TEARDOWN of buffered stream ok", "200" in st)

    for i in range(12):
        st, hdr, body = c.request("SETUP", f"rtsp://{HOST}/1", bplist(stream), "application/x-apple-binary-plist")
        sid = (plistlib.loads(body).get("streams") or [{}])[0].get("streamID") if body else None
        c.request("TEARDOWN", f"rtsp://{HOST}/1", bplist({"streams": [{"type": 96, "streamID": sid}]}),
                  "application/x-apple-binary-plist")
    st, hdr, body = c.request("GET", "/info")
    check("12 realtime SETUP/TEARDOWN cycles: server still alive", body.startswith(b"bplist"), st)

    st, _, _ = c.request("TEARDOWN", f"rtsp://{HOST}/1")
    fm.stop = True
    c.s.close()

    pv = Rtsp()
    check("pair-verify works on a fresh connection", pair_verify(pv, ident, ltsk, r["accessory_ltpk"]) is not None)
    pv.s.close()

    for _ in range(3):
        try:
            s = socket.create_connection((HOST, PORT), timeout=2)
            s.sendall(b"POST /fp-setup RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 3\r\n\r\nFPL")
            s.recv(100)
            s.close()
        except Exception:
            pass
    time.sleep(0.3)
    try:
        s = Rtsp()
        _, _, b = s.request("GET", "/info")
        check("short /fp-setup body does not crash the server", b.startswith(b"bplist"))
    except Exception as e:
        check("short /fp-setup body does not crash the server", False, e)


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        check("harness ran to completion", False, repr(e))
    passed = sum(ok for _, ok in RESULTS)
    print(f"\n{passed}/{len(RESULTS)} checks passed")
    sys.exit(0 if passed == len(RESULTS) else 1)
