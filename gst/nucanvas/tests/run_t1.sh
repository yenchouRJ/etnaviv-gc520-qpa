#!/bin/sh
# T1 board tests (copy mode): run on the target, results in $OUT, compare on the host with cmp_t1.sh
# usage: run_t1.sh [dir-with-libgstnucanvas.so]   (default: dir of this script/..)
D=${1:-$(cd "$(dirname "$0")" && pwd)}
export GST_PLUGIN_PATH=$D
OUT=$D/out; mkdir -p $OUT; rm -f $OUT/*
N=${N:-20}
GL="gst-launch-1.0 -q"
W=1024; H=608; CW=512; CH=304
SRC() { echo "videotestsrc num-buffers=$N pattern=$1 is-live=false ! video/x-raw,format=NV12,width=$2,height=$3,framerate=30/1"; }

# reference sources (native NV12 at cell size)
i=0; for p in smpte ball snow circular; do $GL $(SRC $p $CW $CH) ! filesink location=$OUT/src$i.nv12; i=$((i+1)); done

# reference sources of case b (native size, raw)
$GL videotestsrc num-buffers=$N pattern=smpte ! video/x-raw,format=I420,width=640,height=360,framerate=30/1 ! filesink location=$OUT/srcb0.i420
$GL videotestsrc num-buffers=$N pattern=ball ! video/x-raw,format=BGRx,width=200,height=200,framerate=30/1 ! filesink location=$OUT/srcb1.bgrx

# NOTE: the canvas is one shared memory written in place; a sink that queues buffers (filesink in its default
# buffered mode) would read later frames, so the file sinks here are unbuffered.
# a: 2x2 grid, cells at native size (bit exact), bg gaps none
$GL nucanvas name=c width=$W height=$H bg=0x203040 \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=$CW sink_0::height=$CH \
  sink_1::xpos=$CW sink_1::ypos=0 sink_1::width=$CW sink_1::height=$CH \
  sink_2::xpos=0 sink_2::ypos=$CH sink_2::width=$CW sink_2::height=$CH \
  sink_3::xpos=$CW sink_3::ypos=$CH sink_3::width=$CW sink_3::height=$CH \
  c. ! filesink buffer-mode=unbuffered location=$OUT/a.nv12 \
  $(SRC smpte $CW $CH) ! c.sink_0 $(SRC ball $CW $CH) ! c.sink_1 \
  $(SRC snow $CW $CH) ! c.sink_2 $(SRC circular $CW $CH) ! c.sink_3
echo "a rc=$?"

# b: gaps: two small cells with a gap, other formats and sizes (CPU scaling/convert)
$GL nucanvas name=c width=640 height=480 bg=0xff0000 \
  sink_0::xpos=16 sink_0::ypos=16 sink_0::width=288 sink_0::height=160 \
  sink_1::xpos=336 sink_1::ypos=240 sink_1::width=288 sink_1::height=224 \
  c. ! filesink buffer-mode=unbuffered location=$OUT/b.nv12 \
  videotestsrc num-buffers=$N pattern=smpte ! video/x-raw,format=I420,width=640,height=360,framerate=30/1 ! c.sink_0 \
  videotestsrc num-buffers=$N pattern=ball ! video/x-raw,format=BGRx,width=200,height=200,framerate=30/1 ! c.sink_1
echo "b rc=$?"
# c: same grid as a, canvas in a DRM dumb buffer exported as dmabuf
$GL nucanvas name=c width=$W height=$H bg=0x203040 memory=dumb \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=$CW sink_0::height=$CH \
  sink_1::xpos=$CW sink_1::ypos=0 sink_1::width=$CW sink_1::height=$CH \
  sink_2::xpos=0 sink_2::ypos=$CH sink_2::width=$CW sink_2::height=$CH \
  sink_3::xpos=$CW sink_3::ypos=$CH sink_3::width=$CW sink_3::height=$CH \
  c. ! filesink buffer-mode=unbuffered location=$OUT/c.nv12 \
  $(SRC smpte $CW $CH) ! c.sink_0 $(SRC ball $CW $CH) ! c.sink_1 \
  $(SRC snow $CW $CH) ! c.sink_2 $(SRC circular $CW $CH) ! c.sink_3 2>$OUT/c.log
echo "c rc=$?"; cat $OUT/c.log

# d: invalid layouts must fail before any data flows (rc != 0, message names the cause)
inv() { # name, pad props...
  n=$1; shift
  $GL nucanvas name=c width=640 height=480 "$@" c. ! fakesink \
    $(SRC smpte 128 96) ! c.sink_0 $(SRC ball 128 96) ! c.sink_1 >$OUT/d_$n.log 2>&1
  echo "d_$n rc=$?"
}
inv overlap sink_0::width=128 sink_0::height=96 sink_1::xpos=64 sink_1::width=128 sink_1::height=96
inv outside sink_0::width=128 sink_0::height=96 sink_1::xpos=600 sink_1::width=128 sink_1::height=96
inv oddx sink_0::width=128 sink_0::height=96 sink_1::xpos=131 sink_1::width=128 sink_1::height=96
inv width7 sink_0::width=128 sink_0::height=96 sink_1::xpos=200 sink_1::width=126 sink_1::height=96
inv unset sink_0::width=128 sink_0::height=96

# e: one source ends early, the others continue: its cell keeps the last picture, the canvas runs until all are done
$GL nucanvas name=c width=$W height=$H \
  sink_0::xpos=0 sink_0::ypos=0 sink_0::width=$CW sink_0::height=$CH \
  sink_1::xpos=$CW sink_1::ypos=0 sink_1::width=$CW sink_1::height=$CH \
  c. ! filesink buffer-mode=unbuffered location=$OUT/e.nv12 \
  videotestsrc num-buffers=$N pattern=smpte ! video/x-raw,format=NV12,width=$CW,height=$CH,framerate=30/1 ! c.sink_0 \
  videotestsrc num-buffers=7 pattern=ball ! video/x-raw,format=NV12,width=$CW,height=$CH,framerate=30/1 ! c.sink_1
echo "e rc=$?"
ls -l $OUT
