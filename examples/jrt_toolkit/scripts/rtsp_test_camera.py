#!/usr/bin/env python3
"""A stand-in IP camera for tests: an RTSP 1.0 server with the habits of real ones.

It serves one H.264 track whose RTP packets arrive on a local UDP port (from
ffmpeg), interleaved on the RTSP connection. Written from RFC 2326 and RFC
2617, independently of the C++ client it is used to test.

  rtsp_test_camera.py --port 8554 --rtp-port 5700 --sdp cam.sdp \
      [--user admin --password secret]   Digest authentication (401 first)
      [--strip-params]     drop in-band SPS/PPS, as cameras that only put them in the SDP do
      [--stall-after S]    first session only: stop sending after S seconds, keep the socket open
      [--timeout 4]        session timeout announced in SETUP; sessions not kept alive are closed

Prints one line per event on stdout: SESSION n, KEEPALIVE method, STALL, EXPIRED, TEARDOWN.
"""
import argparse
import hashlib
import os
import re
import socket
import struct
import threading
import time


def md5(s: str) -> str:
    return hashlib.md5(s.encode()).hexdigest()


class Camera:
    def __init__(self, a):
        self.a = a
        self.sessions = 0
        self.lock = threading.Lock()
        self.clients = []     # (socket, state dict) currently playing
        self.fmtp = ""
        if a.sdp:
            deadline = time.time() + 10
            while time.time() < deadline:
                try:
                    m = re.search(r"a=fmtp:\d+ (.*)", open(a.sdp).read())
                    if m:
                        self.fmtp = m.group(1).strip()
                        break
                except OSError:
                    pass
                time.sleep(0.1)
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", a.rtp_port))
        threading.Thread(target=self.pump, daemon=True).start()

    def sdp(self) -> str:
        fmtp = self.fmtp or "packetization-mode=1"
        return ("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test camera\r\nt=0 0\r\na=control:*\r\n"
                "m=audio 0 RTP/AVP 0\r\na=control:trackID=0\r\n"
                f"m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=fmtp:96 {fmtp}\r\na=control:trackID=1\r\n")

    def pump(self):
        """RTP from ffmpeg -> every playing client, renumbered so dropped packets leave no gap."""
        while True:
            pkt = self.udp.recv(65536)
            if len(pkt) < 13:
                continue
            nal = pkt[12] & 0x1F
            if self.a.strip_params:
                if nal in (7, 8):
                    continue
                if nal == 24:   # STAP-A: keep only if it carries something other than SPS/PPS
                    i, keep = 13, False
                    while i + 2 <= len(pkt):
                        n = struct.unpack(">H", pkt[i:i + 2])[0]
                        if i + 2 < len(pkt) and (pkt[i + 2] & 0x1F) not in (7, 8, 6):
                            keep = True
                        i += 2 + n
                    if not keep:
                        continue
            with self.lock:
                for sock, st in list(self.clients):
                    if st.get("stalled"):
                        continue
                    if st["stall_at"] and time.time() >= st["stall_at"]:
                        st["stalled"] = True
                        print("STALL", flush=True)
                        continue
                    st["seq"] = (st["seq"] + 1) & 0xFFFF
                    out = pkt[:2] + struct.pack(">H", st["seq"]) + pkt[4:]
                    try:
                        sock.sendall(b"$\x00" + struct.pack(">H", len(out)) + out)
                        st["n"] += 1
                        if st["n"] % 100 == 1:   # an RTCP sender report on channel 1 now and then
                            ntp = int((time.time() + 2208988800) * (1 << 32))
                            sr = struct.pack(">BBHIQIII", 0x80, 200, 6, 0x1234, ntp,
                                             struct.unpack(">I", pkt[4:8])[0], st["n"], 0)
                            sock.sendall(b"$\x01" + struct.pack(">H", len(sr)) + sr)
                    except OSError:
                        self.clients.remove((sock, st))

    def authorized(self, method, headers) -> bool:
        if not self.a.user:
            return True
        h = headers.get("authorization", "")
        f = dict(re.findall(r'(\w+)="([^"]*)"', h))
        if not h.startswith("Digest") or f.get("username") != self.a.user or f.get("nonce") != self.nonce:
            return False
        ha1 = md5(f"{self.a.user}:{self.realm}:{self.a.password}")
        ha2 = md5(f"{method}:{f.get('uri', '')}")
        return f.get("response") == md5(f"{ha1}:{self.nonce}:{ha2}")

    realm = "Test Camera"
    nonce = hashlib.md5(os.urandom(8)).hexdigest()

    def serve(self, sock):
        buf, st, session = b"", None, None
        last_seen = time.time()
        sock.settimeout(0.5)
        try:
            while True:
                if session and time.time() - last_seen > self.a.timeout:
                    print("EXPIRED", flush=True)
                    return
                try:
                    d = sock.recv(65536)
                    if not d:
                        return
                    buf += d
                except socket.timeout:
                    continue
                while b"\r\n\r\n" in buf:
                    head, buf = buf.split(b"\r\n\r\n", 1)
                    lines = head.decode(errors="replace").split("\r\n")
                    method, uri = lines[0].split(" ")[:2]
                    headers = {k.strip().lower(): v.strip() for k, v in (l.split(":", 1) for l in lines[1:] if ":" in l)}
                    cseq = headers.get("cseq", "0")
                    last_seen = time.time()

                    def reply(code, text, extra="", body=""):
                        with self.lock:
                            sock.sendall((f"RTSP/1.0 {code} {text}\r\nCSeq: {cseq}\r\n{extra}"
                                          + (f"Content-Length: {len(body)}\r\n" if body else "") + "\r\n" + body).encode())
                    if method == "OPTIONS" and not session:
                        reply(200, "OK", "Public: OPTIONS, DESCRIBE, SETUP, PLAY, GET_PARAMETER, TEARDOWN\r\n")
                        continue
                    if not self.authorized(method, headers):
                        reply(401, "Unauthorized",
                              f'WWW-Authenticate: Digest realm="{self.realm}", nonce="{self.nonce}"\r\n'
                              f'WWW-Authenticate: Basic realm="{self.realm}"\r\n')
                        continue
                    if method == "DESCRIBE":
                        reply(200, "OK", f"Content-Base: {uri}/\r\nContent-Type: application/sdp\r\n", self.sdp())
                    elif method == "SETUP":
                        if "interleaved" not in headers.get("transport", "") or not uri.endswith("trackID=1"):
                            reply(461, "Unsupported Transport")
                            continue
                        self.sessions += 1
                        session = f"{self.sessions:08d}"
                        print(f"SESSION {self.sessions}", flush=True)
                        reply(200, "OK", f"Session: {session};timeout={self.a.timeout}\r\n"
                                         "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
                    elif method == "PLAY":
                        stall = self.a.stall_after if self.sessions == 1 else 0
                        st = {"seq": 100, "n": 0, "stall_at": time.time() + stall if stall else 0}
                        with self.lock:   # media first, then the PLAY response: real cameras do this
                            self.clients.append((sock, st))
                        time.sleep(0.1)
                        reply(200, "OK", f"Session: {session}\r\n")
                    elif method in ("GET_PARAMETER", "OPTIONS"):
                        print(f"KEEPALIVE {method}", flush=True)
                        reply(200, "OK", f"Session: {session}\r\n")
                    elif method == "TEARDOWN":
                        print("TEARDOWN", flush=True)
                        reply(200, "OK")
                        return
                    else:
                        reply(405, "Method Not Allowed")
        except (OSError, ValueError):
            pass
        finally:
            with self.lock:
                self.clients[:] = [(s, x) for s, x in self.clients if s is not sock]
            sock.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument("--port", type=int, default=8554)
    p.add_argument("--rtp-port", type=int, default=5700)
    p.add_argument("--sdp")
    p.add_argument("--user", default="")
    p.add_argument("--password", default="")
    p.add_argument("--strip-params", action="store_true")
    p.add_argument("--stall-after", type=float, default=0)
    p.add_argument("--timeout", type=int, default=60)
    a = p.parse_args()
    cam = Camera(a)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", a.port))
    srv.listen(8)
    print("READY", flush=True)
    while True:
        s, _ = srv.accept()
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        threading.Thread(target=cam.serve, args=(s,), daemon=True).start()


if __name__ == "__main__":
    main()
