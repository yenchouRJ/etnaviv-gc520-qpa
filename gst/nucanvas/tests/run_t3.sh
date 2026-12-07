#!/bin/sh
# T3 (board): H.264 decoders (stateless v4l2slh264dec, patched gst-plugins-bad 1.22.9) write into the canvas.
# Needs next to this directory: h264/s9.mp4 (1024x600 baseline), h264/s6.mp4 (1080p baseline), h264/s3.mp4 (640x480 main, 30 frames),
# h264/s7.mp4 (1024x600 high with B-frames, must be refused) = vpu/videos/*.h264 wrapped with
# `ffmpeg -framerate 30 -i x.h264 -c copy x.mp4` (s9 with -frames:v 120), ../m_1024x600.avi, and libgstv4l2codecs.so (patched) +
# libgstvideo4linux2.so (patched good) + libgstnucanvas.so in the current directory.
cd "$(dirname "$0")"
export GST_PLUGIN_PATH=$PWD
OUT=${OUT:-$PWD/out3}; rm -rf $OUT; mkdir -p $OUT
H() { echo "filesrc location=../h264/$1.mp4 ! qtdemux ! h264parse ! v4l2slh264dec"; }
GL="gst-launch-1.0 -e"
settle() { sync; echo 3 > /proc/sys/vm/drop_caches; sleep 1; }
settle
NV12="video/x-raw,format=NV12,width=512,height=304"
for s in s9 s6 s3; do
  $GL $(H $s) ! $NV12 ! filesink buffer-mode=unbuffered location=$OUT/ref_$s.nv12 >$OUT/ref_$s.log 2>&1; echo "ref_$s rc=$?"; settle
done
CELLS="sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 sink_1::xpos=512 sink_1::ypos=0 sink_1::width=512 sink_1::height=304 \
sink_2::xpos=0 sink_2::ypos=304 sink_2::width=512 sink_2::height=304 sink_3::xpos=512 sink_3::ypos=304 sink_3::width=512 sink_3::height=304"

# a: one H.264 stream
GST_DEBUG=nucanvas:4,v4l2codecs-h264dec:4 $GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb dump-file=$OUT/a.nv12 $CELLS \
  c. ! fakesink sync=true $(H s9) ! c.sink_0 >$OUT/a.log 2>&1
echo "a rc=$?"; settle
# b: four H.264 streams (two sizes + a 30 frame one)
$GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb dump-file=$OUT/b.nv12 $CELLS c. ! fakesink sync=true \
  $(H s9) ! c.sink_0 $(H s6) ! c.sink_1 $(H s3) ! c.sink_2 $(H s9) ! c.sink_3 >$OUT/b.log 2>&1
echo "b rc=$?"; settle
# c: two H.264 + two MJPEG
$GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb dump-file=$OUT/c.nv12 $CELLS c. ! fakesink sync=true \
  $(H s9) ! c.sink_0 filesrc location=../m_1024x600.avi ! avidemux ! jpegparse ! v4l2jpegdec ! c.sink_1 \
  $(H s6) ! c.sink_2 filesrc location=../m_1920x1080.avi ! avidemux ! jpegparse ! v4l2jpegdec ! c.sink_3 >$OUT/c.log 2>&1
echo "c rc=$?"; settle
# d: B-frames: refused with a message (the pictures would be shown in decode order)
$GL nucanvas name=c width=1024 height=608 memory=dumb $CELLS c. ! fakesink sync=true $(H s7) ! c.sink_0 >$OUT/d.log 2>&1
echo "d rc=$? (expected non-zero)"; settle
ls -l $OUT
