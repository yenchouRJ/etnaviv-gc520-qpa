#!/bin/sh
# host-side checks of run_t3.sh: cmp_t3.sh <out3 copied from the board>. Same method as cmp_t2.sh (row based, final frame exact).
D=${1:-out3}
/usr/bin/python3 - "$D" <<'PY'
import sys, numpy as np
d = sys.argv[1]; fails = 0
CW, BH = 1024, 608
def canvas(p):
    a = np.fromfile(p, np.uint8); fs = CW*BH*3//2; n = len(a)//fs
    a = a[:n*fs].reshape(n, BH*3//2, CW); return a[:, :BH], a[:, BH:]
def ref(s):
    a = np.fromfile(d+"/ref_%s.nv12" % s, np.uint8).reshape(-1, 456, 512); return a[:, :304], a[:, 304:]
def check(name, ok, msg=""):
    global fails
    print(("PASS " if ok else "FAIL ")+name+" "+msg); fails += (not ok)
def rowset(R):
    return [set(R[:, i].tobytes()[k*R.shape[2]:(k+1)*R.shape[2]] for k in range(R.shape[0])) for i in range(R.shape[1])]
def cell(name, Y, UV, x, y, r):
    RY, RUV = r
    sy, suv = rowset(RY), rowset(RUV)
    tot = ok = 0
    for f in range(Y.shape[0]):
        for i in range(0, 304, 3):
            tot += 1; ok += Y[f, y+i, x:x+512].tobytes() in sy[i]
        for i in range(0, 152, 3):
            tot += 1; ok += UV[f, y//2+i, x:x+512].tobytes() in suv[i]
    check(name+" rows are reference rows", ok >= 0.98*tot, "%d/%d" % (ok, tot))
    check(name+" final frame exact", np.array_equal(Y[-1, y:y+304, x:x+512], RY[-1]) and np.array_equal(UV[-1, y//2:y//2+152, x:x+512], RUV[-1]))
R = {s: ref(s) for s in ("s9", "s6", "s3")}
check("ref frames", [len(R[s][0]) for s in ("s9", "s6", "s3")] == [120, 120, 30], str([len(R[s][0]) for s in R]))
Y, UV = canvas(d+"/a.nv12")
check("a frames", len(Y) >= 120, str(len(Y)))
cell("a cell0", Y, UV, 0, 0, R["s9"])
t = open(d+"/a.log", errors="replace").read()
check("a canvas mode used", "Canvas mode: cell 512x304" in t)
Y, UV = canvas(d+"/b.nv12")
for c, (x, y, s) in enumerate([(0, 0, "s9"), (512, 0, "s6"), (0, 304, "s3"), (512, 304, "s9")]):
    cell("b cell%d (%s)" % (c, s), Y, UV, x, y, R[s])
Y, UV = canvas(d+"/c.nv12")
cell("c cell0 (h264 s9)", Y, UV, 0, 0, R["s9"])
cell("c cell2 (h264 s6)", Y, UV, 0, 304, R["s6"])
for c, (x, y) in enumerate([(512, 0), (512, 304)]):
    check("c cell%d (mjpeg) has a picture" % (2*c+1), np.count_nonzero(Y[-1, y:y+304, x:x+512] != 55) > 0.5*512*304)
t = open(d+"/d.log", errors="replace").read()
check("d B-frames refused", "without output reordering" in t)
sys.exit(1 if fails else 0)
PY
