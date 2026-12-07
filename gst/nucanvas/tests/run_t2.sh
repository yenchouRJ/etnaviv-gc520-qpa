#!/bin/sh
# T2 (board): MJPEG decoders write into the canvas themselves (canvas mode, patched v4l2videodec).
# Needs ../m_1024x600.avi, ../m_1920x1080.avi and ../mixed.avi (MJPEG in AVI; the first two from vpu/v4l2/jpeg/build/mj, mixed.avi =
# ffmpeg -framerate 30 -i f_%03d.jpg -c copy of the frames of mixed.mjpg) next to this directory and
# libgstvideo4linux2.so (patched, gst-plugins-good 1.22.9) + libgstnucanvas.so in the current directory.
cd "$(dirname "$0")"
export GST_PLUGIN_PATH=$PWD
OUT=${OUT:-$PWD/out2}; rm -rf $OUT; mkdir -p $OUT
V1="filesrc location=../m_1024x600.avi ! avidemux ! jpegparse ! v4l2jpegdec"
V2="filesrc location=../m_1920x1080.avi ! avidemux ! jpegparse ! v4l2jpegdec"
GL="gst-launch-1.0 -e"
# the dumps fill the page cache, which also lives in CMA: write it out and drop it, else opening the next decoder
# (contiguous CMA buffers) can fail with ENOMEM
settle() { sync; echo 3 > /proc/sys/vm/drop_caches; sleep 1; }
settle
NV12="video/x-raw,format=NV12,width=512,height=304"

# references: the same decoder + PP scaling to the cell size without a canvas (must be bit exact with canvas mode)
$GL $V1 ! $NV12 ! filesink buffer-mode=unbuffered location=$OUT/ref_v.nv12 >$OUT/ref_v.log 2>&1; echo "ref_v rc=$?"
$GL $V2 ! $NV12 ! filesink buffer-mode=unbuffered location=$OUT/ref_w.nv12 >$OUT/ref_w.log 2>&1; echo "ref_w rc=$?"

G4="sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 sink_1::xpos=512 sink_1::ypos=0 sink_1::width=512 sink_1::height=304 \
sink_2::xpos=0 sink_2::ypos=304 sink_2::width=512 sink_2::height=304 sink_3::xpos=512 sink_3::ypos=304 sink_3::width=512 sink_3::height=304"

# a: one source, canvas of the source size (1024x600: the S_FMT size equals the coded size)
GST_DEBUG=nucanvas:4,v4l2videodec:4 $GL nucanvas name=c width=1024 height=600 bg=0x203040 memory=dumb dump-file=$OUT/a.nv12 \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 c. ! fakesink sync=true $V1 ! c.sink_0 >$OUT/a.log 2>&1
echo "a rc=$?"; settle

# b: four decoders, 2x2 (two sizes)
$GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb dump-file=$OUT/b.nv12 $G4 c. ! fakesink sync=true \
  $V1 ! c.sink_0 $V2 ! c.sink_1 $V1 ! c.sink_2 $V2 ! c.sink_3 >$OUT/b.log 2>&1
echo "b rc=$?"; settle

# c: mixed, two decoders (canvas mode) and two videotestsrc (copy mode), gaps between the cells
$GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb dump-file=$OUT/c.nv12 \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 sink_1::xpos=528 sink_1::ypos=16 sink_1::width=480 sink_1::height=272 \
  sink_2::xpos=0 sink_2::ypos=320 sink_2::width=400 sink_2::height=240 sink_3::xpos=512 sink_3::ypos=304 sink_3::width=512 sink_3::height=304 \
  c. ! fakesink sync=true \
  $V1 ! c.sink_0 \
  videotestsrc num-buffers=100 pattern=smpte ! video/x-raw,format=NV12,width=400,height=240,framerate=30/1 ! c.sink_2 \
  videotestsrc num-buffers=100 pattern=ball ! video/x-raw,format=I420,width=640,height=360,framerate=30/1 ! c.sink_3 \
  $V2 ! video/x-raw,width=480,height=272 ! c.sink_1 >$OUT/c.log 2>&1
echo "c rc=$?"; settle

# d: system-memory canvas cannot be imported: the decoder falls back to its own buffers, nucanvas copies (copy mode)
$GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=system dump-file=$OUT/d.nv12 \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 c. ! fakesink sync=true $V1 ! c.sink_0 >$OUT/d.log 2>&1
echo "d rc=$?"; settle
# e: one stream that changes its size (1024x600 -> 1280x720 -> 1920x1080 -> 1024x600): the decoder restarts CAPTURE
# (SOURCE_CHANGE) and must set the canvas format and the cell again
VM="filesrc location=../mixed.avi ! avidemux ! jpegparse ! v4l2jpegdec"
$GL $VM ! $NV12 ! filesink buffer-mode=unbuffered location=$OUT/ref_m.nv12 >$OUT/ref_m.log 2>&1; echo "ref_m rc=$?"
$GL nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb dump-file=$OUT/e.nv12 \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 c. ! fakesink sync=true $VM ! c.sink_0 >$OUT/e.log 2>&1
echo "e rc=$?"; settle
ls -l $OUT
