#!/usr/bin/env python3
"""Full-frame VNC recorder for LAN-linked PVE (fast, ~5 fps)."""
import os, sys, time, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vnc

VMID = sys.argv[1] if len(sys.argv) > 1 else "105"
OUT = sys.argv[2] if len(sys.argv) > 2 else "/srv/fr"
TICK = float(sys.argv[3]) if len(sys.argv) > 3 else 0.18
os.makedirs(OUT, exist_ok=True)
STOP = "/tmp/rec.stop"
if os.path.exists(STOP):
    os.remove(STOP)

v = vnc.VNC(VMID)
t0 = time.time()
ts = []
n = 0
last = None
while not os.path.exists(STOP):
    p = os.path.join(OUT, "%06d.png" % n)
    v.screenshot(p)
    ts.append(round(time.time() - t0, 3))
    if last and os.path.getsize(p) == last:
        pass
    last = os.path.getsize(p)
    n += 1
    with open("/tmp/rec.state", "w") as f:
        json.dump({"frames": n, "elapsed": round(time.time() - t0, 1),
                   "fps": round(n / (time.time() - t0), 2)}, f)
    if n % 10 == 0:
        with open("/tmp/rec.ts", "w") as f:
            json.dump(ts, f)
    sl = TICK - (time.time() - t0 - ts[-1])
    if sl > 0:
        time.sleep(sl)
with open("/tmp/rec.ts", "w") as f:
    json.dump(ts, f)
print("frames=%d elapsed=%.1f fps=%.2f" % (n, time.time() - t0, n / (time.time() - t0)))
