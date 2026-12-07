#!/bin/sh
# Board: a cell of exactly the source size (1:1 PP) for heights 600 and 1080 (8 mod 16) and 720 (control).
# Keeps the last frame of the canvas dump (c_*) and of the plain decode (n_*) in $O; check on the host with cmp_1to1_chroma.py.
# Note: the plain decode that gst hands to filesink is a copy with the TIGHT layout (chroma right after h luma rows);
# the canvas has the buffer layout (chroma after bh = h rounded up to 16 rows).
cd "$(dirname "$0")"; export GST_PLUGIN_PATH=$PWD; O=${OUT:-/mnt/vc8k/canvas/o}; mkdir -p $O
settle() { sync; echo 3 > /proc/sys/vm/drop_caches; sleep 1; }
for s in 1024x600 1280x720 1920x1080; do
  w=${s%x*}; h=${s#*x}; bh=$(( (h+15)/16*16 )); fs=$(( w*bh*3/2 ))
  gst-launch-1.0 -q -e nucanvas name=c width=$w height=$bh memory=dumb dump-file=$O/c.nv12 sink_0::width=$w sink_0::height=$h \
    c. ! fakesink sync=true filesrc location=../m_$s.avi ! avidemux ! jpegparse ! v4l2jpegdec ! c.sink_0 >/dev/null 2>&1
  tail -c $fs $O/c.nv12 > $O/c_$s.last; rm -f $O/c.nv12; settle
  gst-launch-1.0 -q -e filesrc location=../m_$s.avi ! avidemux ! jpegparse ! v4l2jpegdec ! video/x-raw,format=NV12 \
    ! filesink buffer-mode=unbuffered location=$O/n.nv12 >/dev/null 2>&1
  tail -c $fs $O/n.nv12 > $O/n_$s.last; rm -f $O/n.nv12; settle
done
echo done
