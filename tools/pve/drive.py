#!/usr/bin/env python3
import sys, os, time, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vncj

LOG = "/tmp/pointer.json"
plan = json.load(open(sys.argv[1]))
v = vncj.VNC("105")
rec = []
cx, cy = 512, 400


def logpos(t, x, y):
    rec.append([round(t, 3), x, y])
    json.dump(rec, open(LOG, "w"))


for step in plan:
    kind = step[0]
    if kind == "wait":
        time.sleep(step[1]); continue
    if kind == "click":
        x, y = step[1], step[2]
        for i in range(1, 11):
            v.pointer(cx + (x - cx) * i // 10, cy + (y - cy) * i // 10, 0)
            time.sleep(0.04)
        cx, cy = x, y
        logpos(time.time(), x, y)
        time.sleep(0.25)
        v.pointer(x, y, 1)
        time.sleep(0.3)
        v.pointer(x, y, 0)
        time.sleep(0.4)
        print("click", x, y, flush=True)
print("done")
