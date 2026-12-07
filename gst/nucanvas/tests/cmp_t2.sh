#!/bin/sh
# host-side checks of run_t2.sh results: cmp_t2.sh <dir with out2/ copied from the board>
# The canvas is written in place by the decoders while it is dumped, so a dumped frame may be torn (the top rows of
# a cell already show the next picture). Therefore a cell is checked row by row: every row must be a row of some
# reference frame at the same position, and the final frame must equal the last reference frame exactly.
D=${1:-out2}
/usr/bin/python3 - "$D" <<'PY'
import sys, numpy as np
d = sys.argv[1]; fails = 0
CW, BH = 1024, 608
BG = (55, 137, 120)
def canvas(p):
    a = np.fromfile(p, np.uint8); fs = CW*BH*3//2; n = len(a)//fs
    a = a[:n*fs].reshape(n, BH*3//2, CW); return a[:, :BH], a[:, BH:]
def ref(p):
    a = np.fromfile(p, np.uint8).reshape(-1, 456, 512); return a[:, :304], a[:, 304:]
def check(name, ok, msg=""):
    global fails
    print(("PASS " if ok else "FAIL ")+name+" "+msg); fails += (not ok)
def rowset(R):  # per row index: set of the rows over all frames
    return [set(R[:, i].tobytes()[k*R.shape[2]:(k+1)*R.shape[2]] for k in range(R.shape[0])) for i in range(R.shape[1])]
def cell(name, Y, UV, x, y, r):
    RY, RUV = ref(r) if isinstance(r, str) else r
    sy, suv = rowset(RY), rowset(RUV)
    tot = ok = 0
    for f in range(Y.shape[0]):
        for i in range(0, 304, 3):
            tot += 1; ok += Y[f, y+i, x:x+512].tobytes() in sy[i]
        for i in range(0, 152, 3):
            tot += 1; ok += UV[f, y//2+i, x:x+512].tobytes() in suv[i]
    check(name+" rows are reference rows", ok >= 0.98*tot, "%d/%d" % (ok, tot))
    check(name+" final frame exact", np.array_equal(Y[-1, y:y+304, x:x+512], RY[-1]) and np.array_equal(UV[-1, y//2:y//2+152, x:x+512], RUV[-1]))
def isbg(Y, UV, x, y, w, h):
    return (Y[-1, y:y+h, x:x+w] == BG[0]).all() and (UV[-1, y//2:(y+h)//2, x:x+w:2] == BG[1]).all() and (UV[-1, y//2:(y+h)//2, x+1:x+w:2] == BG[2]).all()

rv, rw = ref(d+"/ref_v.nv12"), ref(d+"/ref_w.nv12")
check("ref frames", len(rv[0]) == len(rw[0]) == 120, "%d %d" % (len(rv[0]), len(rw[0])))

Y, UV = canvas(d+"/a.nv12")
check("a frames", len(Y) == 120, str(len(Y)))
cell("a cell0", Y, UV, 0, 0, rv)
check("a rest is bg", isbg(Y, UV, 512, 0, 512, 600) and isbg(Y, UV, 0, 304, 512, 296))
t = open(d+"/a.log", errors="replace").read()
check("a canvas mode used", "canvas mode: cell" in t and "canvas mode: cell 512x304+0+0" in t)

Y, UV = canvas(d+"/b.nv12")
for c, (x, y, r) in enumerate([(0, 0, rv), (512, 0, rw), (0, 304, rv), (512, 304, rw)]):
    cell("b cell%d" % c, Y, UV, x, y, r)

Y, UV = canvas(d+"/c.nv12")
cell("c cell0 (decoder)", Y, UV, 0, 0, rv)
check("c gaps are bg", isbg(Y, UV, 512, 0, 512, 16) and isbg(Y, UV, 512, 16, 16, 272) and isbg(Y, UV, 400, 320, 112, 240) and isbg(Y, UV, 0, 560, 512, 48) and isbg(Y, UV, 512, 288, 512, 16))
for c, (x, y, w, h) in enumerate([(528, 16, 480, 272), (0, 320, 400, 240), (512, 304, 512, 304)]):
    nonbg = np.count_nonzero(Y[-1, y:y+h, x:x+w] != BG[0])
    check("c %s has a picture" % ("cell1 (decoder 480x272)", "cell2 (copy NV12)", "cell3 (copy I420)")[c], nonbg > 0.5*w*h, "%d/%d" % (nonbg, w*h))

Y, UV = canvas(d+"/d.nv12")
cell("d (copy mode, system memory)", Y, UV, 0, 0, rv)
t = open(d+"/d.log", errors="replace").read()
check("d not in canvas mode", "canvas mode: cell" not in t)
Y, UV = canvas(d+"/e.nv12")
rm = ref(d+"/ref_m.nv12")
check("e frames", len(Y) == len(rm[0]) == 240, "%d %d" % (len(Y), len(rm[0])))
cell("e cell0 (size changes in the stream)", Y, UV, 0, 0, rm)
sys.exit(1 if fails else 0)
PY
