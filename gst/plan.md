# nucanvas: split screen from gst (H.264 and MJPEG, Weston)

Plan for the gst side of the shared NV12 canvas. Kernel/PP groundwork (T13 `t_canvas`, `hantro_buf_init`) is in `vpu/v4l2/pp/plan.md`.
Task numbers T1.. and risks R1.. are local to this file.

Goal: one gst command line puts several videos (H.264 via stateless `v4l2slh264dec`, MJPEG via stateful `v4l2jpegdec`, mixed allowed)
at chosen positions of one shared NV12 canvas that Weston shows as one surface on one plane. T13 proved the kernel/PP side with
`t_canvas` (plain V4L2 + KMS); this stage makes it usable from gst. The VPU is serial, so the total decode rate is limited (to be
documented, T13: two 1080p MJPEG + two small ones about 20 fps each). Build system and gst version: Buildroot, gst 1.22.9 only.

Target demo: `MA35D1_Graphics/qt/demos/dashboard`. The thumbnail boxes become live previews, always on (no pop-up): one canvas on the
overlay plane covering the thumbnail area, one cell per box, the gaps between cells filled with the canvas `bg` colour; the Qt UI stays
on the primary plane. Demo work and packaging are tracked in `MA35D1_Graphics/TODO.md`, not here.

Command line (names provisional):
```
gst-launch-1.0 nucanvas name=c width=800 height=300 bg=0x202020 fps=30 \
    sink_0::xpos=0   sink_0::ypos=0 sink_0::width=256 sink_0::height=144 \
    sink_1::xpos=272 sink_1::ypos=0 sink_1::width=256 sink_1::height=144 \
    c. ! waylandsink ivi-surface-id=2000 \
  filesrc location=a.mp4 ! qtdemux ! h264parse ! v4l2slh264dec ! c.sink_0 \
  filesrc location=b.mjpg ! jpegparse ! v4l2jpegdec            ! c.sink_1
```
Cell position and size are properties of the `nucanvas` sink pads (caps cannot carry an offset). The pad answers the caps query with
`video/x-raw,format=NV12,width=<pad width>,height=<pad height>`, so the existing patches 0001/0004 make the PP scale to the cell without
extra caps. Cells that overlap are rejected when the pad properties are set (a later writer would win at random).

#### Placement rules (checked in T4)
- The canvas is a window of any size; Weston picks the plane. The primary plane takes a view only when it spans the whole output
  (`drm_output_prepare_scanout_view`, `state-propose.c`), an overlay takes any rectangle (opaque NV12, hides what is under it).
- Default layout (dashboard): Qt UI full screen on primary, canvas on the overlay at its ivi position. Alternative: canvas of panel
  size on primary, UI on the overlay above it. Two canvases (both planes) only without a Qt client.
- The display never scales the canvas (canvas size = ivi destination size); the ivi controller positions it like any other surface.

#### Design
- Local module `./gst/nucanvas/` in this repo (like `./ivi` for the ivi controller; port to `MA35D1_Graphics/gst/nucanvas` at deploy time): own meson project and README, plugin
  `libgstnucanvas`, developed on the host first (host gst 1.24.2 installed; target 1.22.9; only the `libgstvideo` API is used).
- Element: subclass of `GstVideoAggregator` (libgstvideo; the `compositor` plugin is not built on the target). It gives per-pad
  timestamp sync, latency and EOS handling. `aggregate_frames` does not blend; it only holds the canvas for the sink. Own pad class:
  `xpos ypos width height`.
- Two pad modes, chosen automatically:
  1. Canvas mode (patched VPU decoder): the decoder writes the picture into the canvas through the PP (COMPOSE) and pushes a buffer
     that wraps the canvas dmabuf (no copy, custom meta `nucanvas-cell`); nucanvas only does the timing.
  2. Copy mode (software decode, camera, `videotestsrc`): the frame is scaled/copied into its cell by the CPU (GC520 `etna2d` later).
     Used for host development and as the fallback; not zero-copy.
- Decoder <-> canvas contract (no shared header, so the gst patches do not depend on the package): a custom downstream query
  `nucanvas/cell` {canvas-w, canvas-h, x, y, w, h}, asked before the CAPTURE `S_FMT`. If answered, the decoder does
  `S_FMT(canvas size)` + `S_SELECTION(COMPOSE = cell)` and imports the ALLOCATION-query pool (`V4L2_MEMORY_DMABUF`, N V4L2 indices
  that all wrap the one canvas dmabuf). Output caps downstream stay the cell size.
- Canvas memory: DRM dumb buffer (NV12 as `bh*3/2` rows, `bh` = height rounded up to 16) exported as dmabuf; filled with `bg`
  (Y/UV of the colour) once at allocation. The kernel never paints imported buffers (T13a).
- nucanvas pushes the same buffer to the sink at `fps` while any cell changed (a re-commit of the same dmabuf). In plane mode that is a
  flip of the same fb; with a pixman fallback it makes Weston re-read the memory.
- Cell move/resize at runtime: the kernel accepts COMPOSE only while CAPTURE has no buffers, so a change is a reconfigure event
  upstream, the decoder restarts CAPTURE (JPEG already does for `SOURCE_CHANGE`), nucanvas refills the old cell with `bg`.

#### T1 — nucanvas skeleton, copy mode — DONE
- Package layout, meson, element and pad class, property validation (cells inside the canvas, no overlap, alignment: x and y even,
  width multiple of 8, height even, cell >= 16x16 = the PP rules of T8), canvas memory (system or DRM dumb exported as dmabuf), `bg` fill.
- Tests (run on the board, compared on the host): four `videotestsrc` into 2x2 (bit exact), gaps equal `bg`, I420/BGRx input scaled
  (PSNR vs ffmpeg), dumb/dmabuf canvas identical to system memory, five invalid layouts rejected with a reason, early EOS keeps the
  last picture, pad added / rejected change / removed while playing (`t_pads`).
- Cross-build with the Buildroot toolchain; the plugin loads on the board (`gst-inspect-1.0 nucanvas`).
- Deviation: no host build. The host has gst 1.24.2 runtime only (no headers, no meson), so building and testing are done with the
  Buildroot cross toolchain against 1.22.9, on the board. Host-side gst version exposure (R9) is therefore not exercised.
- Results (board #122, gst 1.22.9): `tests/cmp_t1.sh` all PASS (a: 4 cells bit exact over 20 frames; b: gaps exact, PSNR-Y 43/54 dB;
  c: dumb == system; d: 5 rejects; e: 20 frames, cell holds).
- Findings: (1) gst-launch sets `sink_N::prop` through `GstChildProxy`, which the element must implement itself (as `compositor`
  does). (2) pad properties arrive in no fixed order, so overlap checks cannot run per property before the pipeline runs; they run at
  negotiation, and per change only while playing. (3) a persistent `GST_MAP_WRITE` of the canvas `GstMemory` makes every consumer
  map a copy, which showed stale frames in the file: the canvas keeps its own CPU mapping (`malloc` or mmap of the dmabuf) and the
  `GstMemory` is never mapped by the element. (4) a downstream element that queues buffers sees later pixels (shared canvas, by design).
- Still open for T2: kernel rule "COMPOSE set before `REQBUFS(DMABUF)` always means PP, size not snapped to the source" (T13 got
  1024x608 for a 1024x600 source because "requested == coded" stays native).

#### T2 — MJPEG into the canvas (patch on gst-plugins-good 1.22.9) — DONE
- `patches/gst1-plugins-good/0002-v4l2videodec-canvas-mode-...patch` (also a commit in the package tree `gst1-plugins-good-1.22.9`):
  - `v4l2videodec` negotiate: asks downstream the custom query `nucanvas/cell`; if answered, `S_FMT CAPTURE` = canvas size, then
    `S_SELECTION COMPOSE` = cell, io-mode forced to `dmabuf-import`, caps downstream = NV12 at the cell size. Negotiation runs again on
    every CAPTURE restart (JPEG `SOURCE_CHANGE`), so the cell is re-applied after each restart.
  - `v4l2object`: `canvas_mode` (canvas size, cell) in set_format: the video info is the cell, the left/top padding the cell offset (so the
    pool buffers get a video meta that points at the cell); COMPOSE instead of `reset_compose_region`; no CROP on CAPTURE.
  - Not answered (other downstream, `memory=system`): nothing changes (verified: the ordinary scaling path still bit exact).
- nucanvas: sink pad answers `nucanvas/cell` (only with `memory=dumb`, the cell must be valid), marks the pad as canvas client, then
  answers ALLOCATION with a pool whose buffers all wrap the one canvas dmabuf (video meta: NV12, cell size, offsets of the cell, stride
  = canvas pitch). The decoder imports these on N V4L2 indices. The buffer the decoder pushes is such a pool buffer; the pad does not map or
  convert it (`prepare_frame` skipped), the aggregator only does the timing. Deviation from the first idea: no `nucanvas-cell` meta, the
  pad flag and the pool buffer are enough. Copy-mode upstreams never get the pool (they would draw into the canvas).
- Tests (`tests/run_t2.sh` on the board, `tests/cmp_t2.sh` on the host; needs patched `libgstvideo4linux2.so`, 1.22.9): reference = the
  same decoder + PP scale to the cell size without a canvas (bit exact required). a) one decoder, canvas = source size 1024x600;
  b) four decoders 2x2, two sizes (1024x600, 1920x1080); c) two decoders + two `videotestsrc` (NV12, I420; copy mode) with gaps;
  d) `memory=system` fallback; e) one stream that changes size twice (1024x600 -> 1280x720 -> 1920x1080 -> 1024x600). All 26 checks
  PASS: final frame of every cell identical to the reference, gaps = `bg`.
- Findings:
  1. The sources need timestamps (a `GstVideoAggregator` rule): raw `filesrc ! jpegparse` has none ("Need timestamped buffers"), use
     `avidemux` (AVI/MP4 from `vpu/v4l2/jpeg/build/mj`, `mixed.avi` made with ffmpeg `-c copy`) or a camera/RTSP source.
  2. In-place writing means a dumped/displayed frame can be torn: the decoder runs ahead of the aggregator (about 3-4 frames, the
     V4L2 buffers are queued at once) and rewrites the cell top to bottom while the canvas is read. Checked row by row
     (>= 98 % of the rows are rows of the reference, 99.4-100 % measured) plus the final frame exact. A decoder-ahead of a few frames is
     also a latency of that many frames. To measure and, if needed, limit in T5 (min buffers of the pool).
  3. No kernel change was needed for a cell that is not the source size (the "COMPOSE before REQBUFS means PP" rule of T1 only matters
     for a cell of exactly the source size).
  4. A cell of exactly the source size (1:1 PP, height not a multiple of 16: 1024x600, 1920x1080) is bit exact too
     (`tests/repro_1to1_chroma.sh` + `tests/cmp_1to1_chroma.py`). Layout when comparing planes: the canvas buffer has chroma after `bh` =
     `h` rounded up to 16 rows; the plain decode gst writes to `filesink` is a tight copy (chroma after `h` rows).
  5. CMA is also used by the page cache: the big dump files filled it and the next decoder open failed with ENOMEM; the test script
     syncs and drops caches between cases.
  6. Board speed with four 1080p/600p decoders in one canvas: 120 frames in 6.2 s (`b`); the mixed case with two CPU-converted
     copy-mode cells is slower (15.8 s), CPU conversion of copy mode is the bottleneck (T5).

#### T3 — H.264 into the canvas (patch on gst-plugins-bad 1.22.9) — DONE
- `patches/gst1-plugins-bad/0007-v4l2codecs-h264dec-canvas-mode-...patch` (commit in the package tree too). `v4l2slh264dec` asks
  `nucanvas/cell` (same contract as T2), S_FMT = canvas, COMPOSE = cell, then takes the canvas dmabuf from the memory of the buffers of
  the ALLOCATION pool nucanvas offers and imports it on `dpb + min + 1` V4L2 indices (`gst_v4l2_codec_allocator_new_dmabuf`, REQBUFS/QBUF
  `V4L2_MEMORY_DMABUF`, one dup'ed fd per index). Output buffers: video meta with the canvas stride and the cell offset. Bitstream
  (OUTPUT) buffers stay MMAP. Not answered: unchanged behaviour.
- Reordering: refused (`GST_ELEMENT_ERROR`, "without output reordering") when the VUI says `num_reorder_frames > 0`; when the stream
  does not say (no VUI restriction, not baseline, poc type != 2) it only warns and assumes decode order = output order.
- Finding: the kernel's S_FMT for the stateless H.264 CAPTURE adds the motion vector area (w*h/4 + 32) to `sizeimage` whenever the
  requested size equals the coded size (the PP is judged off at S_FMT time, COMPOSE comes later); the imported dmabuf must be that big
  (`invalid dmabuf length`). nucanvas now allocates `bh/4 + 8` rows of slack after the NV12 data in a dumb canvas (about 16 %; only the stateless codecs need it, the JPEG path never adds the mv area; downstream gets the output buffer trimmed to the NV12 size). A kernel
  fix (skip the mv area when COMPOSE is set before REQBUFS) would make the slack unnecessary.
- Tests: `tests/run_t3.sh` (board) + `tests/cmp_t3.sh` (host): a) one stream, b) four H.264 (1024x600, 1080p, 640x480, 1024x600),
  c) two H.264 + two MJPEG, d) B-frame stream refused. References = same decoder, PP scaled to the cell. All PASS (rows are reference
  rows, final frame of every cell bit exact). Test streams: `vpu/videos/s9, s6, s3, s7` wrapped to mp4 with `ffmpeg -c copy`.
- Not done: streams that change resolution mid-stream, reordering H.264 (option B2).

#### T4 — Weston integration, planes, Qt UI — DONE (layouts checked by the user's eyes)
- Setup: Weston 10 with `weston-ivi.ini` (layer 1000 = primary plane, render-order 0, full; layer 2000 = overlay, render-order 1, centered),
  canvas = `waylandsink` client with `GST_WAYLANDSINK_IVI_SURFACE_ID`, Qt cockpit (`/usr/bin/cockpit`) with `QT_IVI_SURFACE_ID`. Script:
  `gst/nucanvas/tests/run_t4.sh 1|2|3|stop` (board; 60 s looping inputs `long/s9L.mp4`, `long/m600L.avi` made with `ffmpeg -stream_loop 14 -c copy`).
- 1) quad canvas 1024x600 (2 H.264 + 2 MJPEG) on primary, cockpit `argb4444` on overlay: plane 31 NV12 zpos 0, plane 38 AR12 zpos 1. User: good.
- 2) cockpit `rgb565` (no alpha) on primary, quad canvas 512x304 on overlay centered (256,148): plane 31 RG16, plane 38 NV12. User: good.
- 3) canvas A (one H.264 full-screen) on primary + canvas B (2x2 mixed, 512x304, centered) on overlay: both NV12. User: good.
- Known: a 1080p stream decoded into a canvas underflows the display (the 1080p PP write + scanout bandwidth), as with a 1080p stream on
  its own; 1024-class streams are fine. The 10 min soak is dropped (by decision).
- Runtime behaviour (`tests/t_runtime.c`, board, all PASS): copy-mode cells move and resize while playing (old place painted `bg`, new
  place shows the picture at the new size; overlapping/outside changes are rejected); a cell written by a decoder (canvas mode) refuses a
  move/resize (warning, value unchanged) because its CAPTURE setup (S_FMT/COMPOSE) is fixed; a decoder cell is moved by restarting
  that stream. Pad property `on-eos=keep|clear` (default keep): after EOS the cell keeps the last picture, or is painted `bg` once;
  works for copy and decoder cells, the other cells continue.

#### T5 — Measurements and documentation — DONE
- Script `nucanvas/tests/run_t5.sh` (board, Weston stopped): canvas 1024x608 `memory=dumb`, sink `fpsdisplaysink sync=false` (free running), whole
  1800-frame files `long/s9L.mp4` (H.264 1024x600) and `long/m600L.avi` (MJPEG 1024x600) played to EOS. 1 stream = full canvas, 2 = side
  by side 512x608, 4 = 2x2 512x304. The aggregator waits for all pads, so canvas fps = fps of each stream.

  | case | fps per stream | total fps | CMA used (MB) | cpu idle |
  |---|---|---|---|---|
  | H.264 x1 | 228 | 228 | 18 | 87 % |
  | H.264 x2 | 95 | 190 | 27 | 90 % |
  | H.264 x4 | 46 | 185 | 44 | 91 % |
  | MJPEG x1 | 231 | 231 | 26 | 76 % |
  | MJPEG x2 | 82 | 164 | 21 | 85 % |
  | MJPEG x4 | 40 | 161 | 26 | 85 % |
  | H.264 + MJPEG | 97 | 194 | 26 | 83 % |
  | 2 H.264 + 2 MJPEG | 48 | 193 | 35 | 85 % |

- Reading: the VPU is serial, so the total is about constant (H.264 ~185-230, MJPEG ~160-230 fps of 1024x600) and each stream gets total/N;
  4 streams still run above 30 fps (40-48). The CPU is idle (76-91 %), canvas mode costs no copy. The earlier mixed test with two
  CPU-converted copy cells was the slow case (15.8 s for 120 frames, see T2 finding 6): copy mode is the bottleneck, not the VPU.
- CMA: the number is `CmaFree` before the run minus its minimum during it; it is approximate (+-10 MB, the page cache shares the CMA and
  is dropped before each sample). Rule of thumb: ~20 MB for one stream, ~45 MB for four H.264 streams (decoder reference and bitstream
  buffers dominate; the canvas itself is ~1 MB). `CMA_SIZE_MBYTES=48` is enough for 1024-class streams only if the page cache is kept
  out; 96 MB board runs fine.
- Not measured: UI repaint cost with the previews running (needs the Weston layouts of T4; they ran without visible stutter).
- README has the command lines, pad properties and restrictions. Open items for the porting/packaging (Buildroot package for nucanvas,
  decoder patches in the packages, optional `slack` property, kernel skip of the mv area, 1080p display underflow, resolution change
  mid-stream, reordering H.264) are listed in the README "Open items".

## Risks
| # | Risk | Mitigation |
|---|---|---|
| R1 | `v4l2codecs` stateless decoder is MMAP-only; DMABUF CAPTURE and N indices on one dmabuf is a larger patch than the stateful good one | T3 after the MJPEG path works; keep the patch small, same query contract |
| R2 | H.264 references live in `dec_q[index]` (internal); too few indices break inter prediction, too many cost CMA (coded-size NV12 each) | pool = refs + 2; measure CMA per stream (1080p: ~3 MB per index); `CMA_SIZE_MBYTES=48` may need a raise for 4 streams |
| R3 | PP writes at decode time: B-frame streams show pictures out of order; decode runs ahead of the display time by the pool depth | v1 refuses reordering streams; small pool; B2 (pp/plan.md §6) as the later answer |
| R4 | Canvas height not a multiple of 16 (1024x600 -> 608): a canvas on the primary plane must equal the output size | crop/viewport (`waylandsink` viewporter) or the kernel rule of T1; decide in T1/T2 |
| R5 | Weston may drop the plane (pixman fallback) and then shows a stale canvas, since nothing is damaged when decoders write in place | nucanvas re-commits the same buffer at `fps`; check in T4 |
| R6 | Three clients (canvas, Qt UI, second canvas) vs two planes (+cursor): the third falls to pixman (CPU) | document the layouts; refuse a third plane user |
| R7 | Plane z-order is fixed (overlay above primary); ivi layer order may not match it | layout rules above; check the `zpos` property on the board in T4 |
| R8 | Cell move/resize needs a CAPTURE restart (kernel `EBUSY` while buffers exist) and JPEG `S_FMT` resets COMPOSE | reconfigure event upstream; re-apply COMPOSE after every restart |
| R9 | gst version dependence: the decoder patches touch `v4l2videodec` / `v4l2codecs` internals that differ between 1.22 and 1.24 (T11g: 1.24 changed `select_src_format`); the element may also use API that is newer than the target | nucanvas uses only public `libgstvideo` API of 1.20+ (`GstVideoAggregator`, custom meta); built on the host (1.24.2) and the target (1.22.9), so both are exercised from T1; the query/pool contract is version independent, only the two decoder patches are per version; only 1.22.9 is patched for now |
| R10 | Patch surface: good + bad against 1.22.9 | Same query contract keeps the two patches alike |
