#!/bin/sh
# host-side checks of run_t1.sh results: cmp_t1.sh <dir with out/ copied from the board>
D=${1:-out}
/usr/bin/python3 - "$D" <<'PY'
import sys, subprocess, numpy as np
d = sys.argv[1]; fails = 0
def nv12(path, w, h, stride=None, bh=None, n=None):
    stride = stride or w; bh = bh or h
    a = np.fromfile(path, np.uint8); fs = stride*bh*3//2; n = len(a)//fs
    a = a[:n*fs].reshape(n, fs)
    return a[:, :stride*bh].reshape(n, bh, stride)[:, :h, :w], a[:, stride*bh:].reshape(n, bh//2, stride)[:, :h//2, :w]
def psnr(a, b):
    m = np.mean((a.astype(float)-b.astype(float))**2)
    return 99 if m == 0 else 10*np.log10(255*255/m)
def check(name, ok, msg=""):
    global fails
    print(("PASS " if ok else "FAIL ")+name+" "+msg)
    fails += (not ok)

# a: 2x2 native, bit exact
W, H, BH, CW, CH = 1024, 608, 608, 512, 304
ay, auv = nv12(d+"/a.nv12", W, H)
check("a frames", len(ay) == 20, "%d" % len(ay))
for i, (x, y) in enumerate([(0,0),(CW,0),(0,CH),(CW,CH)]):
    sy, suv = nv12("%s/src%d.nv12" % (d, i), CW, CH)
    n = min(len(sy), len(ay))
    ok = np.array_equal(ay[:n, y:y+CH, x:x+CW], sy[:n]) and np.array_equal(auv[:n, y//2:(y+CH)//2, x:x+CW], suv[:n])
    check("a cell %d bit exact" % i, ok)

# b: gaps are the background, cells close to ffmpeg
W, H = 640, 480
by, buv = nv12(d+"/b.nv12", W, H)
r, g, b = 255, 0, 0
ey = int(((66*r+129*g+25*b+128) >> 8)+16); eu = int(((-38*r-74*g+112*b+128) >> 8)+128); ev = int(((112*r-94*g-18*b+128) >> 8)+128)
mask = np.ones((H, W), bool)
for (x, y, w, h) in [(16,16,288,160), (336,240,288,224)]:
    mask[y:y+h, x:x+w] = False
check("b gaps Y = bg", bool(np.all(by[:, mask] == ey)), "Y=%d" % ey)
um = np.ones((H//2, W//2), bool)
for (x, y, w, h) in [(16,16,288,160), (336,240,288,224)]:
    um[y//2:(y+h)//2, x//2:(x+w)//2] = False
u = buv[:, :, 0::2]; v = buv[:, :, 1::2]
check("b gaps U,V = bg", bool(np.all(u[:, um] == eu) and np.all(v[:, um] == ev)), "U=%d V=%d" % (eu, ev))
for name, srcfile, pf, sw, sh, (x, y, w, h) in [("i420 640x360 -> 288x160", "srcb0.i420", "yuv420p", 640, 360, (16,16,288,160)),
                                                ("bgrx 200x200 -> 288x224", "srcb1.bgrx", "bgr0", 200, 200, (336,240,288,224))]:
    ref = subprocess.run(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pix_fmt", pf, "-s", "%dx%d" % (sw, sh), "-i", d+"/"+srcfile,
                          "-vf", "scale=%d:%d:flags=bicubic,format=nv12" % (w, h), "-f", "rawvideo", "-"], capture_output=True).stdout
    ra = np.frombuffer(ref, np.uint8); fs = w*h*3//2; n = len(ra)//fs
    ry = ra[:n*fs].reshape(n, fs)[:, :w*h].reshape(n, h, w)
    m = min(n, len(by)); p = min(psnr(by[i, y:y+h, x:x+w], ry[i]) for i in range(m))
    check("b cell " + name, p > 30, "min PSNR-Y %.1f dB over %d frames" % (p, m))
# c: dumb/dmabuf canvas gives the same pixels as the system-memory one
check("c dumb == system", open(d+"/a.nv12","rb").read() == open(d+"/c.nv12","rb").read())

# d: invalid layouts rejected with a reason
for n, why in [("overlap","overlaps"), ("outside","outside the canvas"), ("oddx","even"), ("width7","multiple of 8")]:
    t = open("%s/d_%s.log" % (d, n)).read()
    check("d %s rejected" % n, "invalid cell layout" in t and why in t)
t = open(d+"/d_unset.log").read()
check("d unset cell = whole canvas overlaps", "invalid cell layout" in t)

# e: early EOS keeps the last picture
W, H, CW, CH = 1024, 608, 512, 304
ey, _ = nv12(d+"/e.nv12", W, H)
sy, _ = nv12(d+"/src1.nv12", CW, CH)
check("e frames", len(ey) == 20, "%d" % len(ey))
check("e cell 1 follows source then holds", all(np.array_equal(ey[f, :CH, CW:], sy[f if f < 7 else 6]) for f in range(20)))
sys.exit(1 if fails else 0)
PY
