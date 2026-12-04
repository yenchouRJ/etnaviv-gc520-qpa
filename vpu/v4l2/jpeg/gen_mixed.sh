#!/bin/sh
# Host: ./gen_mixed.sh  -> build/mj/mixed.mjpg, a raw Motion JPEG stream whose picture size changes
# inside the stream: 1024x600 -> 1280x720 -> 1920x1080 -> 1024x600, 2 s (60 frames) at 30 fps each.
# Raw MJPEG, not MP4: an MP4 track has one fixed size.  Built from build/mj/m_1024x600.mp4 and m_1920x1080.mp4.
set -e
cd "$(dirname "$0")/build/mj"
cut() { ffmpeg -v error -y -i "$1" -t 2 -c:v copy -f mjpeg "$2"; }   # first 2 s, no re-encode
cut m_1024x600.mp4  p1.mjpg
cut m_1920x1080.mp4 p3.mjpg
ffmpeg -v error -y -i m_1920x1080.mp4 -t 2 -vf scale=1280:720 -c:v mjpeg -q:v 3 -pix_fmt yuvj420p -f mjpeg p2.mjpg
cat p1.mjpg p2.mjpg p3.mjpg p1.mjpg > mixed.mjpg
rm -f p1.mjpg p2.mjpg p3.mjpg
ls -l mixed.mjpg
ffprobe -v error -count_frames -show_entries frame=width,height -of csv=p=0 -f mjpeg mixed.mjpg | uniq -c
