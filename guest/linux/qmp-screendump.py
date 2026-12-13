#!/usr/bin/env python3
"""Host helper: serve screenshot requests from the guest. Guest creates
/results/<name>.req; we QMP `screendump` to <results>/<name>.ppm and create <name>.done.
usage: qmp-screendump.py <qmp.sock> <results-dir>"""
import json, os, socket, sys, time

sock_path, rdir = sys.argv[1:3]
s = None
for _ in range(600):
    try:
        s = socket.socket(socket.AF_UNIX); s.connect(sock_path); break
    except OSError:
        s = None; time.sleep(0.2)
if not s:
    sys.exit(0)
f = s.makefile("rw")
f.readline()
def cmd(c, **a):
    f.write(json.dumps({"execute": c, "arguments": a}) + "\n"); f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            return r
cmd("qmp_capabilities")
while True:
    for n in os.listdir(rdir):
        if n.endswith(".req"):
            base = os.path.join(rdir, n[:-4])
            os.rename(base + ".req", base + ".req.taken")
            r = cmd("screendump", filename=base + ".ppm")
            open(base + ".done", "w").write(json.dumps(r))
    time.sleep(0.2)
