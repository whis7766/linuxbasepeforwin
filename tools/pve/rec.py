#!/usr/bin/env python3
"""Tick-based incremental VNC recorder (raw/copyrect/hextile/zlib decode)."""
import os, sys, time, struct, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vncj
from PIL import Image

VMID = sys.argv[1] if len(sys.argv) > 1 else "105"
OUT = sys.argv[2] if len(sys.argv) > 2 else "/tmp/fr"
TICK = float(sys.argv[3]) if len(sys.argv) > 3 else 0.7
os.makedirs(OUT, exist_ok=True)
STOP = "/tmp/rec.stop"
if os.path.exists(STOP):
    os.remove(STOP)

v = vncj.VNC(VMID)
img = Image.new("RGB", (v.w, v.h), (0, 0, 0))
v.sock.settimeout(3)


def pump(budget, img):
    """read pending framebuffer updates for up to budget seconds; return changed"""
    end = time.time() + budget
    changed = False
    first = True
    if not pump.firstdone:
        v._send(struct.pack(">BBHHHH", 3, 0, 0, 0, v.w, v.h))
        pump.firstdone = True
        v.sock.settimeout(budget + 10)
    else:
        v._send(struct.pack(">BBHHHH", 3, 1, 0, 0, v.w, v.h))
        v.sock.settimeout(max(0.4, budget))
    while True:
        if time.time() > end and changed:
            break
        try:
            mt = v._recv(1)[0]
        except (TimeoutError, OSError):
            break
        if mt == 2:
            continue
        if mt == 3:
            ln = struct.unpack(">I", v._recv(4))[0]
            v._recv(ln)
            continue
        if mt != 0:
            break
        v._recv(1)
        nrect = struct.unpack(">H", v._recv(2))[0]
        for _ in range(nrect):
            x, y, rw, rh, enc = struct.unpack(">HHHHi", v._recv(12))
            if enc == 0:
                img.paste(Image.frombytes("RGB", (rw, rh), v._recv(rw * rh * 4), "raw", "RGBX"), (x, y))
            elif enc == 1:
                sx, sy = struct.unpack(">HH", v._recv(4))
                img.paste(img.crop((sx, sy, sx + rw, sy + rh)), (x, y))
            elif enc == 6:
                import zlib
                ln = struct.unpack(">I", v._recv(4))[0]
                raw = zlib.decompress(v._recv(ln))
                img.paste(Image.frombytes("RGB", (rw, rh), raw, "raw", "RGBX"), (x, y))
            elif enc == 5:
                v._hextile(img, x, y, rw, rh)
            else:
                return changed
            changed = True
    return changed


pump.firstdone = False
t0 = time.time()
n = 0
last = time.time()
ts = []
STAMP = "/tmp/rec.ts"
while not os.path.exists(STOP):
    ch = pump(TICK, img)
    p = os.path.join(OUT, "%06d.png" % n)
    ts.append(time.time() - t0)
    if ch:
        img.save(p)
    else:
        try:
            os.link(os.path.join(OUT, "%06d.png" % (n - 1)), p)
        except Exception:
            img.save(p)
    n += 1
    with open("/tmp/rec.state", "w") as f:
        json.dump({"frames": n, "elapsed": round(time.time() - t0, 1)}, f)
    if n % 20 == 0:
        with open(STAMP, "w") as f:
            json.dump(ts, f)
with open(STAMP, "w") as f:
    json.dump(ts, f)
print("frames=%d elapsed=%.1f" % (n, time.time() - t0))
