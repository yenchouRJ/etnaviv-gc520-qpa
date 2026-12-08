#!/bin/sh
# T4 (board, busybox sh): canvas + Qt cockpit under Weston ivi-shell. usage: run_t4.sh 1|2|3|stop
#  layers (weston-ivi.ini): 1000 = primary plane (render-order 0, full), 2000 = overlay (render-order 1, centered)
#  1: quad canvas 1024x600 on 1000, Qt cockpit (argb4444, alpha) on 2000
#  2: Qt cockpit (rgb565, no alpha) on 1000, quad canvas 512x304 on 2000 (centered)
#  3: canvas A (one full-screen H.264 stream) on 1000, canvas B (2x2 mixed, 512x304) on 2000
# needs ../long/s9L.mp4 ../long/m600L.avi (60 s loops), nuc/*.so in this directory, weston-ivi.ini installed in /etc/xdg/weston
cd "$(dirname "$0")"
export GST_PLUGIN_PATH=$PWD XDG_RUNTIME_DIR=/tmp/xdg WAYLAND_DISPLAY=wayland-1
H="filesrc location=../long/s9L.mp4 ! qtdemux ! h264parse ! v4l2slh264dec"
J="filesrc location=../long/m600L.avi ! avidemux ! jpegparse ! v4l2jpegdec"
stop() { killall gst-launch-1.0 cockpit 2>/dev/null; sleep 1; }
quad() { # $1 W $2 H $3 id, cells W/2 x H/2
  w=$(($1/2)); h=$(($2/2))
  GST_WAYLANDSINK_IVI_SURFACE_ID=$3 gst-launch-1.0 -q nucanvas name=c width=$1 height=$2 memory=dumb \
   sink_0::xpos=0 sink_0::ypos=0 sink_0::width=$w sink_0::height=$h sink_1::xpos=$w sink_1::ypos=0 sink_1::width=$w sink_1::height=$h \
   sink_2::xpos=0 sink_2::ypos=$h sink_2::width=$w sink_2::height=$h sink_3::xpos=$w sink_3::ypos=$h sink_3::width=$w sink_3::height=$h \
   c. ! waylandsink sync=true $H ! c.sink_0 $J ! c.sink_1 $J ! c.sink_2 $H ! c.sink_3 >/tmp/t4_$3.log 2>&1 &
}
qt() { # $1 fmt $2 id
  QT_QPA_PLATFORM=etnaviv2d:plane=wayland QT_ETNA2D_FMT=$1 QT_IVI_SURFACE_ID=$2 QT2D_FPS=30 cockpit --cond "ivi $1" >/tmp/t4_qt.log 2>&1 &
}
case $1 in
1) stop; quad 1024 600 1000; sleep 3; qt argb4444 2000 ;;
2) stop; qt rgb565 1000; sleep 2; quad 512 304 2000 ;;
3) stop
   GST_WAYLANDSINK_IVI_SURFACE_ID=1000 gst-launch-1.0 -q nucanvas name=c width=1024 height=600 memory=dumb sink_0::width=1024 sink_0::height=600 \
     c. ! waylandsink sync=true $H ! c.sink_0 >/tmp/t4_1000.log 2>&1 &
   sleep 3
   GST_WAYLANDSINK_IVI_SURFACE_ID=2000 gst-launch-1.0 -q nucanvas name=c width=512 height=304 memory=dumb \
     sink_0::xpos=0 sink_0::ypos=0 sink_0::width=256 sink_0::height=152 sink_1::xpos=256 sink_1::ypos=0 sink_1::width=256 sink_1::height=152 \
     sink_2::xpos=0 sink_2::ypos=152 sink_2::width=256 sink_2::height=152 sink_3::xpos=256 sink_3::ypos=152 sink_3::width=256 sink_3::height=152 \
     c. ! waylandsink sync=true $J ! c.sink_0 $H ! c.sink_1 $H ! c.sink_2 $J ! c.sink_3 >/tmp/t4_2000.log 2>&1 & ;;
stop) stop ;;
esac
