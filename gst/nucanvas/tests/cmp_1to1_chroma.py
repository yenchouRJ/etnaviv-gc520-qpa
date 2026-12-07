#!/usr/bin/python3
# host: cmp_1to1_chroma.py DIR   (DIR has c_<WxH>.last and n_<WxH>.last copied from the board, see repro_1to1_chroma.sh)
# canvas frame: Y rows 0..bh-1, UV at row bh (bh = h rounded up to 16); plain decode copy by gst: tight, UV at row h.
import sys, glob, re
import numpy as np
d = sys.argv[1]; bad = 0
for f in sorted(glob.glob(d + "/c_*x*.last")):
    m = re.search(r"c_(\d+)x(\d+)\.last", f); w, h = int(m[1]), int(m[2]); bh = (h + 15) // 16 * 16
    c = np.fromfile(f, np.uint8); n = np.fromfile("%s/n_%dx%d.last" % (d, w, h), np.uint8)
    cy, cu = c[:w*h].reshape(h, w), c[w*bh:w*bh + w*h//2].reshape(h//2, w)
    ny, nu = n[:w*h].reshape(h, w), n[w*h:w*h*3//2].reshape(h//2, w)
    yb, ub = int((cy != ny).any(1).sum()), int((cu != nu).any(1).sum())
    ok = not yb and not ub; bad += not ok
    print("%dx%d: Y bad rows %d, UV bad rows %d  %s" % (w, h, yb, ub, "PASS" if ok else "FAIL"))
sys.exit(1 if bad else 0)
