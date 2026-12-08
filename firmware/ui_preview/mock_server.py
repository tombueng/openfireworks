#!/usr/bin/env python3
"""Preview of the firmware web UI (firmware/openfireworks_node_v2/webui.h) with mock data, so the pages can be looked
at without boards. Run: python3 firmware/ui_preview/mock_server.py [port] [FLEET|SAFE|ARMED|SETUP]
FLEET (default): a simulated fleet of 7 numbers (present / missing / never seen / removed, a weak link, a firmware
mismatch, one node that goes missing and comes back every 40 s) with the fleet API: /api/session, /api/fleet,
/api/wsticket + WebSocket /ws (push every second and on change), /api/bb (black box; other nodes answer
"pending" first, as over the mesh), /api/cmd, /api/candidates, /api/ota/status, /api/alarms/ack, /api/channel,
/api/hotspot, /api/join, /api/remove, /api/rekey, /api/rotation, /api/ota, /api/mesh, /api/diag; every other POST of the
firmware (/api/stop, /api/seq, /api/arm, /api/passwd, /api/logout, ...) answers {"ok": true}.
SAFE / ARMED: this node armed or not (the "This node" page). SETUP serves the setup page of an unconfigured node.
Mock only: no hardware, no security; POSTs answer like the firmware but change nothing (except alarm acks)."""
import base64, hashlib, http.server, json, math, os, random, re, socket, struct, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
src = open(os.path.join(ROOT, "firmware", "openfireworks_node_v2", "webui.h")).read()
CSS = re.search(r'#define WEBUI_CSS_COMMON R"CSS\((.*?)\)CSS"', src, re.S).group(1)


def page(name):  # the C string NAME: raw-string pieces with the shared CSS macro spliced in
    expr = re.search(r"static const char " + name + r"\[\] = (.*?\)HTML\");", src, re.S).group(1)
    parts = re.findall(r'R"HTML\((.*?)\)HTML"|(WEBUI_CSS_COMMON)', expr, re.S)
    return "".join(CSS if m else t for t, m in parts).replace("%N%", "mock").replace("%D%", "node-3F2A").replace("%K%", "abcd-ef01")


STATE = sys.argv[2] if len(sys.argv) > 2 else "FLEET"
HTML = page("SETUP_HTML" if STATE == "SETUP" else "WEBUI_HTML")
T0 = time.time()
ACKED = set()


def status():
    random.seed(3)
    armed = STATE == "ARMED"
    ch = []
    for i in range(24):
        if i in (5, 6, 17, 22, 23):
            c = dict(cls="noplug", v=3.30, r=None)
        elif i == 11:
            c = dict(cls="open", v=2.10, r=-1)
        elif i == 14:
            c = dict(cls="short", v=0.02, r=0)
        else:
            c = dict(cls="ok", v=round(0.05 + random.random() * 0.03, 2), r=1800 + random.randint(0, 600))
        c.update(fired=False, elig=(c["cls"] == "ok"), ovr=False, fault=None)
        ch.append(c)
    ch[2].update(fired=True, firedAgo=42000, res="ok-bridge", fms=4.4, elig=False)
    ch[9]["fault"] = "sense lag 1.8 ms (corrected)"
    ch[11].update(ovr=True, elig=True)
    return dict(csrf="x", name="north", ssid="nodes-31C9", node="node-A2C0", nodeNum=1, state="ARMED" if armed else "SAFE", vsys=5.62,
                vrest=6.12, vfire=5.58 if armed else 0.0, v5led=4.98, temp=31, fwArm=1 if armed else 0, fwOe=0, oeRb=1, armBtn=1,
                armPending=False, armPendingMs=0, armedMs=95000, armTimeoutS=1800, fault="", pulse=4.0, clients=2, rssiMin=-58,
                uptime=1234000, wdt=2000, latched="000000", serial="OF1-94A9904AA2C0", birthUnknown=False, fw="2.3.0", variant="show",
                build="a1b2c3d4e5f6", slot="app0",
                st={"boot": "pass", "T0": "pass", "T1": "pass", "scan": "pass", "OE_RB": "pass", "T2": "pass", "T5": "pass", "T4": "pass",
                    "T3": "pass", "all": "pass", "at": 1100000},
                batt=dict(ok="pass", rest=6.12, load=5.71, loadMa=520, r=0.79, ipred=3.4, at=1150000),
                seqRun=False, seqIdx=0, seqN=3, seqT=0, ch=ch, led=led_hex(ch, armed),
                ev=[dict(t=1100000, m="self-test PASSED"), dict(t=1150000, m="battery test: rest 6.12 V"),
                    dict(t=1190000, m="FIRE CH2 (web): time; 4.00 ms")])


def led_hex(ch, armed):  # the channel LED colours as safety.cpp led_channels() sets them (raw levels, 16 = normal)
    out = ""
    for c in ch:
        col = (0, 0, 0)
        if armed:
            if c.get("fired"):
                col = (8, 8, 8)
            elif c.get("elig"):
                col = (32, 0, 16) if c.get("ovr") else (32, 0, 0)
        elif c.get("fired") and c["cls"] != "noplug":
            col = (8, 8, 8)
        elif c["cls"] == "ok":
            col = (0, 16, 16) if c.get("ovr") else (0, 16, 0)
        elif c["cls"] == "open":
            col = (0, 16, 16) if c.get("ovr") else (16, 8, 0)
        elif c["cls"] == "short":
            col = (16, 0, 0)
        elif c["cls"] == "unknown":
            col = (0, 0, 4)
        out += "%02x%02x%02x" % col
    return out


def status_live():  # 12i: uptime / VSYS move every second; a new event every 20 s changes "rev" (the page then fetches
    # the full status); /api/nstat is the compact form of this
    s = status()
    up = int((time.time() - T0) * 1000)
    k = up // 20000
    s.update(uptime=1234000 + up, vsys=round(5.60 + 0.03 * ((up // 1000) % 3), 2), rev="%08x" % (0x1000 + k))
    s["ev"] = [dict(t=1234000 + i * 20000, m="mock event %d" % i) for i in range(k, 0, -1)][:22] + s["ev"]
    s["ch"][7]["v"] = round(0.05 + 0.01 * ((up // 1000) % 4), 2)
    return s


def nstat():
    s = status_live()
    c = {k: s[k] for k in ("state", "rev", "uptime", "vsys", "vrest", "vfire", "v5led", "temp", "oeRb", "fwOe", "fwArm", "armPending",
                           "armPendingMs", "armedMs", "seqRun", "seqIdx", "seqN", "seqT", "clients", "rssiMin", "led")}
    c["ch"] = [[x["cls"], x["v"], x["r"], 1 if x.get("fired") else 0, x.get("firedAgo", 0), x.get("res", ""), x.get("fms", 0),
                1 if x.get("ovr") else 0, 1 if x.get("elig") else 0] for x in s["ch"]]
    return c


NSTAT_N = [0, 0]  # compact / full status requests (printed to the console every 10 s: the page must not poll the full one)


# ---- simulated fleet ----
NODES = {1: "north", 2: "south", 3: "east", 4: "west", 5: "old-5", 6: "gate", 7: "spare"}


def fleet():
    t = time.time() - T0
    rnd = random.Random(int(t))
    four_gone = (t % 40) > 30  # node #4 missing for 10 s of every 40 s
    present = [1, 3, 6] + ([] if four_gone else [4])
    armed = STATE == "ARMED"
    nodes = []
    for n, nm in NODES.items():
        x = dict(num=n, id="node-%04X" % (0xA2C0 + n * 0x111), name=nm, role="master" if n == 1 else "member", self=1 if n == 1 else 0)
        if n == 5:
            x.update(status="removed")
            nodes.append(x)
            continue
        if n == 7:
            x.update(status="never")
            nodes.append(x)
            continue
        if n == 2 or (n == 4 and four_gone):
            x.update(status="missing", lastSeenS=int(3600 + t) if n == 2 else int((t % 40) - 30) + 3, state="SAFE", live=[], vsysRest=5.9,
                     faults=[], build="a1b2c3d", channels=dict(ok=0, plugged=0), clock=dict(synced=0))
            nodes.append(x)
            continue
        q = {1: 0.97, 3: 0.93, 4: 0.55 + 0.05 * math.sin(t / 5), 6: 0.88}[n]
        x.update(status="present", lastSeenS=0, state="ARMED" if armed and n in (1, 3) else "SAFE",
                 live=["armed"] if armed and n in (1, 3) else (["seqLoaded"] if n == 3 else []), vsysRest=round(6.1 - 0.1 * n, 2), tempC=28 + n,
                 faults=["selftest"] if n == 6 else [], build="0b1c2d3" if n == 6 else "a1b2c3d", channels=dict(ok=18 - n, plugged=20 - n),
                 clock=dict(synced=1, residualUs=rnd.randint(-120, 140) if n != 1 else None, rttUs=0 if n == 1 else rnd.randint(290, 420)),
                 stopLatUs=2300 + 100 * n, cfgMismatch=0, buildMismatch=1 if n == 6 else 0, keyMismatch=0,
                 link=dict(links=len(present) - 1, best=0.98, weakest=round(q, 2), rssiMin=-60 - 5 * n, via=1 if n == 4 else n, hops=2 if n == 4 else 1,
                           pathQ=round(q, 2), score=round(0.9 - 0.05 * n, 2)))
        if n == 1:
            x["link"].update(via=0, hops=0)
        # phase 7: head LED codes (ledpat.h order: 6 ARMED, 2 SAFE, 3 self-test failed / 11 member, 12 master, 13 weak, 16 number)
        # and the last fleet show start
        x["led"] = dict(h0=6 if x["state"] == "ARMED" else (3 if n == 6 else 2), h1={1: 12, 3: 11, 4: 13, 6: 16}[n],
                        f=(1 | (2 if n == 1 else 0) | (4 if n == 3 else 0) | (8 if n == 6 and int(t) % 30 < 10 else 0)))
        x["show"] = dict(st="not started", maxLateUs=0) if n == 6 else dict(st="done", firstLateUs=n * 3 - 5, maxLateUs=n * 4)
        nodes.append(x)
    links = []
    for a in present:
        for b in present:
            if a == b or (a == 4 and b == 3) or (a == 3 and b == 4):
                continue
            base = 95 if 4 not in (a, b) else 62
            if a == 6 and b == 1:
                base = 78
            links.append([a, b, max(5, min(100, base + rnd.randint(-4, 4))), -40 - 7 * abs(a - b) - rnd.randint(0, 6)])
    al = []
    if four_gone:
        al.append(dict(id=41 + int(t // 40) * 2, type="node missing", node=4, text="#4 west missing", onAgoS=int((t % 40) - 30), active=1))
    al.append(dict(id=7, type="firmware mismatch", node=6, text="#6 runs build 0b1c2d3", onAgoS=int(300 + t), active=1))
    al.append(dict(id=3, type="weak link", node=3, node2=4, text="link #3-#4 quality 0.55, RSSI -88 dBm", onAgoS=int(500 + t), active=1))
    al.append(dict(id=2, type="node missing", node=2, text="#2 south missing", onAgoS=int(3600 + t), active=1))
    for a in al:
        a["acked"] = 1 if a["id"] in ACKED else 0
    log = list(al) + [dict(id=1, type="master changed", node=1, text="master is #1 (epoch 5): best worst-case link", onAgoS=int(4000 + t),
                           offAgoS=int(3940 + t), active=0, acked=0)]
    return dict(self=1, master=1, epoch=5, reason="#1: best worst-case link 0.88 to 4 present nodes; #3 would be 0.81", why="claim heard (score 1.14)",
                masterForS=int(4000 + t), changes=2, liveLock=1 if armed else 0, challenger=0, challengerForS=0, cfgVer=12, kv=3, fleetS=int(4000 + t),
                era="1a2b3c4d", ssid="nodes-31C9", build="a1b2c3d4e5f6", recordAgeMs=0, synced=1, fleetMs=int((4000 + t) * 1000), nodes=nodes,
                links=links, scores=[dict(num=1, q=0.876, worstEtx=1.14, meanEtx=1.05, penalty=1.0, reach=len(present)),
                                     dict(num=3, q=0.81, worstEtx=1.23, meanEtx=1.1, penalty=1.0, reach=len(present)),
                                     dict(num=6, q=0.52, worstEtx=1.28, meanEtx=1.2, penalty=1.5, reach=len(present))],
                alarmGen=int(t // 40) + len(ACKED), alarms=al, alarmLog=sorted(log, key=lambda a: -a["id"]),
                ota=dict(rx=dict(state="idle"), origin=dict(phase="idle", msg="", chunks=0, framesSent=0, round=0, peers=[])),
                radio=radio(t), otaLast=dict(session="1a2b3c4d", ready=3, committed=1, chunks=1483,
                                             failed=[dict(num=2, why="no answer", have=0), dict(num=7, why="not present at the start", have=0)]),
                web=dict(ws=len(WS), heap=46000 - 6000 * len(WS), heapMin=21000, ap=2))


HS = {"ssid": ""}


def radio(t):  # phase 6b: fleet channel record + hotspot (a switch 1 -> 6 is pending every 60 s for 3 s)
    pend = int(t) % 60 >= 57
    hs = dict(set=1 if HS["ssid"] else 0, ssid=HS["ssid"], stateCode=5 if HS["ssid"] else 0,
              state="connected" if HS["ssid"] else "none", byMaster=1)
    if HS["ssid"]:
        hs.update(ip="172.20.10.3", ch=6, rssi=-52, ups=1, losses=0, upS=int(t))
    return dict(ch=6, cv=3, whyCode=2, why="fleet start", next=11 if pend else 0, inMs=int((60 - t % 60) * 1000) if pend else 0,
                nextWhy="manual re-evaluation", switches=1, lastSwitchAgoS=int(120 + t), lastSwitchLateUs=412, recordAgeMs=0,
                eval=dict(active=0, resCode=4, res="switch", trigger="fleet start", wCur=-61, wNew=-83, ageS=int(130 + t), quiet=-85,
                          margin=6, chans=[1, 6, 11, 0]),
                scan=[[1, 96, 4, -61, 1, -83, 2, -78], [3, 91, 3, -64, 0, -128, 2, -80], [6, 72, 5, -58, 1, -86, 3, -74]],
                search=dict(runs=2, moves=0, foundCh=0, foundN=0), hs=hs)


def bb_records(node, frm):
    recs = []
    rnd = random.Random(node)
    last = 600 + node * 10
    s = max(1, frm)
    while s <= last and len(recs) < 25:
        f = 3000000 + s * 4000 + node * 7
        k = s % 9
        r = dict(s=s, u=500000 + s * 4000, f=f if s > 5 else None)
        if s == 1:
            r.update(k="boot", boot=40 + node, reason=1, slot=0, num=node, recovered=0, dropped=0, build="a1b2c3d4e5f6")
        elif k == 1:
            r.update(k="pulse", ch=rnd.randint(1, 24), res="ok", ms=4.0, vBefore=6.1, vMin=5.4, sag=0.7, src="seq", why="time")
        elif k == 2:
            r.update(k="link", master=1, synced=1, residUs=rnd.randint(-90, 120), rttUs=350, vRest=6.0, temp=30, n=[[1, 97, 95, -52], [3, 90, 92, -61]])
        elif k == 3:
            r.update(k="event", c="arm", m="ARMED: 18 channel(s) ready")
        elif k == 4:
            r.update(k="event", c="disarm", m="DISARMED: sequence complete")
        elif k == 5:
            r.update(k="stop", who="mesh STOP from #3")
        elif k == 6:
            r.update(k="cont", when="armed", ok=18, plugged=20, cls="OOOOOnnOOOOoOOSOOxOOOOxx")
        elif k == 7:
            r.update(k="master", master=1, prev=3, epoch=5, why="better claim than #3 epoch 4")
        else:
            r.update(k="alarm", on=1, node=4, id=3, m="link #3-#4 quality 0.55")
        recs.append(r)
        s += 1
    return dict(node=node, **{"from": frm}, next=s if s <= last else 0, last=last, recs=recs)


PEND = {}
WS = []
WSL = threading.Lock()
ROT = {}


def ws_frame(data):
    b = data.encode()
    n = len(b)
    hdr = bytes([0x81]) + (bytes([n]) if n < 126 else bytes([126]) + struct.pack(">H", n) if n < 65536 else bytes([127]) + struct.pack(">Q", n))
    return hdr + b


def ws_pusher():
    last = None
    lt = 0
    while True:
        time.sleep(0.25)
        with WSL:
            if not WS:
                continue
        f = fleet()
        sig = json.dumps([[n["num"], n["status"], n.get("state")] for n in f["nodes"]] + [a["id"] for a in f["alarms"]] + sorted(ACKED))
        if sig == last and time.time() - lt < 1.0:
            continue
        last, lt = sig, time.time()
        data = ws_frame(json.dumps(f))
        with WSL:
            for s in list(WS):
                try:
                    s.sendall(data)
                except OSError:
                    WS.remove(s)


class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def _send(self, code, body, ctype="application/json"):
        b = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def _json(self, code, obj):
        self._send(code, json.dumps(obj))

    def do_GET(self):
        p = self.path.split("?")[0]
        q = dict(x.split("=", 1) for x in self.path.split("?", 1)[1].split("&")) if "?" in self.path else {}
        if p == "/ws" and self.headers.get("Upgrade", "").lower() == "websocket":
            key = self.headers["Sec-WebSocket-Key"]
            acc = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            self.send_response(101)
            self.send_header("Upgrade", "websocket")
            self.send_header("Connection", "Upgrade")
            self.send_header("Sec-WebSocket-Accept", acc)
            self.end_headers()
            self.wfile.flush()
            s = self.connection
            with WSL:
                WS.append(s)
            try:
                while True:  # client frames: keep-alive, STOP, requests ("r <id> <method> <path>\n<body>")
                    h = s.recv(2)
                    if len(h) < 2 or (h[0] & 0x0F) == 8:
                        break
                    n = h[1] & 0x7F
                    if n == 126:
                        n = struct.unpack(">H", s.recv(2))[0]
                    d = b""
                    while len(d) < 4 + n:
                        d += s.recv(4 + n - len(d))
                    m = d[:4]
                    t = bytes(c ^ m[i % 4] for i, c in enumerate(d[4:])).decode(errors="replace")
                    if t.startswith("r "):
                        head, _, rb = t.partition("\n")
                        _, rid, meth, path = head.split(" ", 3)
                        st, b = (200, dict(results=[])) if meth == "GET" else (202, {"ok": 1, "rid": "0000a1b2"}) if path == "/api/cmd" else (200, {"ok": 1})
                        if meth == "GET" and path in ("/api/nstat", "/api/status"):
                            NSTAT_N[path == "/api/status"] += 1
                            st, b = 200, nstat() if path == "/api/nstat" else status_live()
                        with WSL:
                            s.sendall(ws_frame(json.dumps(dict(t="r", id=int(rid), s=st, b=b))))
            except OSError:
                pass
            with WSL:
                if s in WS:
                    WS.remove(s)
            self.close_connection = True
            return
        if p == "/api/session":
            return self._json(200, dict(csrf="x", self=1, name="north", node="node-A2C0", ssid="nodes-31C9", build="a1b2c3d4e5f6", ttlS=1800))
        if p == "/api/wsticket":
            return self._json(200, dict(ticket="0" * 24))
        if p == "/api/fleet":
            return self._json(200, fleet())
        if p == "/api/status":
            NSTAT_N[1] += 1
            return self._json(200, status_live())
        if p == "/api/nstat":
            NSTAT_N[0] += 1
            return self._json(200, nstat())
        if p == "/api/mesh":  # (not used by the page; for API tests) the directed links of the fleet record
            f = fleet()
            return self._json(200, dict(self=1, master=f.get("master"), links=f.get("links", [])))
        if p == "/api/diag":  # (not used by the page) a short diagnostic answer of the shape the node gives
            return self._json(200, dict(build="a1b2c3d4e5f6", slot="app0", uptime=int((time.time() - T0) * 1000), heap=52000,
                                        heapMin=31000, resetReason=1, mode="member", nodeNum=1,
                                        bb=dict(ok=1, first=1, last=610, pendingBytes=0, ringBytes=4096, dropped=0, recoveredAtBoot=0)))
        if p == "/api/bb":
            node, frm = int(q.get("node", 1)), int(q.get("from", 0))
            if node != 1 and PEND.get((node, frm), 0) < 2:  # "pending" over the mesh
                PEND[(node, frm)] = PEND.get((node, frm), 0) + 1
                return self._json(202, dict(pending=1))
            return self._json(200, bb_records(node, frm))
        if p == "/api/cmd":
            return self._json(200, dict(results=[dict(rid="0000a1b2", node=3, status="done", msg="self-test FAILED (T0 0 ...)", ageMs=1500),
                                                 dict(rid="0000a1b2", node=1, status="done", msg="web \"selftest\" refused: FAULT latched", ageMs=1600)]))
        if p == "/api/candidates":
            return self._json(200, dict(candidates=[dict(serial="OF1-90706ABC1234-0000", name="node-1234", code="abcd-ef01", rssi=-48, ageMs=400, conflict=0, stale=0)]))
        if p == "/api/ota/status":
            t = time.time() - T0
            return self._json(200, dict(ota=dict(rx=dict(state="idle"), origin=dict(phase="sending", msg="sending 1415520 bytes to 3 node(s)", chunks=1383,
                                                                                     framesSent=int(t * 40) % 1383, round=1, elapsedMs=int(t * 1000) % 60000,
                                                                                     peers=[dict(num=n, state="receiving", have=int(t * 37 * (n / 4)) % 1383, ageMs=500) for n in (3, 4, 6)]))))
        return self._send(200, HTML, "text/html; charset=utf-8")

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n).decode(errors="replace") if n else ""
        if self.path == "/api/setup":
            return self._json(200, {"ok": 1, "ssid": "nodes-9C1E", "pass": "mockpassword", "nodeNum": 1, "restartS": 3,
                                    "qr": "WIFI:T:WPA;S:nodes-9C1E;P:mockpassword;;"})
        if self.path == "/api/cmd":
            return self._json(202, {"ok": 1, "rid": "0000a1b2"})
        if self.path == "/api/channel":
            return self._json(202, {"ok": 1})
        if self.path == "/api/hotspot":
            m = re.search(r"ssid=([^&]*)", body)
            HS["ssid"] = "" if "clear=1" in body else (m.group(1) if m else "")
            return self._json(200, {"ok": 1})
        if self.path == "/api/alarms/ack":
            i = int((re.search(r"id=(\d+)", body) or ["", "0"])[1])
            for a in fleet()["alarms"]:
                if i == 0 or a["id"] == i:
                    ACKED.add(a["id"])
            return self._json(200, {"ok": 1})
        if self.path == "/api/join":
            return self._json(202, {"ok": 1}) if "code=abcd-ef01" in body else self._json(409, {"error": "join code does not match (or candidate unknown)"})
        if self.path in ("/api/remove", "/api/rekey"):
            if "pw=" not in body:
                return self._json(409, {"error": "admin password needed"})
            ROT["t"] = time.time()
            return self._json(202, {"ok": 1, "claim": 1})
        if self.path == "/api/rotation":  # the new WiFi password ~1.5 s after the rotation started
            ready = ROT.get("t") and time.time() - ROT["t"] > 1.5
            r = dict(ok=1, ready=1 if ready else 0, ssid="nodes-31C9", aid=1, pwChange=0,
                     restartInMs=int(max(0, 11 - (time.time() - ROT.get("t", 0))) * 1000) if ready else -1)
            if ready:
                r.update(**{"pass": "k7mq2vhx9tre", "qr": "WIFI:T:WPA;S:nodes-31C9;P:k7mq2vhx9tre;;"})
            return self._json(200, r)
        if self.path == "/api/ota":
            return self._json(202, {"ok": 1})
        if self.path == "/api/login":
            return self._json(200, {"ok": 1, "csrf": "x"})
        return self._json(200, {"ok": True, "n": 3})

    def log_message(self, *a):
        pass


if __name__ == "__main__":
    threading.Thread(target=ws_pusher, daemon=True).start()

    def counts():
        while True:
            time.sleep(10)
            print("status requests: compact %d, full %d" % tuple(NSTAT_N), flush=True)
    threading.Thread(target=counts, daemon=True).start()
    http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1]) if len(sys.argv) > 1 else 8020), H).serve_forever()
