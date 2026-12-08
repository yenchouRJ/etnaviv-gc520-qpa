# nucanvas

GStreamer element that places several video streams into one shared NV12 canvas (one memory, written in place, pushed at
`fps`). Plan and design: `../plan.md`. Status: copy mode, MJPEG and H.264 canvas mode, Weston layouts, measurements done (T1-T5).

```
gst-launch-1.0 nucanvas name=c width=1024 height=608 bg=0x203040 \
    sink_0::xpos=0   sink_0::ypos=0 sink_0::width=512 sink_0::height=304 \
    sink_1::xpos=512 sink_1::ypos=0 sink_1::width=512 sink_1::height=304 \
    c. ! waylandsink \
  videotestsrc ! c.sink_0   videotestsrc pattern=ball ! c.sink_1
```

Element properties: `width` (multiple of 8), `height` (even), `bg` (0xRRGGBB, gaps), `fps`, `memory=system|dumb`, `device`
(DRM node for `dumb`), `dump-file` (debug: whole canvas appended after every frame).
Pad properties: `xpos`, `ypos` (even), `width` (multiple of 8, >= 16), `height` (even, >= 16); unset size = whole canvas.

Rules
- Cells must lie inside the canvas and must not overlap. gst-launch applies pad properties in no fixed order, so the layout is
  checked at negotiation (error `invalid cell layout`, no data flows). While playing, a change that does not fit is rejected
  (warning, value unchanged).
- Input of any raw format/size is converted and scaled by the CPU into the cell (copy mode). The pad prefers NV12 at the cell size.
- The canvas buffer layout is NV12, pitch = width (system) or the DRM pitch (dumb), buffer height = height rounded up to 16
  (UV plane starts at `pitch * buffer height`; a `GstVideoMeta` carries it).
- Every output buffer wraps the same canvas memory. A consumer that queues buffers (e.g. `filesink` in its default buffered
  mode, `queue`) sees later frames' pixels: use `filesink buffer-mode=unbuffered` when writing files.

Canvas mode (zero copy)
- With `memory=dumb` a patched `v4l2videodec` (`../../patches/gst1-plugins-good/0002-*`, gst-plugins-good 1.22.9) writes its picture straight
  into its cell of the canvas through the VPU post-processor: no CPU copy. Same command line as above, the decoder in the branch:
  `filesrc location=a.avi ! avidemux ! jpegparse ! v4l2jpegdec ! c.sink_0`. Anything else in a branch (camera, software decoder,
  `videotestsrc`, an unpatched decoder, `memory=system`) is copy mode; both can be mixed in one canvas.
- H.264: `filesrc ! qtdemux ! h264parse ! v4l2slh264dec ! c.sink_0` with the patched gst-plugins-bad (`../../patches/gst1-plugins-bad/0007-*`); streams with
  B-frames/output reordering are refused. The dumb canvas has some slack after the NV12 data (decoder motion vector area).
- Pad `on-eos=keep|clear`: what the cell shows after its stream ended. Cells of copy-mode streams can be moved/resized while playing;
  a decoder cell (canvas mode) cannot (change rejected), restart that stream instead.
- The decoder asks the sink pad `nucanvas/cell` (custom query: canvas size, cell) and imports the pad's ALLOCATION pool (buffers that all
  wrap the one canvas dmabuf). Sources need timestamps (GstVideoAggregator rule), e.g. from `avidemux`.
- The decoders write while the canvas is displayed: a frame can be torn inside a cell, and a decoder runs a few frames ahead.
- Cell sizes: scaled cells and a cell of exactly the source size (1:1) are bit exact. Canvas buffer layout: chroma starts after `h` rounded up to 16 rows.

Build (Buildroot toolchain)
```
source <buildroot>/output/host/environment-setup
meson setup build --cross-file <buildroot>/output/host/etc/meson/cross-compilation.conf
ninja -C build            # libgstnucanvas.so, t_pads
```
Run on the target with `GST_PLUGIN_PATH=<dir of libgstnucanvas.so>`.
Tests (target + host): `tests/run_t2.sh` / `tests/cmp_t2.sh` (canvas mode, needs the patched v4l2 plugin); `tests/run_t1.sh` on the board, copy `out/` back, `tests/cmp_t1.sh out` on the host (needs numpy, ffmpeg);
`t_pads` (runtime pad add/remove/reject).

Command lines (decoder branches, `V` = `filesrc location=a.mp4 ! qtdemux ! h264parse ! v4l2slh264dec`, `M` = `filesrc location=a.avi ! avidemux ! jpegparse ! v4l2jpegdec`)
- MJPEG: `gst-launch-1.0 nucanvas name=c width=1024 height=608 memory=dumb sink_0::xpos=0 sink_0::ypos=0 sink_0::width=512 sink_0::height=304 ... c. ! fakesink sync=true  $M ! c.sink_0 ...`
- H.264: same with `$V`; mixed: any branch per pad.
- On the Weston overlay or primary plane: end with `c. ! waylandsink` and pick the layer with `GST_WAYLANDSINK_IVI_SURFACE_ID=<id>`
  (layer 1000 = primary, 2000 = overlay in `patches/weston/weston-ivi.ini`); `tests/run_t4.sh 1|2|3` has the three tested layouts.

Measured (board, 1024x600 streams, `tests/run_t5.sh`): the VPU is serial, total ~160-230 fps of 1024x600 split over the streams
(4 streams: 40-48 fps each), CPU about 85 % idle, CMA ~20 MB (1 stream) to ~45 MB (4 H.264). Details in `../plan.md` T5.

Built and tested with gst 1.22.9 (target) and 1.24.2 (host build); the decoder patches are for 1.22.9 only. Kernel 6.6.93.

Open items
- Buildroot package for nucanvas; the decoder patches into the gst1-plugins-good/bad packages.
- Kernel: skip the motion vector area in S_FMT when COMPOSE follows, then the canvas slack (`bh/4 + 8` rows) goes away.
- 1080p stream into a canvas underflows the display (bandwidth); streams changing resolution mid-stream; reordering (B-frame) H.264.
- A decoder cell cannot be moved while running; UI repaint cost with the previews not measured.
