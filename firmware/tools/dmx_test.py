#!/usr/bin/env python3
"""Bench test of the node's DMX/RDM interface (docs/DMX_RDM_INTERFACE.md v0.2) over Art-Net.
Never arms. If port 6454 is taken on this PC, run it with sudo (replies are read from a raw socket). Usage: python3 firmware/tools/dmx_test.py <node-ip> [universe=100] [start address=1]"""
import socket, struct, sys, time

IP = sys.argv[1]
UNI = int(sys.argv[2]) if len(sys.argv) > 2 else 100
ADDR = int(sys.argv[3]) if len(sys.argv) > 3 else 1
CTRL_UID = bytes([0x7F, 0xF0, 0xCA, 0xFE, 0x00, 0x01])

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
raw = None
try:
    s.bind(("", 6454))
    s.settimeout(0.5)
except OSError:
    # port 6454 taken (e.g. luxdmx-link): send from any port, read the node's replies (always to port 6454) from a
    # raw socket instead -- needs root
    raw = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_UDP)
    raw.settimeout(0.5)
    print("     port 6454 busy: reading replies with a raw socket")

def art(op, body):
    return b"Art-Net\0" + struct.pack("<H", op) + body

def dmx_frame(data, seq=[0]):
    seq[0] = (seq[0] + 1) % 256 or 1
    d = bytes(data) + bytes((-len(data)) % 2)
    return art(0x5000, struct.pack(">H", 14) + bytes([seq[0], 0, UNI & 0xFF, (UNI >> 8) & 0x7F]) + struct.pack(">H", len(d)) + d)

def recv(op, t=1.0):
    end = time.time() + t
    while time.time() < end:
        try:
            if raw:
                pk, a = raw.recvfrom(2000)
                ihl = (pk[0] & 15) * 4
                if struct.unpack(">H", pk[ihl + 2:ihl + 4])[0] != 6454:
                    continue
                b = pk[ihl + 8:]
            else:
                b, a = s.recvfrom(1500)
        except socket.timeout:
            continue
        if a[0] == IP and b[:8] == b"Art-Net\0" and struct.unpack("<H", b[8:10])[0] == op:
            return b
    return None

tn = [0]
def rdm(uid, cc, pid, pd=b""):
    tn[0] = (tn[0] + 1) % 256
    m = bytes([0xCC, 0x01, 24 + len(pd)]) + uid + CTRL_UID + bytes([tn[0], 1, 0, 0, 0, cc]) + struct.pack(">H", pid) + bytes([len(pd)]) + pd
    m += struct.pack(">H", sum(m) & 0xFFFF)
    body = struct.pack(">H", 14) + bytes([1, 0]) + bytes(7) + bytes([(UNI >> 8) & 0x7F, 0, UNI & 0xFF]) + m[1:]
    s.sendto(art(0x8300, body), (IP, 6454))
    r = recv(0x8300)
    if not r:
        return None
    p = bytes([0xCC]) + r[24:]
    ln = p[2]
    assert struct.unpack(">H", p[ln:ln + 2])[0] == sum(p[:ln]) & 0xFFFF, "checksum"
    return p[16], struct.unpack(">H", p[21:23])[0], p[24:24 + p[23]]

ok = True
def check(name, cond, info=""):
    global ok
    ok &= bool(cond)
    print(("PASS " if cond else "FAIL ") + name + (f"  ({info})" if info else ""))

# 1. ArtPoll
s.sendto(art(0x2000, struct.pack(">H", 14) + bytes([0, 0])), (IP, 6454))
r = recv(0x2100)
check("ArtPollReply", r is not None, r[26:44].split(b"\0")[0].decode() if r else "")
if r:
    check("Status1 RDM capable", r[23] & 0x02)
    check("port address", ((r[18] << 8) | (r[19] << 4) | r[190]) == UNI, f"{(r[18] << 8) | (r[19] << 4) | r[190]}")

# 2. TOD
s.sendto(art(0x8000, struct.pack(">H", 14) + bytes(2) + bytes(7) + bytes([(UNI >> 8) & 0x7F, 0, 1, UNI & 0xFF])), (IP, 6454))
r = recv(0x8100)
uids = [r[28 + 6 * i:34 + 6 * i] for i in range(r[27])] if r else []
check("ArtTodData", r is not None and uids, " ".join(u.hex() for u in uids))
if not uids:
    sys.exit(1)
uid = uids[0]

# 3. RDM GETs
r = rdm(uid, 0x20, 0x0060)
check("DEVICE_INFO", r and r[0] == 0 and len(r[2]) == 19, r and r[2].hex())
if r and r[0] == 0:
    di = r[2]
    check("model 0x0001, footprint 26, 28 sensors", struct.unpack(">H", di[2:4])[0] == 1 and struct.unpack(">H", di[10:12])[0] == 26 and di[18] == 28)
    ADDR = struct.unpack(">H", di[14:16])[0]
    print("     start address", ADDR)
for pid, name in ((0x0081, "MANUFACTURER_LABEL"), (0x0080, "DEVICE_MODEL_DESCRIPTION"), (0x0082, "DEVICE_LABEL"), (0x00C0, "SOFTWARE_VERSION_LABEL")):
    r = rdm(uid, 0x20, pid)
    check(name, r and r[0] == 0, r and r[2].decode(errors="replace"))
r = rdm(uid, 0x20, 0x0200, bytes([4]))
check("SENSOR_DEFINITION J1", r and r[0] == 0, r and r[2][13:].decode())
r = rdm(uid, 0x20, 0x0201, bytes([0]))
check("SENSOR_VALUE VSYS", r and r[0] == 0, r and f"{struct.unpack('>h', r[2][1:3])[0]} mV")
r = rdm(uid, 0x20, 0x1234)
check("unknown PID -> NACK", r and r[0] == 2 and struct.unpack(">H", r[2][:2])[0] == 0)

def pyro():
    r = rdm(uid, 0x20, 0x8001)
    return r[2] if r and r[0] == 0 and len(r[2]) == 32 else None
p = pyro()
check("PYRO_STATUS", p is not None, p and f"state {p[0]} VSYS {struct.unpack('>H', p[1:3])[0]} jacks {list(p[6:30])} safety {p[30]} anomalies {p[31]}")

# 4. safety rules (node not armed: nothing can fire)
def frame(saf, key, fire=None):
    d = bytearray(512)
    o = ADDR - 1
    d[o], d[o + 1] = saf, key
    for j, v in (fire or {}).items():
        d[o + 2 + j] = v
    return d
def stream(d, sec, bcast=False):
    end = time.time() + sec
    while time.time() < end:
        s.sendto(dmx_frame(d), ("255.255.255.255" if bcast else IP, 6454))
        time.sleep(0.025)

print("     waiting 10.5 s so the short-gap rule does not apply (safety may have been valid in a previous run)")
time.sleep(10.5)
stream(frame(0, 0), 0.3)
stream(frame(178, 90), 0.06)
check("2 valid frames are not enough (no short gap: first valid since boot)", pyro()[30] == 0)
stream(frame(178, 0), 1.3)
check("safety without key not valid", pyro()[30] == 0)
stream(frame(178, 90), 0.5)
check("safety + key after 0.5 s not yet valid", pyro()[30] == 0)
stream(frame(178, 90), 0.8)
check("safety + key after 1.3 s valid", pyro()[30] == 1)
stream(frame(0, 0), 0.3)
check("safety 0 closes", pyro()[30] == 0)
stream(frame(178, 90), 0.15)
check("short gap: valid again after 3 frames", pyro()[30] == 1)
stream(frame(255, 90), 0.3)
check("255 outside the window", pyro()[30] == 0)
stream(frame(0, 0), 0.2)
stream(frame(178, 90), 1.3, bcast=True)
check("broadcast frames ignored", pyro()[30] == 0)
time.sleep(2.5)
print("     edge test (node SAFE: expect 'DMX fire' + refusal in the node log, no pulse):")
stream(frame(178, 90, {0: 0}), 1.3)
stream(frame(178, 90, {0: 255}), 0.2)
stream(frame(0, 0), 0.3)
print("OK" if ok else "SOME CHECKS FAILED")
