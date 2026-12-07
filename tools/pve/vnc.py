#!/usr/bin/env python3
"""Minimal RFB/VNC client over PVE vncwebsocket with leaf-fingerprint pinning.

Usage:
  vnc.py <vmid> shot <out.png>          # capture screenshot
  vnc.py <vmid> type "<text>"           # type text (ASCII)
  vnc.py <vmid> key <keysym> ...        # press special keysyms (hex ok)
  vnc.py <vmid> ctrlb                   # Ctrl+B (iPXE prompt)
  vnc.py <vmid> seq '<json list>'       # sequence of ["type","..."],["key",hex],["sleep",s],["shot","path"]
"""
import sys, os, base64, struct, time, urllib.parse
import pve

SPECIAL = {"enter": 0xFF0D, "tab": 0xFF09, "esc": 0xFF1B, "backspace": 0xFF08,
           "ctrl": 0xFFE3, "shift": 0xFFE1, "alt": 0xFFE9, "up": 0xFF52,
           "down": 0xFF54, "left": 0xFF51, "right": 0xFF53, "f12": 0xFFC9,
           "delete": 0xFFFF, "home": 0xFF50, "end": 0xFF57, "space": 0x0020}


class VNC:
    def __init__(self, vmid):
        t = pve.login()
        cookie = "PVEAuthCookie=" + urllib.parse.quote(t["ticket"], safe="")
        status, js = pve.api("POST", f"/nodes/pve/qemu/{vmid}/vncproxy", {})
        if status != 200:
            raise SystemExit(f"vncproxy failed: {status} {js}")
        d = js["data"]
        port, ticket = d["port"], d["ticket"]
        self.vncticket = ticket
        path = (f"/api2/json/nodes/pve/qemu/{vmid}/vncwebsocket"
                f"?port={port}&vncticket={urllib.parse.quote(ticket, safe='')}")
        c = pve.PinnedHTTPSConnection(pve.HOST, pve.PORT)
        c.connect()  # fingerprint verified before any byte
        self.sock = c.sock
        key = base64.b64encode(os.urandom(16)).decode()
        req = (f"GET {path} HTTP/1.1\r\nHost: {pve.HOST}:{pve.PORT}\r\n"
               f"Upgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
               f"Cookie: {cookie}\r\n\r\n")
        self.sock.sendall(req.encode())
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            ch = self.sock.recv(4096)
            if not ch:
                raise SystemExit("closed during upgrade")
            self.buf += ch
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        if b"101" not in head.split(b"\r\n")[0]:
            raise SystemExit("upgrade failed: " + head.decode(errors="replace"))
        self.sock.settimeout(15)
        self._handshake()

    # ---- websocket byte-stream layer ----
    def _sock_read(self, n):
        data = b""
        while len(data) < n:
            ch = self.sock.recv(n - len(data))
            if not ch:
                raise SystemExit("eof")
            data += ch
        return data

    def _ws_fill(self):
        hdr = self._sock_read(2)
        op = hdr[0] & 0x0F
        masked = hdr[1] & 0x80
        ln = hdr[1] & 0x7F
        if ln == 126:
            ln = struct.unpack(">H", self._sock_read(2))[0]
        elif ln == 127:
            ln = struct.unpack(">Q", self._sock_read(8))[0]
        mk = self._sock_read(4) if masked else b""
        pl = self._sock_read(ln)
        if masked:
            pl = bytes(b ^ mk[i % 4] for i, b in enumerate(pl))
        if op == 0x9:
            self._send_frame(0xA, pl)
            return self._ws_fill()
        if op == 0x8:
            raise SystemExit("ws close")
        self.buf += pl

    def _recv(self, n):
        while len(self.buf) < n:
            self._ws_fill()
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _send_frame(self, op, data):
        mask = os.urandom(4)
        n = len(data)
        h = bytes([0x80 | op])
        if n < 126:
            h += bytes([0x80 | n])
        elif n < 65536:
            h += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            h += bytes([0x80 | 127]) + struct.pack(">Q", n)
        self.sock.sendall(h + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _send(self, data):
        self._send_frame(0x2, data)

    # ---- RFB ----
    def _handshake(self):
        ver = self._recv(12)
        self._send(b"RFB 003.008\n")
        nsec = self._recv(1)[0]
        if nsec == 0:
            ln = struct.unpack(">I", self._recv(4))[0]
            raise SystemExit("server refused: " + self._recv(ln).decode())
        secs = list(self._recv(nsec))
        print("security types:", secs, file=sys.stderr)
        if 1 in secs:
            self._send(bytes([1]))
        elif 2 in secs:
            self._send(bytes([2]))
            chal = self._recv(16)
            import pyDes
            pw = self.vncticket.encode()[:8].ljust(8, b"\0")
            pw = bytes(int(f"{b:08b}"[::-1], 2) for b in pw)
            des = pyDes.des(pw, pyDes.ECB)
            self._send(des.encrypt(chal[:8]) + des.encrypt(chal[8:]))
        else:
            raise SystemExit(f"unsupported security: {secs}")
        res = struct.unpack(">I", self._recv(4))[0]
        if res != 0:
            raise SystemExit(f"auth failed: {res}")
        self._send(bytes([1]))  # shared
        si = self._recv(24)
        self.w, self.h = struct.unpack(">HH", si[:4])
        pf = si[4:20]
        self.bpp = pf[0]
        namelen = struct.unpack(">I", si[20:24])[0]
        self.name = self._recv(namelen).decode(errors="replace")
        print(f"fb {self.w}x{self.h} bpp={self.bpp} name={self.name}", file=sys.stderr)
        # force 32bpp RGBX (R shift0, G shift8, B shift16, little-endian)
        pf = struct.pack(">BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 0, 8, 16)
        self._send(struct.pack(">B3x", 0) + pf)
        # encodings: raw(0), copyrect(1), hextile(5), zrle(16), tight(7)
        encs = [0, 1, 5, 16]
        self._send(struct.pack(">BBH", 2, 0, len(encs)) + b"".join(struct.pack(">i", e) for e in encs))

    def key(self, ks, down=True):
        self._send(struct.pack(">BBHI", 4, 1 if down else 0, 0, ks))

    SHIFTED = {"!":"1","@":"2","#":"3","$":"4","%":"5","^":"6","&":"7","*":"8","(":"9",")":"0",
               "_":"-","+":"=","{":"[","}":"]","|":"\\",":":";","\"":"'","<":",",">":".","?":"/","~":"`"}
    def type_str(self, s):
        for ch in s:
            if ch in self.SHIFTED:
                base = ord(self.SHIFTED[ch])
                self.key(0xFFE1, True); self.key(base, True); self.key(base, False); self.key(0xFFE1, False)
                continue
            ks = ord(ch)
            self.key(ks, True)
            time.sleep(0.06)
            self.key(ks, False)
            time.sleep(0.06)

    def pointer(self, x, y, mask=0):
        self._send(struct.pack(">BBHH", 5, mask & 0xff, int(x) & 0xffff, int(y) & 0xffff))

    def click(self, x, y, btn=1):
        m = 1 << (btn - 1)
        self.pointer(x, y, 0)
        time.sleep(0.15)
        self.pointer(x, y, m)
        time.sleep(0.2)
        self.pointer(x, y, 0)
        time.sleep(0.2)

    def tap(self, ks):
        self.key(ks, True)
        time.sleep(0.03)
        self.key(ks, False)
        time.sleep(0.03)

    def ctrlb(self):
        self.key(SPECIAL["ctrl"], True)
        self.tap(ord("b"))
        self.key(SPECIAL["ctrl"], False)

    def screenshot(self, path):
        self._send(struct.pack(">BBHHHH", 3, 0, 0, 0, self.w, self.h))
        while True:
            mt = self._recv(1)[0]
            if mt == 0:
                break
            if mt == 2:
                continue
            if mt == 3:
                ln = struct.unpack(">I", self._recv(4))[0]
                self._recv(ln)
                continue
            raise SystemExit(f"unexpected msg {mt}")
        self._recv(1)
        nrect = struct.unpack(">H", self._recv(2))[0]
        from PIL import Image
        img = Image.new("RGB", (self.w, self.h), (0, 0, 0))
        for _ in range(nrect):
            x, y, rw, rh, enc = struct.unpack(">HHHHi", self._recv(12))
            if enc == 0:
                data = self._recv(rw * rh * 4)
                tile = Image.frombytes("RGB", (rw, rh), data, "raw", "RGBX")
                img.paste(tile, (x, y))
            elif enc == 1:  # copyrect
                sx, sy = struct.unpack(">HH", self._recv(4))
                region = img.crop((sx, sy, sx + rw, sy + rh))
                img.paste(region, (x, y))
            else:
                raise SystemExit(f"unsupported encoding {enc} (need raw/copyrect)")
        img.save(path)
        return path


def main():
    vmid = sys.argv[1]
    act = sys.argv[2]
    v = VNC(vmid)
    if act == "shot":
        time.sleep(0.3)
        print(v.screenshot(sys.argv[3]))
    elif act == "type":
        v.type_str(sys.argv[3])
        time.sleep(0.3)
        print("typed")
    elif act == "key":
        for a in sys.argv[3:]:
            ks = int(a, 16) if a.startswith("0x") else SPECIAL.get(a, ord(a))
            v.tap(ks)
            time.sleep(0.05)
        print("keys sent")
    elif act == "ctrlb":
        v.ctrlb()
        time.sleep(0.5)
        print("ctrl+b sent")
    elif act == "seq":
        import json
        for step in json.loads(sys.argv[3]):
            op = step[0]
            if op == "type":
                v.type_str(step[1])
            elif op == "key":
                ks = step[1] if isinstance(step[1], int) else SPECIAL[step[1]]
                v.tap(ks)
            elif op == "ctrlb":
                v.ctrlb()
            elif op == "sleep":
                time.sleep(step[1])
            elif op == "ctrltab":
                v.key(SPECIAL["ctrl"], True)
                v.tap(SPECIAL["tab"])
                v.key(SPECIAL["ctrl"], False)
                time.sleep(0.5)
            elif op == "click":
                v.click(int(step[1]), int(step[2]))
                time.sleep(0.4)
            elif op == "shot":
                v.screenshot(step[1])
                print("shot:", step[1])
        print("seq done")


if __name__ == "__main__":
    main()