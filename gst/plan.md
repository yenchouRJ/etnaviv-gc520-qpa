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

#### T2 — MJPEG into the canvas (patch on gst-plugins-good 1.22.9)
- `patches/gst1-plugins-good/0002-...`: the query, canvas `S_FMT`, `S_SELECTION`, import of the downstream pool
  (`capture-io-mode=dmabuf-import` implied), COMPOSE re-applied after every CAPTURE restart (`S_FMT CAPTURE` resets it; JPEG
  `SOURCE_CHANGE` restarts CAPTURE), one small `GstBuffer` with the `nucanvas-cell` meta per decoded frame.
- Board tests: 1, 2, 4 MJPEG sources; `mixed.mjpg` in one cell; cells bit-exact against the `t_canvas` output; `nucanvas` property
  `dump-file` writes the canvas for `cmp_canvas.sh`.
- Kernel: COMPOSE set before `REQBUFS(DMABUF)` always means PP, size not snapped to the source (see T1 open item).
- Pass: 4 MJPEG at the source rate or the VPU limit, no dmesg, same pixels as T13.

#### T3 — H.264 into the canvas (patch on gst-plugins-bad 1.22.9)
- `v4l2codecs` allocates MMAP buffers only (`gstv4l2decoder.c`, `gstv4l2codecpool.c`): add a DMABUF CAPTURE path for the pool given
  by nucanvas (request `V4L2_MEMORY_DMABUF`, queue with the canvas fd), query and canvas `S_FMT`/COMPOSE as in T2.
- References: with the PP on, reference pictures live in the driver's internal `dec_q[index]` buffers, one per CAPTURE index, not in
  the canvas. The pool must expose at least `refs + 2` distinct V4L2 indices (all the same dmabuf), held while a picture is a
  reference; one index would overwrite its own reference. Each index costs a coded-size NV12 of CMA.
- Streams with output reordering (B-frames): the PP writes each picture at decode time, so the canvas would show decode order. v1
  accepts only streams with no reordering (Baseline/Constrained, `num_reorder_frames` 0) and fails negotiation with a clear message
  otherwise; reordering streams need option B2 (§6).
- Pass: 1, 2, 4 H.264 streams, pixels vs ffmpeg scale (P12 layer 2), no `cma_alloc` error; 2 H.264 + 2 MJPEG mixed.

#### T4 — Weston integration, planes, Qt UI
- The canvas as a normal `waylandsink` client (ivi patch 0002): a dmabuf NV12 canvas committed repeatedly stays on its plane.
- Layouts above checked with `wayland/tests/verify_planes.sh`: canvas on overlay + Qt UI on primary (default), canvas on primary +
  UI on overlay, two canvases without Qt. Check the plane `zpos` order against the ivi layer order.
- Qt running at the same time: UI repaints while four decoders write, CMA (48 MB) with N streams, GC520 not touched by the canvas.
- Runtime: cell move/resize, stream restart, one stream at EOS while the others continue (`on-eos=keep|clear`).
- Pass: default layout stable 10 min, user visual check (no tearing, no flicker, gaps show `bg`), no dmesg errors; dashboard-like
  layout (a grid of small cells on a canvas that covers part of the panel) as the acceptance case.

#### T5 — Measurements and documentation
- Measure on the board and record here: fps per stream and total for 1, 2, 4 streams (H.264, MJPEG, mixed), CMA used per stream, UI
  repaint cost with the previews running. These are the documented limits (the VPU is serial).
- `./gst/nucanvas/README.md`: the one-line command for MJPEG, H.264, mixed, canvas on overlay and on primary; pad properties; the
  restrictions (no overlapping cells, no reordering H.264, alignment of cells); the gst versions it was built and tested with.
- Open items go to `MA35D1_Graphics/TODO.md` (porting, packaging, dashboard).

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
