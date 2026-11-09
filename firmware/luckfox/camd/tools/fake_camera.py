#!/usr/bin/env python3
"""Minimal RTSP camera for developing camd without the board.

Serves an Annex-B H.264 file in a loop at 30 fps over RTSP/TCP-interleaved,
the way rkipc does (SPS/PPS in-band before every IDR, FU-A for big NALs).

usage: fake_camera.py [--port 8554] [--fps 30] file.h264
then:  build/camd rtsp_url=rtsp://127.0.0.1:8554/live/0 http_port=8080 web_dir=web
"""
import argparse
import base64
import re
import socket
import threading
import time

MTU = 1400


def load_frames(path):
    data = open(path, "rb").read()
    starts = [m.start() for m in re.finditer(b"\x00\x00\x01", data)]
    nals = []
    for i, s in enumerate(starts):
        end = starts[i + 1] if i + 1 < len(starts) else len(data)
        nals.append(data[s + 3:end].rstrip(b"\x00"))
    frames, cur, sps, pps = [], [], None, None
    for n in nals:
        t = n[0] & 0x1F
        if t == 7 and sps is None:
            sps = n
        if t == 8 and pps is None:
            pps = n
        cur.append(n)
        if t in (1, 5):          # one slice per frame
            frames.append(cur)
            cur = []
    return frames, sps, pps


def packets(nal, marker_last):
    if len(nal) <= MTU:
        return [(nal, marker_last)]
    out, off = [], 1
    while off < len(nal):
        chunk = nal[off:off + MTU]
        start, end = off == 1, off + len(chunk) == len(nal)
        hdr = bytes([(nal[0] & 0xE0) | 28, (start << 7) | (end << 6) | (nal[0] & 0x1F)])
        out.append((hdr + chunk, marker_last and end))
        off += len(chunk)
    return out


def serve(conn, args, frames, sps, pps):
    buf = b""
    cseq = "0"
    playing = False

    def reply(extra="", body=""):
        msg = f"RTSP/1.0 200 OK\r\nCSeq: {cseq}\r\n{extra}"
        if body:
            msg += f"Content-Type: application/sdp\r\nContent-Length: {len(body)}\r\n"
        conn.sendall((msg + "\r\n" + body).encode())

    while not playing:
        data = conn.recv(4096)
        if not data:
            return
        buf += data
        while b"\r\n\r\n" in buf:
            head, buf = buf.split(b"\r\n\r\n", 1)
            lines = head.decode().split("\r\n")
            method, url = lines[0].split(" ")[:2]
            cseq = next((l.split(":", 1)[1].strip() for l in lines if l.lower().startswith("cseq")), "0")
            if method == "DESCRIBE":
                sprop = base64.b64encode(sps).decode() + "," + base64.b64encode(pps).decode()
                sdp = ("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=fake\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n"
                       "a=rtpmap:96 H264/90000\r\n"
                       f"a=fmtp:96 packetization-mode=1;sprop-parameter-sets={sprop}\r\na=control:track1\r\n")
                reply(f"Content-Base: {url}/\r\n", sdp)
            elif method == "SETUP":
                reply("Session: 1234;timeout=60\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
            elif method == "PLAY":
                reply("Session: 1234\r\n")
                playing = True
            else:
                reply("Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n")

    conn.setblocking(False)
    seq, ts, i = 0, 0, 0
    t0 = time.monotonic()
    while True:
        frame = frames[i % len(frames)]
        pk = []
        for j, nal in enumerate(frame):
            pk += packets(nal, j == len(frame) - 1)
        for payload, marker in pk:
            rtp = bytes([0x80, (marker << 7) | 96, (seq >> 8) & 0xFF, seq & 0xFF]) + ts.to_bytes(4, "big") + b"\xab" * 4
            seq = (seq + 1) & 0xFFFF
            pkt = b"$\x00" + len(rtp + payload).to_bytes(2, "big") + rtp + payload
            try:
                conn.sendall(pkt)
            except BlockingIOError:
                conn.setblocking(True)
                conn.sendall(pkt)
                conn.setblocking(False)
            except OSError:
                return
        try:                     # swallow keepalives
            while conn.recv(4096):
                pass
        except BlockingIOError:
            pass
        except OSError:
            return
        i += 1
        ts = (ts + 90000 // args.fps) & 0xFFFFFFFF
        delay = t0 + i / args.fps - time.monotonic()
        if delay > 0:
            time.sleep(delay)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8554)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("file")
    args = ap.parse_args()
    frames, sps, pps = load_frames(args.file)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", args.port))
    srv.listen(4)
    print(f"fake camera: rtsp://127.0.0.1:{args.port}/live/0 ({len(frames)} frames, looping)", flush=True)
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=serve, args=(conn, args, frames, sps, pps), daemon=True).start()


if __name__ == "__main__":
    main()
