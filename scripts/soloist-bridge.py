#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
"""Spotify Soloist (on this PC) -> radio305-core.elf source=net (on the PS5).

  1. Makes a PipeWire/Pulse null sink "soloist_ps5" for Soloist to play into
     (start Soloist with: soloist -n "Radio 305" --audio-device soloist_ps5 --ws 127.0.0.1:9090;
     store the API key once with: soloist setup-api-key < <your key file>).
  2. Captures that sink's monitor as s16le 48 kHz stereo (parec) and streams it to
     the payload on <ps5>:9204 (framing: see src/source/net_source.hpp).
     Set net_bind to the console's LAN IPv4 address (or 0.0.0.0 for all interfaces)
     in /data/radio305/config.txt before starting the radio payload.
  3. Follows Soloist's WebSocket API for title/artist/album/cover and play state,
     fetches the cover here (the console needs no internet), and turns the
     payload's "next/prev/pause/resume" (the wheel controls) into Soloist commands.

Standard library only. Run with python3 -I.
  --test-wav FILE   stream a 48 kHz s16 stereo WAV instead of capturing (no Soloist needed)
"""
import argparse
import base64
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request

PCM, META, COVER, FLUSH, STATE = 1, 2, 3, 4, 5
RATE, CH = 48000, 2
CHUNK = RATE * CH * 2 // 50  # 20 ms


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


# ---------------------------------------------------------------- PS5 link
class Ps5Link:
    def __init__(self, host, port, on_command):
        self.addr = (host, port)
        self.on_command = on_command
        self.sock = None
        self.lock = threading.Lock()
        self.last_meta = None  # resent on every (re)connect
        self.last_cover = None
        self.last_state = None
        threading.Thread(target=self._connector, daemon=True).start()

    def _connector(self):
        while True:
            if self.sock is None:
                try:
                    s = socket.create_connection(self.addr, timeout=5)
                    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    s.settimeout(None)
                    with self.lock:
                        self.sock = s
                    log("connected to payload", "%s:%d" % self.addr)
                    for t, body in ((META, self.last_meta), (COVER, self.last_cover), (STATE, self.last_state)):
                        if body is not None:
                            self.send(t, body)
                    threading.Thread(target=self._reader, args=(s,), daemon=True).start()
                except OSError as e:
                    log("payload not reachable (%s); retrying" % e)
            time.sleep(3)

    def _reader(self, s):
        buf = b""
        try:
            while True:
                d = s.recv(256)
                if not d:
                    break
                buf += d
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    self.on_command(line.decode(errors="replace").strip())
        except OSError:
            pass
        self._drop(s)

    def _drop(self, s):
        with self.lock:
            if self.sock is s:
                self.sock = None
                log("payload connection lost")
        try:
            s.close()
        except OSError:
            pass

    def send(self, t, body=b""):
        if t == META:
            self.last_meta = body
        elif t == COVER:
            self.last_cover = body
        elif t == STATE:
            self.last_state = body
        with self.lock:
            s = self.sock
            if s is None:
                return False
            try:
                s.sendall(struct.pack("<BI", t, len(body)) + body)
                return True
            except OSError:
                pass
        self._drop(s)
        return False


# ---------------------------------------------------------------- audio
def ensure_sink(name):
    out = subprocess.run(["pactl", "list", "short", "sinks"], capture_output=True, text=True).stdout
    if any(l.split("\t")[1] == name for l in out.splitlines() if "\t" in l):
        return None
    mod = subprocess.run(
        ["pactl", "load-module", "module-null-sink", "sink_name=" + name, "rate=%d" % RATE,
         "channels=%d" % CH, "sink_properties=device.description=Spotify-to-PS5"],
        capture_output=True, text=True, check=True).stdout.strip()
    log("created sink", name, "(module %s)" % mod)
    return mod


def read_socket(path, link):
    """PCM from our fake libpulse (SR_PULSE_OUT=unix:path): s16le 48 kHz stereo,
    already paced in real time by the fake sound card, so just forward it."""
    if os.path.exists(path):
        os.unlink(path)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    old = os.umask(0o177)
    srv.bind(path)
    os.umask(old)
    srv.listen(1)
    log("waiting for Soloist audio on", path)
    while True:
        c, _ = srv.accept()
        log("Soloist audio connected")
        while True:
            d = c.recv(CHUNK)
            if not d:
                break
            link.send(PCM, d)
        c.close()
        log("Soloist audio disconnected; waiting")


def capture(sink, link):
    p = subprocess.Popen(["parec", "-d", sink + ".monitor", "--raw", "--format=s16le",
                          "--rate=%d" % RATE, "--channels=%d" % CH, "--latency-msec=20"],
                         stdout=subprocess.PIPE)
    while True:
        d = p.stdout.read(CHUNK)
        if not d:
            raise SystemExit("parec stopped")
        link.send(PCM, d)


def play_wav(path, link):
    with open(path, "rb") as f:
        data = f.read()
    i = data.find(b"data")
    pcm = data[i + 8:]
    log("test wav: %.1f s" % (len(pcm) / (RATE * CH * 2)))
    t0, sent = time.monotonic(), 0
    while True:
        for off in range(0, len(pcm) - CHUNK, CHUNK):
            link.send(PCM, pcm[off:off + CHUNK])
            sent += CHUNK
            ahead = sent / (RATE * CH * 2) - (time.monotonic() - t0)
            if ahead > 0.1:
                time.sleep(ahead - 0.1)  # real-time pace, like a capture


# ---------------------------------------------------------------- Soloist WebSocket
class Ws:
    """Minimal RFC 6455 client: text frames, ping/pong, close."""

    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (host, port, key)).encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            d = self.s.recv(1024)
            if not d:
                raise OSError("websocket handshake: connection closed")
            resp += d
        if b" 101 " not in resp.split(b"\r\n", 1)[0]:
            raise OSError("websocket handshake: " + resp.split(b"\r\n", 1)[0].decode(errors="replace"))
        self.buf = resp.split(b"\r\n\r\n", 1)[1]
        self.s.settimeout(None)
        self.wlock = threading.Lock()

    def _frame(self, op, payload):
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytes([0x80 | op])
        if n < 126:
            hdr += bytes([0x80 | n])
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        with self.wlock:
            self.s.sendall(hdr + mask + masked)

    def send_json(self, obj):
        self._frame(1, json.dumps(obj).encode())

    def _need(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise OSError("websocket closed")
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_text(self):
        msg = b""
        while True:
            b0, b1 = self._need(2)
            op, n = b0 & 0x0F, b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._need(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._need(8))[0]
            if b1 & 0x80:
                m = self._need(4)
                data = bytes(b ^ m[i % 4] for i, b in enumerate(self._need(n)))
            else:
                data = self._need(n)
            if op == 8:
                raise OSError("websocket closed by server")
            if op == 9:
                self._frame(10, data)
                continue
            if op in (1, 0):
                msg += data
                if b0 & 0x80:
                    return msg.decode(errors="replace")


def ident_name(e):
    if not isinstance(e, dict):
        return ""
    d = e.get("decorations", {}).get("identity", {})
    return d.get("name") or e.get("name") or ""


def track_fields(item):
    title = ident_name(item)
    deco = item.get("decorations", {})  # Soloist 2.0 nests creators/parent here
    creators = deco.get("creators") or item.get("creators") or []
    artists = ", ".join(filter(None, (ident_name(c.get("entity", c)) if isinstance(c, dict) else "" for c in creators)))
    parent = deco.get("parent") or item.get("parent") or {}
    album = ident_name(parent.get("entity", parent)) if isinstance(parent, dict) else ""
    covers = item.get("decorations", {}).get("visual_identity", {}).get("cover", [])
    by_size = {c.get("size"): c.get("url") for c in covers if isinstance(c, dict)}
    cover = by_size.get("default") or by_size.get("large") or next(iter(by_size.values()), None)
    uri = item.get("uri") or item.get("id") or ""
    return title, artists, album, uri, cover


def follow_soloist(host, port, link, cmd_queue):
    last_uri, last_status = None, None
    while True:
        try:
            ws = Ws(host, port)
            log("connected to Soloist WebSocket")
            cmd_queue["ws"] = ws
            ws.send_json({"type": "command", "command": "get_state"})
            first = True
            while True:
                m = json.loads(ws.recv_text())
                if first:
                    log("soloist first message keys:", sorted(m.keys()))
                    first = False
                t = m.get("type")
                if t == "error":
                    log("soloist error:", m.get("message"))
                if t == "track_changed":
                    # this event's item can lack creators/parent: ask for the full state too
                    ws.send_json({"type": "command", "command": "get_state"})
                if t == "auth_state":
                    log("soloist login: logged_in=%s active=%s" % (m.get("logged_in"), m.get("is_active")))
                    if m.get("logged_in"):
                        ws.send_json({"type": "command", "command": "get_state"})
                elif t not in ("playback_state", "position_sync", "command_result"):
                    log("soloist event:", t)
                state = m.get("state", m) if t in ("command_result",) else m
                item = state.get("item")
                if isinstance(item, dict):
                    title, artists, album, uri, cover = track_fields(item)
                    key = (uri, title, artists)
                    if key != last_uri and title:
                        last_uri = key
                        log("now playing: %s - %s" % (artists, title))
                        link.send(META, "\n".join([title, artists, album, uri]).encode())
                        if cover:
                            threading.Thread(target=send_cover, args=(cover, link), daemon=True).start()
                status = state.get("status")
                if status in ("playing", "paused", "idle") and status != last_status:
                    last_status = status
                    link.send(STATE, bytes([1 if status == "playing" else 0]))
        except (OSError, ValueError) as e:
            cmd_queue["ws"] = None
            log("Soloist WebSocket: %s; retrying in 3 s" % e)
            time.sleep(3)


def send_cover(url, link):
    try:
        if not url.startswith("https://i.scdn.co/"):
            log("cover: unexpected host, skipped:", url)
            return
        with urllib.request.urlopen(url, timeout=10) as r:
            data = r.read(8 << 20)
        link.send(COVER, data)
    except OSError as e:
        log("cover fetch failed:", e)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ps5", required=True, help="console address, e.g. 192.0.2.10:9204")
    ap.add_argument("--sink", default="soloist_ps5")
    ap.add_argument("--ws", default="127.0.0.1:9090", help="Soloist --ws address")
    ap.add_argument("--test-wav")
    ap.add_argument("--pcm-sock", help="listen for PCM from the fake libpulse (SR_PULSE_OUT=unix:PATH)")
    a = ap.parse_args()

    cmd_queue = {"ws": None}
    soloist_cmd = {"next": "skip_next", "prev": "skip_prev", "pause": "pause", "resume": "play"}

    def on_command(c):
        log("payload says:", c)
        ws = cmd_queue["ws"]
        if c in soloist_cmd and ws is not None:
            try:
                ws.send_json({"type": "command", "command": soloist_cmd[c]})
            except OSError as e:
                log("command failed:", e)

    host, port = a.ps5.rsplit(":", 1)
    link = Ps5Link(host, int(port), on_command)
    if a.test_wav:
        link.send(META, b"Test track\nsoloist-bridge\n\ntest")
        play_wav(a.test_wav, link)
        return
    whost, wport = a.ws.rsplit(":", 1)
    threading.Thread(target=follow_soloist, args=(whost, int(wport), link, cmd_queue), daemon=True).start()
    if a.pcm_sock:
        read_socket(a.pcm_sock, link)
        return
    mod = ensure_sink(a.sink)
    try:
        capture(a.sink, link)
    finally:
        if mod:
            subprocess.run(["pactl", "unload-module", mod])


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
