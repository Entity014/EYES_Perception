#!/usr/bin/env python3
"""Load check for camd (spec A7, A8): N live viewers, an optional download, optional recording,
and RSS/CPU of the camd process sampled once a second.

usage: python3 tools/load_check.py --host 172.32.0.93 --viewers 3 --seconds 120 --record \
           --download /files/<id>.mp4 --sample ssh:root@172.32.0.93
Pass: every viewer >= 28 fps in every 1-s window (after a 3 s warm-up), camd RSS <= 4096 kB,
average CPU <= 15 %, no new recording gaps. CPU from /proc/<pid>/stat with CLK_TCK = 100.
An open browser on /live uses one of the 3 viewer slots (HUB_MAX_CLIENTS): close viewers first."""
import argparse, base64, json, os, socket, struct, subprocess, sys, threading, time, urllib.request

def http_json(base, method, path):
    req = urllib.request.Request(base + path, method=method, data=b"" if method == "POST" else None)
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"null")

class Reader:
    def __init__(self, s, rest): self.s, self.buf = s, bytearray(rest)
    def take(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d: raise ConnectionError("closed")
            self.buf += d
        out = bytes(self.buf[:n]); del self.buf[:n]; return out

def ws_open(host, port, path):
    s = socket.create_connection((host, port), timeout=5)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = s.recv(4096)
        if not d: raise ConnectionError("closed during handshake")
        buf += d
    head, rest = buf.split(b"\r\n\r\n", 1)
    status = head.split(b"\r\n", 1)[0].decode()
    if " 101 " not in status: raise ConnectionError(status)
    return s, Reader(s, rest)

def ws_send(s, op, data):                      # client frames are masked (RFC 6455)
    mask = os.urandom(4)
    n = len(data)
    hdr = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n))
    s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

def ws_messages(s, r):
    msg, op0 = bytearray(), 0
    while True:
        b0, b1 = r.take(2)
        op, fin, n = b0 & 0x0F, b0 & 0x80, b1 & 0x7F
        if n == 126: n = struct.unpack(">H", r.take(2))[0]
        elif n == 127: n = struct.unpack(">Q", r.take(8))[0]
        mask = r.take(4) if b1 & 0x80 else None
        data = r.take(n)
        if mask: data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        if op == 8: return
        if op == 9: ws_send(s, 10, data); continue
        if op == 10: continue
        if op: op0 = op
        msg += data
        if fin:
            yield op0, bytes(msg)
            msg = bytearray()

def viewer(host, port, deadline, out):
    try:
        s, r = ws_open(host, port, "/live")
        s.settimeout(3)
        for op, data in ws_messages(s, r):
            if op == 2 and data[4:8] == b"moof": out["t"].append(time.monotonic())
            if time.monotonic() >= deadline: break
        s.close()
    except Exception as e:
        out["error"] = str(e)

def downloader(base, path, deadline, out):
    while time.monotonic() < deadline:
        try:
            got = 0
            with urllib.request.urlopen(base + path, timeout=10) as r:
                while time.monotonic() < deadline:
                    d = r.read(262144)
                    if not d: break
                    got += len(d)
                    out["bytes"] += len(d)
                else:
                    return                      # deadline hit mid-file: not a full round
            if got == 0:
                out["error"] = "empty response"; return
            out["rounds"] += 1
        except Exception as e:
            out["error"] = str(e); return

SAMPLER = ('p=$(pidof camd | cut -d" " -f1); [ -n "$p" ] || { echo none; exit 1; }; '
           'while :; do set -- $(cut -d" " -f14,15 /proc/$p/stat); '
           'r=$(sed -n "s/^VmRSS:[[:space:]]*\\([0-9]*\\).*/\\1/p" /proc/$p/status); echo "$1 $2 $r"; sleep 1; done')

def sampler(target, deadline, out):
    cmd = ["sh", "-c", SAMPLER] if target == "local" else ["ssh", "-o", "ConnectTimeout=5", target[4:], SAMPLER]
    p = None
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
        out["p"] = p
        for line in p.stdout:
            if line.strip() == "none": out["error"] = "camd not running"; break
            ut, st, rss = (int(x) for x in line.split())
            out["s"].append((time.monotonic(), ut + st, rss))
            if time.monotonic() >= deadline: break
        if not out["error"] and time.monotonic() < deadline - 3:
            out["error"] = "sampler ended early"
    except Exception as e:
        out["error"] = f"{type(e).__name__}: {e}"
    finally:
        if p:
            p.kill(); p.wait()

def windows(ts, t0, t1):
    return [sum(1 for t in ts if t0 + k <= t < t0 + k + 1) for k in range(int(t1 - t0))]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True); ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--viewers", type=int, default=3); ap.add_argument("--seconds", type=float, default=60)
    ap.add_argument("--record", action="store_true"); ap.add_argument("--download")
    ap.add_argument("--sample", help="ssh:USER@HOST or local")
    a = ap.parse_args()
    base = f"http://{a.host}:{a.port}"
    code, st0 = http_json(base, "GET", "/api/status")
    if code != 200: sys.exit(f"status {code}")
    if a.record:
        code, body = http_json(base, "POST", "/api/record/start")
        if code != 200: sys.exit(f"record start {code} {body}")
    views = [{"t": [], "error": None} for _ in range(a.viewers)]
    dl = {"bytes": 0, "rounds": 0, "error": None}
    smp = {"s": [], "error": None, "p": None}
    session, st1, code = "", {}, 0
    start = time.monotonic(); deadline = start + a.seconds
    try:
        th = [threading.Thread(target=viewer, args=(a.host, a.port, deadline, v), daemon=True) for v in views]
        if a.download: th.append(threading.Thread(target=downloader, args=(base, a.download, deadline, dl), daemon=True))
        if a.sample: th.append(threading.Thread(target=sampler, args=(a.sample, deadline, smp), daemon=True))
        for t in th: t.start()
        for t in th: t.join(a.seconds + 15)
        if smp["p"]:                                    # a hung ssh must not block exit
            try: smp["p"].kill(); smp["p"].wait(5)
            except Exception: pass
        if a.record:
            session = http_json(base, "GET", "/api/status")[1].get("session", "")
    finally:
        if a.record:
            try: http_json(base, "POST", "/api/record/stop")
            except Exception as e: print("record stop failed:", e)
    try:
        code, st1 = http_json(base, "GET", "/api/status")
    except Exception as e:
        print("final status failed:", e)
    ok = code == 200
    if not ok: print(f"final /api/status failed ({code})")
    print(f"duration {a.seconds:.0f} s, viewers {a.viewers}, record {a.record}, download {a.download or '-'}")
    for i, v in enumerate(views):
        w = windows(v["t"], start + 3, deadline - 0.5)
        gaps = [b - a_ for a_, b in zip(v["t"], v["t"][1:]) if a_ >= start + 3]
        fmin = min(w) if w else 0
        print(f"viewer {i + 1}: fragments {len(v['t'])}, fps min {fmin}, max gap {max(gaps) * 1000 if gaps else 0:.0f} ms"
              + (f", error {v['error']}" if v["error"] else ""))
        if fmin < 28 or v["error"]: ok = False
    if a.download:
        print(f"download: {dl['bytes'] / 1e6:.1f} MB in {a.seconds:.0f} s = {dl['bytes'] / 1e6 / a.seconds:.2f} MB/s, "
              f"{dl['rounds']} full rounds" + (f", error {dl['error']}" if dl["error"] else ""))
        if dl["error"] or dl["bytes"] == 0 or dl["rounds"] == 0: ok = False
    else:
        print("download: not run (A8 not tested)")
    if a.sample:
        s = smp["s"]
        if smp["error"]: print(f"sampler error: {smp['error']}"); ok = False
        if len(s) >= 2:
            cpu = [(b[1] - a_[1]) / (b[0] - a_[0]) for a_, b in zip(s, s[1:])]   # ticks/s = % at CLK_TCK 100
            avg = (s[-1][1] - s[0][1]) / (s[-1][0] - s[0][0])
            rss = max(x[2] for x in s)
            print(f"camd: RSS max {rss} kB, CPU avg {avg:.1f} % max {max(cpu):.1f} % ({len(s)} samples)")
            if rss > 4096 or avg > 15: ok = False
            if s[-1][0] < deadline - 3: print("sampler stopped more than 3 s before the end"); ok = False
        else:
            print(f"camd: no samples ({smp['error']})"); ok = False
    g0, g1 = st0.get("gaps", 0), st1.get("gaps", 0)
    print(f"recording gaps: {g0} -> {g1}" + (f", session {session}" if session else ""))
    if a.record and g1 != g0 and g1 != 0: ok = False
    print("RESULT", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()
