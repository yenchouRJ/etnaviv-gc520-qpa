#!/bin/sh
# Host: ./cmp_canvas.sh <canvas.nv12> <frames-played> <CxR> <src.mjpg>...   (canvas: 1024x608 NV12 from t_canvas -o)
# Every cell must match the last decoded frame of its source, scaled by ffmpeg (bicubic, full range).  PSNR-Y >= 25 dB (the PP 2:1 down-scale is not ffmpeg's bicubic: about 27 dB on detailed
# clips; a cell that was erased or is wrong is far below; a bit-exact check against a stand-alone t_jpeg_dec -s decode of
# the same frame was done once for T13a);
# cells without a source must still be black (Y 16).  Prints PASS/FAIL per cell.
C=${1:?canvas}; N=${2:?frames}; G=${3:?CxR}; shift 3
CW=${CW:-1024}; CH=${CH:-600}; BH=$(( (CH + 15) / 16 * 16 ))
gc=${G%x*}; gr=${G#*x}; cw=$((CW / gc / 8 * 8)); ch=$((CH / gr / 2 * 2)); rc=0; i=0
for s in "$@"; do
	x=$(( (i % gc) * cw )); y=$(( (i / gc) * ch ))
	nf=$(ffprobe -v error -count_frames -select_streams v -show_entries stream=nb_read_frames -of csv=p=0 $s)
	k=$(( (N - 1) % nf ))
	ffmpeg -v error -y -i $s -vf "select=eq(n\,$k),scale=$cw:$ch:flags=bicubic:in_range=pc:out_range=pc,format=gray" -frames:v 1 -f rawvideo /tmp/cc_ref.y
	rm -f /tmp/cc_psnr.log
	psnr=$(ffmpeg -f rawvideo -pix_fmt nv12 -s ${CW}x$BH -i $C -f rawvideo -pix_fmt gray -s ${cw}x$ch -i /tmp/cc_ref.y \
		-lavfi "[0:v]crop=$cw:$ch:$x:$y,format=gray[a];[a][1:v]psnr" -f null - 2>&1 | sed -n 's/.*average:\([0-9.a-z]*\).*/\1/p')
	ok=FAIL; case $psnr in inf) ok=PASS;; "") ;; *) [ "${psnr%.*}" -ge 25 ] && ok=PASS;; esac
	[ $ok = PASS ] || rc=1
	echo "$ok cell $i ($x,$y ${cw}x$ch) $(basename $s) frame $k: PSNR-Y $psnr dB"
	i=$((i + 1))
done
# unused cells: black
while [ $i -lt $((gc * gr)) ]; do
	x=$(( (i % gc) * cw )); y=$(( (i / gc) * ch ))
	m=$(python3 -c "
d=open('$C','rb').read(); print(max(max(d[(r+$y)*$CW+$x:(r+$y)*$CW+$x+$cw]) for r in range($ch)))")
	ok=FAIL; [ "$m" = 16 ] && ok=PASS; [ $ok = PASS ] || rc=1
	echo "$ok cell $i ($x,$y) empty: max Y $m"
	i=$((i + 1))
done
exit $rc
