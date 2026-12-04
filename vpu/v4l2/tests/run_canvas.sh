#!/bin/sh
# Board: ./run_canvas.sh [dir with a600.mjpg a1080.mjpg and t_canvas]   (T13b; no display needed, t_canvas -k)
# Writes $D/out/*.nv12; then on the host:  ./cmp_canvas.sh <file> <frames> 2x2 <sources...>   (see the cases below)
D=${1:-/mnt/vc8k/canvas}; cd $D || exit 1; mkdir -p out
dmesg -c >/dev/null
echo "== 1 source, cell 0 (the other cells stay black)";           ./t_canvas -k -n 10 -o out/c1.nv12 a600.mjpg
echo "== 4 sources 600/1080/600/1080";                              ./t_canvas -k -n 30 -o out/c4.nv12 a600.mjpg a1080.mjpg a600.mjpg a1080.mjpg
echo "== staged start, 1 frame each (late contexts must not erase the earlier cells)"
./t_canvas -k -l -n 1 -o out/c4l1.nv12 a600.mjpg a1080.mjpg a600.mjpg a1080.mjpg
echo "== 4 sources at 30 fps";                                      ./t_canvas -k -r 30 -n 90 -o out/c4r.nv12 a600.mjpg a1080.mjpg a600.mjpg a1080.mjpg
echo "== dmesg"; dmesg | grep -iE "timed out|BUG|WARN|Oops|cma|hantro" | tail -5
