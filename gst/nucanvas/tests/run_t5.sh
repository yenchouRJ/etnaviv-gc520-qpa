#!/bin/sh
# T5 (board): fps and CMA for 1/2/4 streams (H.264, MJPEG, mixed), canvas 1024x608, canvas sink = fpsdisplaysink (sync=false, free running).
# Needs ../long/s9L.mp4 (1024x600 H.264), ../long/m600L.avi (1024x600 MJPEG), the plugins in this directory. Weston should be stopped
# (killall weston) for a clean number. Output: one line per case: canvas fps (= fps of each stream, the aggregator waits for all), CmaFree
# before/min during, cpu idle %. Each case plays the whole file (1800 frames) to EOS; fps is the fpsdisplaysink average.
cd "$(dirname "$0")"
export GST_PLUGIN_PATH=$PWD
H="filesrc location=../long/s9L.mp4 ! qtdemux ! h264parse ! v4l2slh264dec"
M="filesrc location=../long/m600L.avi ! avidemux ! jpegparse ! v4l2jpegdec"
settle() { sync; echo 3 > /proc/sys/vm/drop_caches; sleep 1; }
cma() { awk '/CmaFree/{print int($2/1024)}' /proc/meminfo; }
cell() { # n index -> cell props
  case $1 in
    1) echo "sink_0::xpos=0 sink_0::ypos=0 sink_0::width=1024 sink_0::height=608";;
    2) x=$(( $2 * 512 )); echo "sink_$2::xpos=$x sink_$2::ypos=0 sink_$2::width=512 sink_$2::height=608";;
    4) x=$(( ($2 % 2) * 512 )); y=$(( ($2 / 2) * 304 )); echo "sink_$2::xpos=$x sink_$2::ypos=$y sink_$2::width=512 sink_$2::height=304";;
  esac
}
run() { # name n src0 src1 src2 src3
  name=$1; n=$2; shift 2
  props=""; srcs=""; i=0
  while [ $i -lt $n ]; do
    props="$props $(cell $n $i)"; eval "s=\$1"; srcs="$srcs $s ! c.sink_$i"; shift; i=$((i+1))
  done
  settle; before=$(cma)
  gst-launch-1.0 -e -v nucanvas name=c width=1024 height=608 memory=dumb $props c. ! fpsdisplaysink video-sink=fakesink text-overlay=false sync=false $srcs >/tmp/t5.log 2>&1 &
  pid=$!
  # whole file plays to EOS; poll CmaFree (min; the page cache shares the CMA, so it is dropped before each sample) and take the cpu idle once, 2 s into the run
  sleep 2; idle=$(top -bn2 -d1 | awk '/^CPU:/{v=$8} END{print v}'); during=$(cma)
  while kill -0 $pid 2>/dev/null; do echo 1 > /proc/sys/vm/drop_caches; c=$(cma); [ $c -lt $during ] && during=$c; sleep 0.5; done
  fps=$(grep -a -o "average: [0-9.]*" /tmp/t5.log | tail -1 | cut -d' ' -f2)
  echo "$name n=$n fps=${fps:-FAIL} cma_free_before=${before}MB during=${during}MB used=$((before - during))MB cpu_idle=${idle}"
}
run h264-1 1 "$H"
run h264-2 2 "$H" "$H"
run h264-4 4 "$H" "$H" "$H" "$H"
run mjpeg-1 1 "$M"
run mjpeg-2 2 "$M" "$M"
run mjpeg-4 4 "$M" "$M" "$M" "$M"
run mixed-2 2 "$H" "$M"
run mixed-4 4 "$H" "$M" "$H" "$M"
