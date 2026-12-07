# nucanvas

GStreamer element that places several video streams into one shared NV12 canvas (one memory, written in place, pushed at
`fps`). Plan and design: `../plan.md`. Status: T1 (copy mode); decoder (canvas mode) support comes with T2/T3.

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

Build (Buildroot toolchain)
```
source <buildroot>/output/host/environment-setup
meson setup build --cross-file <buildroot>/output/host/etc/meson/cross-compilation.conf
ninja -C build            # libgstnucanvas.so, t_pads
```
Run on the target with `GST_PLUGIN_PATH=<dir of libgstnucanvas.so>`.
Tests (target + host): `tests/run_t1.sh` on the board, copy `out/` back, `tests/cmp_t1.sh out` on the host (needs numpy, ffmpeg);
`t_pads` (runtime pad add/remove/reject).
