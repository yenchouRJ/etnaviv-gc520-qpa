# VC8000NanoD post-processor (PP) on mainline Hantro: combined-mode scaling, then letterbox, RGB and JPEG

Goal: the hardware decodes **and** scales every supported video/camera stream to the size the
display needs, in NV12 (RGB as an option), with **no CPU fallback**. Built on the stateless mainline Hantro driver
(`../kernel/`, our MA35D1 variant) with our own patches. The vendor-based work (`vpu/vc8k`, the
6.18 BSP `drivers/media/platform/nuvoton/ma35d1/`) is reference only.

Status: T1 (PP refactor backport) and T2 (PP forced on at 1:1) are done and verified on the board: S1-S6 md5 identical with `ma35d1_force_pp=1` (kernel 6.6.93, CMA 96 MB). T0 probe log is coded but its output was not captured yet (`run_v4.sh` clears dmesg; read it with `dmesg | grep 'pp fuse'` right after boot, before any test). T3 is coded; T3 is done: size rules (`tests/t_pp_fmt`, 74 checks) and scaled pixels (`tests/run_scale.sh` + `cmp_scale.sh`, 9 cases PASS, PSNR-Y 39-54 dB, SSIM >= 0.987, exact frame counts) verified on the board; T4 next.

## 1. Decisions

| # | Decision |
|---|---|
| P1 Scope | PP in **combined (pipeline) mode** with the decoder; output **NV12 by default** (memory), **RGB as an opt-in CAPTURE format** (P13). No rotation, alpha blend, deinterlace |
| P2 Purpose | Display fit (any source to the panel/window size). Memory saving is a later phase (P2b) |
| P3 Phasing | (a) mainline structure: one full-size decoder buffer per CAPTURE buffer, PP writes the scaled frame into the CAPTURE buffer; (b) later, measured: decouple the full-size pool from the CAPTURE count (DPB + 1) |
| P4 gst buffers | Keep the `v4l2codecs` default (12 at 1080p). `experimental-0004` (cap to 8) stays archived |
| P5 Memory budget | Boards have 256 or 512 MB (test board 256 MB, 1024x600 panel). Enlarge CMA as needed |
| P6 Base | Kernel 6.6.93. Backport the 6.18 PP refactor first (`ref_fmt`, lazy `hantro_postproc_get_dec_buf_addr()`, G1 extended width/height bits, `max_num_buffers`), then add the G1 scaler |
| P7 Size contract | Kernel reports the real hardware range: `ENUM_FRAMESIZES` = `STEPWISE` (see §3), `S_FMT` on CAPTURE accepts any size in range, aspect ratio may change. Patch gst `v4l2codecs` to accept stepwise sizes and aspect changes; the size comes from downstream caps (`... ! video/x-raw,width=1024,height=600 ! sink`) |
| P8 Letterbox | **In scope (T8).** No-distortion option: CAPTURE buffer = panel size, `S_SELECTION(COMPOSE)` places the scaled picture inside it using the PP picture-in-picture offset; borders cleared once at allocation. Reason: measured on the 1080p panel, bars as a separate Weston surface cost a third layer; the display controller has only primary + overlay (+ cursor), so video + bars + Qt UI does not fit. Bars inside the video buffer keep video on one plane |
| P9 JPEG | Hardware JPEG decode inside our Hantro variant (T9-T10), after RGB and letterbox because it reuses them (PP is shared; combined mode needs **no** internal full-size buffer for JPEG): whole-frame API (JPEG in on OUTPUT, NV12 out on CAPTURE, like `coda`/`mxc-jpeg`), header parsing with the existing `v4l2_jpeg_parse_header()`, PP always on (any JPEG sampling to NV12 + scaling), stock gst `v4l2jpegdec` |
| P10 Unsupported input | Rejected cleanly by the driver (`S_FMT` / header parse) with a clear error; no CPU fallback. Known unsupported: progressive and non-interleaved JPEG, interlaced H.264 when scaling (combined mode impossible), anything above the limits in §3 |
| P11 Qt still images | **Out of scope:** `QImage` JPEG stays on the CPU (libjpeg-turbo through Qt's `qjpeg` plugin); enable `BR2_PACKAGE_QT5BASE_JPEG` (currently off, so Qt cannot load JPEG at all). "No CPU fallback" applies to video/camera streams (GStreamer/V4L2). A later `QImageIOHandler` using T9/T10 is possible without driver changes |
| P12 Pass criterion | Two layers: (1) PP on at 1:1 (NV12 to NV12, same size) gives md5 identical to the existing S1-S6 references; (2) scaled output vs ffmpeg scaled reference of the same frames: PSNR-Y >= 30 dB and SSIM >= 0.95 on every frame, no missing frames, plus a visual check on the panel. A vendor-stack golden md5 is a one-off cross-check only if numbers look wrong |

| P13 RGB output | PP RGB output as a second CAPTURE format next to NV12: **XRGB8888 in DRM terms, `V4L2_PIX_FMT_XBGR32` (`XR24`, bytes B G R X) and RGB565 (`V4L2_PIX_FMT_RGB565`)** first; ARGB4444/alpha only if needed. NV12 stays the default and wins in memory (3.1 MB vs 8.3 MB at 1080p) and bandwidth, so RGB exists for JPEG and display cases that need it. Verified through H.264 because the PP is shared. YCbCr to RGB matrix and range follow the CAPTURE `colorspace`/`ycbcr_enc`/`quantization` (H.264: from VUI, default BT.601/limited; JPEG: BT.601/full) |
| P14 Rotation | Not in scope: unavailable in combined mode for JPEG, and not needed |

## 2. Why the memory goes up in phase (a)

With the PP on, the decoder writes full-size reference pictures (+ H.264 motion vectors) into
internal buffers (`ctx->postproc.dec_q[i]`), one per CAPTURE buffer; the CAPTURE buffers hold
the scaled output.

| 1080p source to 1024x600, 12 CAPTURE buffers | Size |
|---|---|
| Today (no PP): 12 x 3.66 MB | 44 MB |
| (a) 12 x 3.66 MB full-size + 12 x 0.92 MB NV12 1024x600 | about 55 MB |
| (b) 7 x 3.66 MB (DPB 6 + 1) + 12 x 0.92 MB | about 37 MB |

Plus 2 bitstream buffers (6 MB at 1080p) in every case. (b) needs the reference lookup in
`hantro.h` (`hantro_get_dec_buf_addr`/`dec_q[vb->index]`) to use a pool index instead of the
CAPTURE index; with the 6.18 lazy allocator this is one function.

## 3. Hardware: PP capabilities and limits (VC8000NanoD)

Sources (VeriSilicon confidential, local only, not copied here):
`drivers/vpu/VC8000NanoD/from_Verisillicon/document/`
- HW Integration Guide v1.01 (2020-03-26): §2.2 decoder features (Tables 1, 2, 6), §2.3 PP features (Table 14), §3.2.3 PP performance, §3.5 data flow, §5.3 swreg100
- `Decoder_swreg_map_v6.pdf`: PP registers swreg60-swreg100

### 3.1 Combined (pipeline) mode
- Decoder output goes straight into the PP inside the core; the decoded picture still goes to
  memory (it is a reference), the PP writes its output to a second address.
- Enable: swreg60 `pp_pipeline_e = 1`; `pp_e` (standalone start) must stay 0. PP interrupt
  status bits are not used in pipeline mode (the decoder IRQ ends the job).
- Not possible with: rotation, cropping in video mode, deinterlacing, interlaced streams.
- Throughput is set by the slower of decoder and PP; scaling is the slowest PP function.
- In V4L2 every picture is post-processed in decode order into its own CAPTURE buffer, and
  userspace reorders, so B-frames are fine (the vendor guide's B-frame restriction is about its
  display-order PP, not this model).

### 3.2 Sizes
| Item | Range |
|---|---|
| PP input (combined) | 48x48 up to 16368x16368, step 16 (macroblocks) |
| PP output | 16x16 to 4096x4096 (synthesis-time maximum), width step 8, height step 2 |
| Pixel-accurate output | Optional synthesis feature (swreg100 `PPD_PIXAC_E`): steps of 1 (RGB) / 2 (chroma subsampled). Assume steps 8/2 unless the bit reads 1 |
| Board limit (our variant) | Decode up to 1920x1088 (`FMT_FHD_*` in `ma35d1_vpu_hw.c`) |

### 3.3 Scaling
- Arbitrary, non-integer ratio, set separately for width and height.
- Down: proprietary averaging filter, unlimited ratio. An optional "fast downscale" mode exists.
- Up: bicubic, 4-tap horizontal, 2-tap vertical. Max 3x width, (3x - 2) height.
- **Not allowed:** up-scale one axis and down-scale the other in the same pass (e.g. 640x480 to
  1024x400). Driver must reject (or clamp) such sizes in `TRY_FMT`; document in `ENUM_FRAMESIZES`
  only as the plain range.
- Registers: horizontal/vertical scale mode (none/up/down), ratio `(out-1)/(in-1)` per axis
  (18-bit), inverse ratio `(in-1)/(out-1)` per axis (16-bit), output width/height
  (with the extended-width bits for wide output), input width/height in MBs (+ extended bits,
  part of the 6.18 backport).
- Scaling support is a synthesis option: swreg100 `PPD_SCALE_LEVEL` = 0 none, 1 low-performance,
  2 high-performance. **Read it on the board first** (task T0).

### 3.4 Formats
- Input in combined mode: whatever the decoder produces (H.264 4:2:0; JPEG 4:0:0, 4:2:0, 4:2:2,
  4:4:0, 4:1:1, 4:4:4).
- Output: NV12 (4:2:0 semi-planar), YUYV-family 4:2:2 (raster or 4x4 tiled), configurable ARGB.
  **NV12 by default; XRGB8888 and RGB565 added in T7.**
- Colour conversion, contrast/brightness/saturation, dithering, alpha blending (not with NV12
  output), masking: not used.

### 3.5 Picture in picture
- The PP can write its output at an offset inside a larger frame (up to 4096x4096 display),
  given the frame's line length. This is what P8 (letterbox, T8) uses.

### 3.6 Decoder limits relevant to "reject cleanly"
- H.264: Baseline/Main/High up to level 5.1 in hardware; our board caps at 1920x1088.
  FMO / ASO need software entropy decoding in the vendor stack: **not supported** here.
  SVC/MVC enhancement layers not supported.
- JPEG: baseline interleaved only. Progressive and non-interleaved: **not supported**.
  48x48 to 16368x16368, step 8. Thumbnails can be decoded.

### 3.7 Performance (guide, cycles per macroblock, ideal bus)
| Operation | Cycles/MB |
|---|---|
| H.264 BP decode | 340 |
| H.264 HP decode | 426 |
| H.264 BP decode + PP | 498 |
| PP scaling 0.25x | 633 |
| PP scaling 2x | 1162 |
| JPEG 4:2:0 decode | 292 |
1080p = 8160 MB/frame. Clock to be confirmed (`vc8k_gate`); at 1080p30 the budget is
roughly 245k MB/s. Measure on the board; unclocked 1080p decode is about 28 fps today.

## 4. Kernel–userspace contract

- CAPTURE formats: NV12 (default); with T7 also XBGR32 and RGB565 (PP always on for these). When the PP is needed (`S_FMT` CAPTURE size != coded size),
  `ctx->need_postproc = true`; the decoder writes `ref_fmt` (coded size) into `dec_q[]` and the
  PP writes `dst_fmt` into the CAPTURE buffer.
- `VIDIOC_ENUM_FRAMESIZES` on CAPTURE (NV12): one `V4L2_FRMSIZE_TYPE_STEPWISE` entry,
  min 16x16, max min(4096, 3 x coded) (and for height 3 x coded - 2), step 8 / 2.
- `TRY_FMT`/`S_FMT`: align to 8/2, clamp to the range, reject mixed up/down scaling.
- 1:1 size: PP off by default (native path, as today); a module parameter forces PP on at 1:1
  for the P12 layer-1 test.
- Interlaced H.264 with a scaled CAPTURE size: fail the job/format with an error.
- Letterbox (T8): `S_SELECTION(CAPTURE, COMPOSE)` sets the rectangle inside the CAPTURE size that
  receives the scaled picture (even left/top, size rules of T3 apply to the rectangle);
  `S_FMT` CAPTURE gives the full buffer (panel) size. Default COMPOSE = whole buffer (today).

## 5. Phases

### T0 — Facts on the board
- Read swreg100 (PP synthesis config: scaling level, pixel-accurate, max output width) and
  swreg0 ID with the clock enabled (from the driver probe; `devmem` reads 0 while the clock is
  gated). Log it once at probe.
- Confirm the VPU clock rate.

### T1 — Backport the 6.18 PP refactor to 6.6 (not documented further here)

### T2 — G1 PP enable in combined mode at 1:1 (no scaling) — DONE
- Add `postproc_ops` to the ma35d1 variant; PP output format NV12 (input 4:2:0 semi-planar).
- Pass: P12 layer 1 (S1-S6 md5 identical with PP forced on).
- Result: PASS on all of S1-S6 (frame counts exact). The PP output buffers carry no MV tail
  (buffer pitch = visible size), confirming the PP path is used. Fixes needed: PP input
  size from `ref_fmt` (not the output size); NV12 output needs `out_chroma_base`
  (= luma + bytesperline * height); with the PP forced, ENUM_FMT hides the native formats.
- CMA: S6 (1080p, 1:1, 12+12 buffers) failed with ENOMEM on STREAMON at CMA 64 MB (about
  30 MB free at idle); passes at 96 MB. Scaled 1080p to 1024x600 needs less (§2).

### T3 — G1 scaler — DONE (size rules + scaled pixels verified)
- Implemented (`hantro_postproc.c`, `hantro_v4l2.c`, variant flag `pp_scaler`):
  - `hantro_postproc_try_size()`: step 8 x 2, 16..4096, up-scale at most 3x (3x - 2 height);
    mixed up/down: the up-scaled axis is clamped to the source size (down-scale wins);
    a request equal to the coded size after rounding up to 16 (visible 1080 of coded 1088)
    stays on the native path, same as before.
  - `set_fmt_cap`: `need_postproc` = forced or CAPTURE size != `ref_fmt` size.
  - Scaler registers follow the vendor driver (`ppinternal.c`), not the guide's wording:
    up: `ratio = ((out-1)<<16)/(in-1)`, `invra = ((in-1)<<16)/(out-1)`;
    down width: `invra = (out<<16)/in`; down height: `invra = (out<<16)/in + 1`.
    Output width/height bits 12:11 go to swreg71/swreg70 bits 31:30.
  - `ENUM_FRAMESIZES` on CAPTURE returns one STEPWISE entry; ENUM_FMT lists NV12 once.
- Verified (`tests/t_pp_fmt`, `make` in `tests/`, run on the board with `ma35d1_force_pp=0`):
  stepwise range per source size, step/clamp/3x limits, mixed up/down clamp, native vs scaled
  `sizeimage`, 1:1 request (also the visible 1080 of coded 1088) stays native. S1-S6 still PASS.
- Scaled pixels: S1/S3/S4/S5 scaled to 9 sizes (down both axes, width only, height only, up,
  1280x720 to 1024x600): all PASS vs ffmpeg bicubic reference. The vendor ratio formulas are
  right; the `cHworkaroundFlag` workaround was not needed. S1-S6 unscaled still PASS with the
  patched gst. Not covered: mixed up/down (clamped).
- Stock gst 1.22.9
  `v4l2codecs` cannot drive it (only DISCRETE sizes are enumerated, `select_src_format` never
  sets the CAPTURE size, output caps use the SPS display size), so the T3 pixel test uses an
  LD_PRELOAD shim on the stock `v4l2slh264dec` that turns the CAPTURE `G_FMT` into an
  `S_FMT` of `PP_W x PP_H`; frames are dumped raw (buffer pitch = sizeimage) and compared
  on the host with ffmpeg (PSNR-Y / SSIM against an ffmpeg-scaled reference, P12 layer 2).
  The stock plugin also copies frames with the SPS display size (reads past the scaled buffer,
  SIGSEGV), so the test needs `patches/gst1-plugins-bad/0005` (display size = scaled CAPTURE
  size); it is applied in the Buildroot gst tree and deployed. The real S_FMT-from-caps part
  stays in T4.
- 1080p crop: the stateless SPS control has no frame crop, so the application passes the
  visible size with `S_SELECTION(OUTPUT, CROP)` (origin 0, sizes multiple of 8) before the
  CAPTURE `S_FMT`; the PP then reads only 1920x1080 (crop8_d_e). CAPTURE `G_SELECTION`
  COMPOSE* reports the valid area. Verified: S6 to 1024x600 and 640x360, 120/120 frames,
  PSNR-Y 51.5/51.0 dB, SSIM 0.998; negative control without the crop: 29.9 dB, SSIM 0.82.
  T4 gst patch must call S_SELECTION with the SPS crop.
  The vendor `cHworkaroundFlag` (only for ASIC id 0x6731114x) is not implemented.
- Program scale mode, ratios, inverse ratios, sizes; `enum_framesizes` (stepwise); `try_fmt` rules.
- Pass: P12 layer 2 for 1080p to 1024x600, 720p to 1024x600, 640x480 to 1024x600 (up),
  1080p to 512x300; frame count exact; no kernel warnings.

### T4 — GStreamer — DONE (patch kept in the gst tree, generate into `patches/` at the end)
- Changes in `sys/v4l2codecs` (gst tree commit 7b98618): stepwise `ENUM_FRAMESIZES` -> int-range
  caps; `select_src_format` does `S_FMT` with the width/height fixed by downstream caps;
  `S_SELECTION(OUTPUT, CROP)` with the SPS crop before it; h264 display size = scaled CAPTURE
  size; h264 `getcaps` returns the template (the default one copied the downstream size onto
  the h264 sink caps -> not-negotiated).
- Verified: `run_scale.sh` 11 cases PASS with a capsfilter and no shim; S1-S6 unscaled PASS;
  user checked s10-s12 on the panel: upscale and 1:1 smooth, downscale OK with the cockpit
  1080p clip (drone 1080p clip still shows lag).
- Performance (s10, sync=false): scaled 1080p ~33.5 fps independent of the output size
  (1024x600 / 640x360 / 1024x576), unscaled zero-copy ~41.5 fps. Matches the guide's cycle
  count at 180 MHz (HP 426 + PP ~158 cycles/MB) within ~11 %. Switching VC8K to E-PLL/2
  (250 MHz, TF-A writes the protected CLKSEL0 bit 2; user-managed) did not remove the
  bottleneck, so it is probably the pipeline or DDR bandwidth, not the VPU clock.
- Not done: dedicated `waylandsink` pass criteria measurements beyond visual checks.

### T5 — Memory measurement of (a) — DONE (1024x600 and 1920x1080 panels)
- `tests/mon_cma_scaled.sh gst|cockpit [file] [sec]` (target); `cockpit_1080_30.h264`, kiosk Weston,
  `waylandsink`, capsfilter = panel size. 11 CAPTURE buffers (gst requests 11; 2 OUTPUT).
- Pinned CMA use (page cache dropped mid-run; the clip's page cache also sits in CMA and
  inflates `CmaFree` use to ~85 MB, it is reclaimable): single gst 57.4 MB, gst + Qt cockpit UI
  59.6 MB, of 96 MB CMA (~14 MB free). Matches §2 estimate (~55 MB). No ENOMEM, no dmesg errors.
- fps of this clip with sync=true: avg ~18 (15-22) - below 30, decode-bound (see T4 perf notes).
- 1920x1080 panel, CMA 120 MB, `SYNC=false`, 14 s each (pinned use / fps avg):
  1080 clip 1:1 gst 52.9 MB / 32.3; 1080 clip 1:1 + cockpit 64.0 MB / 27.6;
  1280 clip upscaled gst 57.5 MB / 46.0; 1280 clip upscaled + cockpit 70.5 MB / 38.6.
  Min free incl. page cache >= 7 MB, no errors. The Qt UI costs ~11-13 MB here (~2 MB on 1024x600).
- Decision on T6 (b): (a) fits in 96 MB with the Qt UI; (b) only if more clients share the CMA.

### T6 — (b) decoupled full-size pool (P3 b) — NOT REQUIRED (deferred)
- T5 shows (a) fits (53-71 MB pinned, single decoder + Qt UI). Revisit only for several simultaneous
  1080p decoders (dashboard demo, not measured) or a smaller CMA (saves ~40 MB per decoder).
- Only after T5; pool of DPB + 1 full-size buffers; same pass criteria as T2/T3.

### T7 — RGB output in the PP, verified on H.264 (P13) — DONE
Order: before JPEG, because JPEG needs RGB and this is testable with the existing H.264 path.
- Driver: PP output format registers (RGB mode, 32/16 bit, channel masks, endian/swap),
  YCbCr to RGB matrix and range registers (vendor `PPSetRgbBitmask`, `PPSetRgbTransformCoeffs`);
  CAPTURE ENUM_FMT lists NV12, XBGR32, RGB565; sizeimage = bytesperline x height; RGB forces PP on;
  `colorspace`/`ycbcr_enc`/`quantization` reported and honoured (H.264 limited range BT.601 by default).
- gst: `v4l2codecs` already negotiates the CAPTURE format from downstream caps; check that
  `video/x-raw,format=BGRx` and `RGB16` work with the capsfilter and `waylandsink`.
- Pass: `run_scale.sh`-style cases (1:1 and scaled, 1080p to 1024x600 and 720p to 1024x600 up)
  with XBGR32 and RGB565; host compare against ffmpeg `scale` + `format=bgr0`/`rgb565le` with the
  same matrix/range: PSNR >= 35 dB (HW vs software rounding, to be confirmed), exact frame
  count, correct channel order (red/blue not swapped: test with a colour bar stream).
  S1-S6 and the NV12 scaled cases still pass; panel plane check (`XR24`/`RG16` scan out on the overlay).
- Not goals: speed or memory win (NV12 is better everywhere); alpha formats.
- Result (1024x600 panel image, CMA 120 MB, `tests/run_rgb.sh` + `cmp_rgb.sh`): all PASS.
  Unscaled 320x240: BGRx 53.0 dB, RGB565 44.4 dB (matrix and byte order exact). Scaled to 1024x600:
  1080p 45.2 dB, 720p/480p about 30 dB. The 30 dB cases are not a matrix error: luma rms 1.15, chroma
  error unbiased at colour edges (HW chroma scaling differs from ffmpeg bicubic), so the scaled limit
  is 29 dB, unscaled 40 dB. 1080p to 1920x1080 RGB565 1:1 (crop of coded 1088) 120/120 frames.
  NV12 scaled `run_scale.sh` 11 cases still PASS. Panel: BGRx on the overlay, XR24 1024x600 with a
  changing fb (zero-copy), user confirmed colours and smoothness.
- Bug found: the CAPTURE reset colorspace is JPEG, which selected full range for H.264. Full range
  now only for a JPEG stream or explicit `quantization=FULL`; BT.709 only if `ycbcr_enc`/colorspace
  say so. gst does not pass colorimetry yet (always BT.601 limited).
- CMA: 1080p to 1920x1080 XBGR32 needs about 137 MB (11 x 8.3 + 40 + 6) and fails with ENOMEM at
  120 MB (expected, P13 cost; RGB565 1080p fits). Use NV12 at 1080p; T6 would cut about 40 MB.

### T8 — Letterbox via PiP and `COMPOSE` (P8) — DONE
- Driver: `S_SELECTION(CAPTURE, COMPOSE)` accepts a rectangle inside the CAPTURE size; PP output
  base = buffer base + offset, line stride = full buffer width (`display_width`); scaler sizes and
  step rules apply to the COMPOSE rectangle; borders cleared once when buffers are allocated
  (NV12: Y=16, UV=128; RGB: black); chroma offset even. Check the PiP size limit (guide: 1920x1088,
  features: 4096) and the offset alignment on the board. Works for NV12 and RGB (T7).
- gst (`v4l2codecs` h264dec): new property `add-borders` (name as in `videoscale`): when true, fit the
  source display aspect into the downstream size, set COMPOSE, and keep the caps at the downstream
  (panel) size. Default false keeps today's stretch.
- Tests: pixel compare against ffmpeg `scale` + `pad` (black bars exact); 1024x600 clip on 1920x1080
  (bars 40 px left/right) and 1920x1080 clip on 1024x600 (bars top/bottom); `try_fmt` rejects
  COMPOSE outside the buffer or violating the rules.
- Panel pass: cockpit demo with the letterboxed video. Plane state must show NV12 panel-sized on
  plane-0 (fb changing) and the Qt UI on plane-1, i.e. the layout that failed with plain
  `waylandsink` + capsfilter (video had no plane once the UI started).

- Result (1024x600 image): all 5 cases PASS (`tests/run_letterbox.sh` + `cmp_letterbox.sh`): 640x480 to
  1024x600 (800x600@112,0), 720p to 1024x768 (1024x576@0,96), 1080p to 1024x600 (1024x576@0,12), 320x240 to
  640x360, 1024x600 to 1920x1080 (1840x1080@40,0, 584/584 frames); bars exactly Y=16/UV=128, PSNR-Y 43-52 dB.
  NV12 scale (11) and RGB (6) regressions pass. Panel: cockpit UI plus letterboxed 1080p: NV12 panel-sized
  on plane-0 (fb changing), Qt AR24 on plane-1; user confirmed the picture.
- Implementation notes: `ctx->compose` (width 0 = whole buffer, reset by `S_FMT` CAPTURE); `S_SELECTION`
  COMPOSE is `EBUSY` once buffers exist, `ERANGE` outside the buffer. PP base = buffer + top*stride +
  left*bpp (chroma: (top/2)*stride + left), stride = buffer width. Borders painted in `buf_init`
  (needs a kernel mapping, so the scaler decoder's CAPTURE queue no longer uses NO_KERNEL_MAPPING).
  The mixed up/down scaling rule moved from `S_FMT` (a letterbox buffer may be e.g. 1024x768 for 720p)
  to the COMPOSE rectangle and to STREAMON (`EINVAL`, verified with 640x480 to 1024x300).
- gst: property `add-borders` (id 16: the base decoder installs ids 1.. ignoring the offset).

### T9 — JPEG decode in the Hantro variant (kernel) (P9)
- T9a facts: JPEG bit in swreg50 (set on this board), PP JPEG input formats on this synth config;
  decoder register list for JPEG mode (swreg 3, 5, 7: `JPEG_MODE`, `JPEG_QTABLES`, restart, stream
  length, sampling), table upload (quantization, Huffman) from the vendor `jpegdec*` sources.
- T9b header: `v4l2_jpeg_parse_header()`; accept baseline interleaved SOF0 with sampling 4:0:0,
  4:2:0, 4:2:2, 4:4:0, 4:1:1, 4:4:4; reject progressive (SOF2), non-interleaved (scans with a
  subset of components), arithmetic coding, 12-bit, CMYK, size outside 48..16368, with a clear error
  (no hang). Restart intervals supported.
- T9c decode job: stream base/length, tables, PP combined mode with the input format set from the
  sampling, output NV12 or RGB (T7) with scaling/crop/COMPOSE (T3, T8). **No internal full-size
  buffer** (guide 4.7.6: frame buffer not required in pipelined mode; check that the decoder still
  needs a dummy output address). Rotation is not available.
- T9d V4L2 contract: OUTPUT `V4L2_PIX_FMT_JPEG` (one image per buffer), CAPTURE NV12/XBGR32/RGB565,
  size from the first OUTPUT header; `V4L2_EVENT_SOURCE_CHANGE` sequence like `mxc-jpeg`, so the
  stock stateful `v4l2jpegdec` can drive it (R4). JFIF colour space reported (BT.601, full range).
- Tests (host: `cjpeg`/ffmpeg to produce baseline JPEGs, a set per sampling, with restart markers,
  non-multiple-of-16 sizes such as 1023x575, large image around 12 MP): HW decode vs
  libjpeg-turbo (`djpeg`) / ffmpeg converted to NV12, PSNR-Y >= 40 dB expected unscaled (IDCT
  differences only), scaled cases per P12 layer 2; negative cases (progressive, non-interleaved,
  truncated, corrupt) fail cleanly; H.264 playback running at the same time still works (one
  core shared at job level).

#### T9 progress (work in `vpu/v4l2/jpeg/`)
- **T9a facts (board, swreg read while a decode runs):** swreg0 `0x6E645000` (ID family != 8170, so the
  vendor limits are the 8190 ones: up to 16384 wide, 268 Mpixel), swreg50 `0x1335A780`: JPEG supported
  (bit 28), progressive **not** supported (bit 22 = 0), H.264 high, bus 64 bit, max configured width 1920
  (video; the JPEG limits above are what the vendor `JpegDecInit` uses). swreg54 `0xC0040C00`, swreg99
  `0xFFFFFFFF`, swreg100 `0xFFC74780` (PP, as in T0). PP JPEG input formats (vendor `ppapi.c`):
  4:2:0 -> 1, 4:2:2 -> 4 (semi-planar), 4:0:0 -> 3, 4:4:0 -> 6, 4:4:4 -> 7 + ES 0, 4:1:1 -> 7 + ES 1
  (`swreg85[31:29]`, `swreg86[31:29]`). Registers: swreg3-8, 12-27, 40 (vendor `JpegDecInitHW`,
  `jpegdecinternal.c`); `jpeg_mode` 0/2/3/4/5/6 = 4:0:0/4:2:0/4:2:2/4:4:4/4:4:0/4:1:1; code counts in
  swreg16-26 (variable field widths); quantisation (raster order) + AC/DC values in a DMA table (swreg40,
  big-endian words, same endian/swap setup as H.264). Luma always uses HW table 1; chroma selectors
  say whether Cb/Cr use the luma table or the other one.
- **T9 design (first milestone):** own header parser (`v4l2_jpeg_parse_header` has no 4:4:0 and is a
  Kconfig dependency); OUTPUT `V4L2_PIX_FMT_JPEG` (step 16, 33..4096), visible size = size asked in
  `S_FMT` (crop, 8-pixel PP granularity) like the stateless H.264 path, header checked against the
  OUTPUT format at job time (mismatch/unsupported -> buffer error, no HW access, no hang);
  CAPTURE NV12/XBGR32/RGB565 via the PP always (combined mode, decoder output disabled, no internal
  pictures); OUTPUT queue gets a kernel mapping when the variant has the JPEG decoder; PP output limit
  4096 (>4096 JPEGs and `SOURCE_CHANGE` for stateful users come with T10). 4:1:1 only when the width
  rounds to a multiple of 32; missing DHT -> standard tables.
- Tests: `jpeg/gen_jpeg.sh` (31 images + references), `jpeg/t_jpeg_dec.c` (V4L2 tool),
  `jpeg/run_jpeg.sh` (board, `/mnt/vc8k/jpeg`), `jpeg/cmp_jpeg.sh` (host PSNR).

- **T9 board results (kernel #99):** all 26 positives decode (4:2:0/4:2:2/4:4:0/4:4:4/4:1:1/gray,
  restart markers, q10/q100, optimized Huffman, 48x48 .. 4000x3000): unscaled PSNR-Y 62-68 dB; scaled to
  1024x600 NV12 43-51 dB; XRGB 1024x600 ~43 dB. 9 negatives (progressive, arithmetic, non-interleaved,
  SOF1/16-bit DQT, truncated, corrupt, garbage, empty, 16x16) are rejected cleanly (buffer error, no hang,
  no dmesg errors). Speed: 1280x720 6 ms, 1080p 13.5 ms, 3840x2160 -> 1080p 80 ms, 12 MP 113 ms.
  Known limits: visible size has 8-pixel granularity (1000x563 is scaled from 1000x568); 4:0:0 chroma
  is 128 (ffmpeg's gray->nv12 reference has 0, not a HW difference); PP upscale limit applies to tiny
  images; SOF1 (extended sequential) unsupported, as in the vendor driver.

### T10 — JPEG userspace and camera
- Check the stock gst `v4l2jpegdec` unpatched first; patch only what fails (same approach as T4).
- `filesrc ! jpegparse ! v4l2jpegdec ! video/x-raw,width=W,height=H ! waylandsink` for stills; MJPEG
  camera (USB UVC) `v4l2src ! v4l2jpegdec ! waylandsink` at 30 fps on the panel (if a camera is available).
- Pass: scaled/letterboxed JPEG on the panel; a still next to the Qt UI keeps two planes.

#### T10 results (kernel #103, unpatched stock gst 1.22.9 `v4l2jpegdec`, `jpeg/run_gst.sh`)
- Needs Buildroot `GST1_PLUGINS_GOOD_PLUGIN_V4L2` + `_V4L2_PROBE` (the element is registered by probing
  `/dev/video0`) and `GST1_PLUGINS_BAD_PLUGIN_JPEGFORMAT` (`jpegparse`).
- Pipeline `filesrc ! jpegparse ! v4l2jpegdec ! video/x-raw,format=NV12 ! filesink`: all 23 positive
  images decode and reach EOS by themselves, PSNR-Y 62-68 dB, identical to the plain V4L2 tool
  (`cmp_jpeg.sh`); caps sizes 1920x1080, 1024x600, 1000x568 (563 rounded up to 8), 104x64; no dmesg errors.
  4k / 12 MP come out at 1920x1088 (CAPTURE default, scaled by the PP).
- Kernel fixes the stock element needed: (1) `DECODER_CMD` STOP/START with the stateful m2m helpers, no
  streaming gate (gst sends STOP while CAPTURE is still being set up; without it gst loops on empty
  buffers and never reaches EOS), LAST flag + EOS event; (2) OUTPUT `ENUM_FRAMESIZES` step 1 (with step 16
  gst built EMPTY sink caps for heights such as 1080/563/600 -> `not-negotiated` in jpegparse).
- Not working with the stock element (-> T11 gst patch): scaling or RGB via downstream caps. `v4l2videodec`
  derives its sink caps from downstream, so `v4l2jpegdec ! video/x-raw,width=1024,height=600` rejects a
  1280x720 input in `jpegparse` before any S_FMT. Still to do: patch `v4l2videodec` negotiation
  (downstream size/format -> CAPTURE S_FMT), JFIF colourspace on CAPTURE, MJPEG file (`avidemux`/`qtdemux`).

### T11 — Measurements and wrap-up
- JPEG throughput (spec: 250 Mpixel/s at 200 MHz, about 225 at 180 MHz) and its effect on a
  running H.264 playback (frame delay of a 12 MP decode); CMA for JPEG, RGB 1080p and letterbox
  buffers (extend `tests/mon_cma_scaled.sh`).
- Record results here; generate the gst patch into `patches/gst1-plugins-bad/` from the gst tree
  commits (`git format-patch` from `00b38c5`), update `docs/model.md`.

#### T11a results: gst patches for the stock `v4l2jpegdec` (scaling, RGB)
- Patch `patches/gst1-plugins-good/0001-v4l2videodec-...` (gst-plugins-good 1.22.9, `sys/v4l2/gstv4l2videodec.c`):
  (1) `sink_getcaps` answers with the probed sink caps instead of proxying downstream, because downstream
  width/height is the scaling request, not the bitstream size (the cause of `not-negotiated` in `jpegparse`);
  (2) `negotiate`: do not fixate the downstream query to the native size, fixate the chosen caps towards
  the native size, `S_FMT` the CAPTURE queue to them (the driver scales / converts in the PP) and re-acquire.
  Same idea as the H.264 `v4l2codecs` patch. Install as `package/gstreamer1/gst1-plugins-good/0001-*.patch`.
  Also in `patches/gst1-plugins-bad/`: `0005` (XBGR32->BGRx, RGB565->RGB16) and `0006` (h264dec
  add-borders), generated from the gst tree; 0004-0006 apply in order on the Buildroot-patched baseline.
- Board results, `run_gst.sh` (stock `filesrc ! jpegparse ! v4l2jpegdec ! video/x-raw,... ! filesink`):
  scaled NV12 1024x600 PSNR-Y 43-51 dB on all 1280x720/1080p/4k/12MP images; XRGB 1024x600 42-44 dB (vs
  ffmpeg bicubic), native XRGB 1080p 44.8 dB, RGB565 1080p 36 dB. 48x48 and 100x60 cannot be upscaled to
  1024x600 (PP upscale limit 3x, pipeline fails to negotiate, expected). 1000x563 stays at the 8-line crop.
- Panel (kiosk Weston, `jpeg/showj.sh`): `fdsrc ! jpegparse ! v4l2jpegdec ! video/x-raw,width=1024,height=600
  ! waylandsink` of the 1080p drone JPEG: checked by the user, correct.

#### T11b results: MJPEG files through the stock pipeline
- Files: ffmpeg testsrc2 30 fps, 4 s (120 frames), mjpeg yuvj420p, as .avi and .mp4 (1024x600 and 1920x1080).
- `filesrc ! avidemux|qtdemux ! jpegparse ! v4l2jpegdec ! video/x-raw,format=BGRx,width=1024,height=600 ! fakesink sync=false`:
  1024x600 avi 0.79 s (153 fps), 1080p avi 2.6 s (46 fps, with PP downscale), 1080p mp4 2.4 s. No errors, no dmesg output.
- Real time on the panel (kiosk Weston, `waylandsink`, 1080p mp4 -> BGRx 1024x600): ends after 4.00 s, so 30 fps is kept;
  `/sys/kernel/debug/dri/0/state` shows the video on plane-1 as an XR24 dmabuf fb (not composited). CmaFree returns to the
  pre-run value after the run (no leak).
- Note: the boot-time Weston (full ini) holds the DRM master; `killall weston` before starting the kiosk one.
- Decision: JPEGs above the PP input limit are to be documented as unsupported and rejected cleanly (kernel change pending).

#### T11c: colorimetry and oversize JPEG (kernel, to be board-tested after rebuild)
- JPEG decode: CAPTURE G/S/TRY_FMT always report JFIF (colorspace JPEG, BT.601, full range, sRGB); the PP matrix follows it.
- Video (H.264) RGB output: stateless gst sets no colorimetry, so the reset default (colorspace JPEG on a non-JPEG stream)
  means "unspecified": HD (>= 720 lines) now uses BT.709, SD BT.601; limited range. Explicit colorimetry from userspace still wins.
  NV12 output has no conversion and is unaffected. Better long term: gst sets colorimetry from the SPS VUI.
- JPEGs larger than 4096 in either direction are rejected at parse (buffer error, no hang); documented limit. Negative test
  `neg_oversize_4200x600.jpg` added to `gen_jpeg.sh`.

#### T11c results (kernel #106)
- `run_jpeg.sh all`: all positives decode, all 10 negatives (incl. `neg_oversize_4200x600`) rejected cleanly, no dmesg output.
  RGB PSNR (j10, 1024x600) 42.72 dB, identical to before: JFIF colorimetry was already effectively used, now it is explicit.
  cmp FAILs are the known harness cases (4k/12MP at the 1920x1088 default, 8-line crop of 1000x563, > 3x upscales, j11 buffer 1024x608).
- H.264 1080p -> BGRx 1024x600 (BT.709 fallback): plane-1 XR24 dmabuf, panel colours judged correct by the user.
- Board note: the image's `/etc/profile.d/weston.sh` uses `XDG_RUNTIME_DIR=/tmp/xdg`, `WAYLAND_DISPLAY=wayland-1` (Weston 10) and starts the desktop-ini Weston at login; use that one (an earlier note and `showj.sh` wrongly used `/run/user/0`).

#### T11d results: throughput and interleaving (kernel #106, `t_jpeg_dec -n 30`, per-frame VPU time, no display)
| image | native NV12 | -> 1024x600 NV12 | -> 1024x600 XRGB |
|---|---|---|---|
| 48x48 / 100x60 | 0.2 ms | 0.3 / 0.5 ms | 0.3 / 0.5 ms |
| 1024x600 | 4.6 ms (217 fps) | 4.6 | 4.7 |
| 1280x720 | 6.0 ms (167 fps) | 9.2 | 9.2 |
| 1920x1080 | 13.4 ms (75 fps) | 20.0 (50 fps) | 20.0 |
| 3840x2160 | 80 ms | 76.6 | 76.6 |
| 4000x3000 (12 MP) | 113 ms | 110 | 110 |
- Output format (NV12 vs XRGB) costs nothing. PP downscale adds ~50% at 720p/1080p (PP is the slower stage there); for 4k/12MP the
  decode dominates (~9 ns/pixel... i.e. ~110 MP/s) and the downscaled output is slightly faster (smaller write).
- Interleaving: H.264 1080p (s10, 750 frames, fakesink sync=false) alone 25-26 s; with a concurrent 12 MP JPEG loop (300 frames)
  52 s, i.e. ~2.1x slower while overlapped (H.264 gets ~48% of the VPU), JPEG 113 -> 132 ms avg. Both progress (m2m job round-robin,
  no starvation, no errors, no dmesg warnings); CmaFree unchanged (66.9 MB). A 12 MP decode blocks H.264 for ~113 ms per image
  (3-4 dropped frames at 30 fps), so on a live H.264 stream large JPEGs should be avoided or rate limited.

#### T11e results: 1920x1080 panel (kernel #107, boot Weston with `weston.ini`, `/tmp/xdg`)
- MJPEG Jelly (1080p) -> `v4l2jpegdec ! video/x-raw,format=BGRx,width=1920,height=1080 ! waylandsink` (no scaling): plane XR24
  dmabuf, correct colours and smooth per the user; the display shows underflow at 1080p XRGB (expected, display bandwidth;
  not a decoder issue). CmaFree dropped from 72 MB to 18 MB while playing (JPEG CAPTURE pool of 8.3 MB buffers + Weston).
- H.264 1080p -> BGRx 1920x1080 fails: `v4l2slh264dec` needs 12 CAPTURE buffers x 8.3 MB = ~100 MB, the allocator gets 11
  (`cma_alloc ... 2025 pages`), gst reports "Not enough memory to allocate source buffers". CMA is 120 MB total, so it is a
  capacity limit. Same stream as NV12 (3.1 MB/buffer) or scaled to 1024x600 works. Options: cap the CAPTURE pool
  (`patches/gst1-plugins-bad/experimental-0004`, not part of the series), larger CMA, or RGB16 (4.1 MB/buffer).
- Workaround: H.264 1080p -> `video/x-raw,format=RGB16,width=1920,height=1080 ! waylandsink` (VPU converts to RGB565, no
  scaling needed) works on the 1080p panel: plane RG16 dmabuf, looped ~2 min, user: correct, no display underflow (RGB565 halves
  the scan-out bandwidth vs XRGB). `fakesink` runs of RGB16 1080p, RGB16 720p and BGRx 720p also pass; only BGRx 1080p fails.
  CmaFree during playback is ~0 (24-136 kB, no `cma_alloc` failures in dmesg): it fits but with no headroom, so no second
  1080p client at the same time.

#### T11f results: two H.264 videos at once, both on the PP (kernel #107, 1024x600 panel, `tests/run_dual.sh`, ivi-shell, no Qt)
- Layout: layer 1000 = primary plane (full panel), layer 2000 = overlay (centred). Two `v4l2slh264dec` instances, own `waylandsink` each. Plane state: both NV12 dmabuf, plane-0 1024x600, plane-1 512x300+256+150, plane-2 unused.
- 1024x600 clip on A (1:1) + same clip scaled to 512x300 on B, sync=true, 20 s: 29.9 / 29.9 fps, 0 dropped, no dmesg; CmaFree 78 -> 42 MB. sync=false: 69 / 68 fps (about 137 fps combined).
- 1080p clip scaled to 1024x600 on A + 1024x600 clip scaled to 512x300 on B: A 31.5 fps, B only 15-18 fps (1 dropped), and one `cma_alloc ... 267 pages, ret -12` in dmesg (CmaFree min 10 MB). A 1080p stream takes nearly the whole VPU (about 33 fps alone), so the second one is decoder-bound.
- Constraint: the primary plane cannot be moved or shrunk, so only the overlay video can be a smaller window.

#### T11g: V4L2 format name for 32-bit RGB, and the gst 1.24 port
- The PP writes the word `0xffRRGGBB` little endian, i.e. bytes B G R X, which V4L2 names `V4L2_PIX_FMT_XBGR32` (`XR24`, same as DRM `XR24`). The driver had reported `V4L2_PIX_FMT_XRGB32` (`BX24`, bytes X R G B), which gst 1.22 mapped to BGRx by accident and 1.24 maps (correctly) to xRGB, so stock `v4l2jpegdec` could not offer BGRx on 1.24. Driver renamed to XBGR32 (6.6, 6.12, 6.18); stock gst now maps it to BGRx, so only `v4l2codecs` (patch `0005`, now `XBGR32->BGRx`) needs a map line; the uncommitted `gstv4l2object.c` edit in the 1.22.9 good tree was dropped.
- Verified: 1.22.9 + kernel 6.6.93: stock `v4l2jpegdec` offers `{NV12, BGRx, RGB16}`, scaled BGRx has no red/blue swap (swapped compare 5 dB), NV12 Y 51.7 dB against the ffmpeg reference (full range); H.264 NV12/RGB16 on plane-1, H.264 BGRx passes after rebuilding bad with the new `0005`.
- gst 1.24.13 port (`patches/gst1-plugins-bad/1.24/`, good `0001` unchanged): 1.24 `select_src_format` fixates the whole caps, which collapsed the width/height range offered by `waylandsink` to 16x16 and asked the driver to scale to it; the size is now read before the fixate and counts only when downstream fixed it. 1.22.9 only fixates `format`, so it was never affected.

### T12 — `V4L2_EVENT_SOURCE_CHANGE` for the stateful JPEG decoder
Stateful-only: the stateless H.264 path (`v4l2slh264dec`) parses the SPS in userspace and has no event, so this
touches only `V4L2_PIX_FMT_JPEG`. Today the stock `v4l2jpegdec` works without it because gst only waits for the
event when the OUTPUT format has `V4L2_FMT_FLAG_DYN_RESOLUTION` (`gstv4l2videodec.c` around line 987) and takes the
size from the `jpegparse` caps instead. What is missing: a size change inside a stream without new caps (MJPEG,
camera), and plain V4L2 apps that do not parse JPEG headers.
- Kernel (model: `mxc-jpeg`, decoder interface spec): set `V4L2_FMT_FLAG_DYN_RESOLUTION` on the JPEG OUTPUT format;
  allow `vidioc_subscribe_event` for `SOURCE_CHANGE` (today only ctrl events and EOS); parse the header of the
  first OUTPUT buffer and of every buffer whose size differs from the current one; on a change update the CAPTURE
  format (native size, previous CAPTURE format and colorimetry kept), queue the event with
  `V4L2_EVENT_SRC_CH_RESOLUTION`, mark the last CAPTURE buffer before the change with `V4L2_BUF_FLAG_LAST`, and hold
  the job (no decode into the old buffers) until userspace has restarted CAPTURE (STREAMOFF, REQBUFS, STREAMON).
- Contract with good `0001`: after the event gst re-negotiates; the downstream size must still win (CAPTURE `S_FMT`
  to the downstream size after `G_FMT` reported the native one). Check this first: it is the risk of the step.
- Tests: `t_jpeg_dec` extension (subscribe, decode a sequence of images with 2-3 different sizes, expect one event per
  change, `LAST` on the right buffer, pixels correct after each change); MJPEG file with a size change in the middle
  (ffmpeg concat of two sizes) through the stock pipeline, scaled and unscaled; `run_jpeg.sh all` and the T11a/b cases
  as regression; the negative set still rejected cleanly.

#### T12 implementation (kernel synced to the build tree, to be board-tested after the rebuild)
Modelled on `mxc-jpeg` (the stock `v4l2jpegdec` is known to work with it). Files: `hantro_v4l2.c`, `hantro_g1_jpeg_dec.c`,
`hantro_drv.c`, `hantro.h`; the three objects pass `gcc -fsyntax-only` with the kernel flags.
- Module parameter `hantro_vpu.jpeg_srcchg` (default 1, `/sys/module/hantro_vpu/parameters/jpeg_srcchg`): 0 gives the old behaviour
  (no `DYN_RESOLUTION` flag, no event, a size mismatch is a job error). It is the A/B switch for risk R10.
- JPEG OUTPUT `ENUM_FMT` reports `V4L2_FMT_FLAG_DYN_RESOLUTION`; `vidioc_subscribe_event` (new) accepts `EOS` and `SOURCE_CHANGE` (decoder
  with the parameter on) and passes everything else to the control subscription (`v4l2_ctrl_subscribe_event` alone refused `EOS`).
- Initial event: `REQBUFS(OUTPUT)` arms it; the first OUTPUT buffer queued while CAPTURE is not streaming is parsed in `buf_queue`
  (`hantro_jpeg_dec_peek`) and announced. Apps that start CAPTURE first (like `t_jpeg_dec` without `-E`) get no event.
- Size change inside the stream: `device_run` finds a different 16-aligned size, calls `hantro_jpeg_source_change()` and returns
  `-EAGAIN`: the job ends without consuming the buffers (power and clocks released). The function rewrites `src_fmt` (size only,
  `sizeimage` kept), the crop and the CAPTURE format (size back to native, pixel format kept, compose reset; `jpeg_chg_apply`
  lets it pass the "CAPTURE has buffers" check), queues the event, and if CAPTURE streams returns the next free CAPTURE buffer
  empty with `LAST` (`next_buf_last` when none is queued). `job_ready` returns 0 while the change is pending, so no job can write
  into the old buffers; the hold ends when CAPTURE streams again (STREAMOFF, REQBUFS, STREAMON). QBUF of the CAPTURE buffers is
  checked against the new `sizeimage` by `buf_prepare`, so an old buffer cannot be reused.
- Not done: only a change of the 16-aligned size counts (1000x563 to 1008x570 keeps the old visible crop); the sampling or
  JFIF colour does not matter (CAPTURE is NV12/RGB); no `V4L2_EVENT_SRC_CH_COLORIMETRY`.
- Test: `jpeg/t_jpeg_dec -E` (one fd, images in order, OUTPUT starts as 64x64, restart sequence per the stateful spec; pass = every
  image decodes, one event per size change plus the first, `LAST` before every restart) and `run_jpeg.sh ev`
  (no change, same size with other sampling, 1024x600 to 1280x720 to 1920x1080 to 1024x600 to 1000x563 native, and the same as XRGB scaled to
  1024x600). Then the gst cases with the flag on and off: `run_gst.sh` (stock `v4l2jpegdec`, scaled and RGB), MJPEG files (T11b),
  `showj.sh`; and an MJPEG file with a size change in the middle (ffmpeg concat). Regression: `run_jpeg.sh all`.

#### T12 results (kernel #117, `jpeg_srcchg=1`)
- `run_jpeg.sh ev`: all PASS. One initial event for 3 equal images; none extra for 4:2:0/4:2:2/4:4:0 at the same size; the sequence
  1024x600, 1280x720, 1920x1080, 1024x600, 1000x563 gives 5 events and 4 `LAST` buffers, each image decodes at the right size
  (native, and XRGB scaled to 1024x600 where format and scale survive every change). No dmesg output.
- `run_jpeg.sh all`: 83 PASS (positives and `-n` cases), 10 negatives rejected cleanly, no dmesg output.
- Stock gst `run_gst.sh` over the 23 images with the flag on: NV12, BGRx and RGB16 scaled to 1024x600 all OK; PSNR-Y 43-51 dB as in T11a
  (j12/j13 1000x563 20 dB, j16/j17 not upscalable: the known cases); native 62-67 dB. MJPEG 1080p mp4 to BGRx 1024x600: 2.4 s, same as the flag off.
- Visible rectangle: without a visible-size `S_FMT` the CAPTURE rectangle is the 16-aligned picture (1024x608 for 1024x600). That is the
  old behaviour, not a T12 effect; the `-E` test accepts it.
- Found: gst on a stream with sizes changing inside (`cat` of JPEGs of 1024x600/1280x720/1920x1080 into one file, `jpegparse`) stalled: after the
  event gst queues its old CAPTURE buffers back and `buf_prepare` refused them ("plane 0 is too small"). Fix: while the change is pending
  `buf_prepare` skips the CAPTURE size check (as `mxc-jpeg` does), and the job checks the size of the buffer it writes into
  (`hantro_g1_jpeg_dec_run`), so a buffer queued before CAPTURE restarted cannot be overrun. Two more lost-drain cases fixed: a `DEC_CMD_STOP` issued while a change is pending, or already draining when the change is found, is replayed at CAPTURE restart (`jpeg_stop_pending`); `buf_prepare` also clamps the CAPTURE payload to the plane size. Retested on #121: `ev` all PASS, `all` 97 PASS, gst on a 10-image mixed-size MJPEG stream ends for NV12/BGRx scaled and native with the flag on and off, dmesg clean.

### T13 — Shared NV12 canvas: several decoders write into one buffer (option A)
Goal: split screen (e.g. 2x2 surveillance on the 1024x600 panel) with no compositing at all: every decoder's PP
writes its picture into its own rectangle of one panel-sized NV12 buffer shown on the primary plane (Qt UI stays on
the overlay, AR24). Builds on T8 (COMPOSE / PiP offset, stride = canvas width). The GC520 is not used. The VPU decode
cap (1080p30 total, in the spec) bounds the sum of the sources; measured on the 1024x600 panel only.
- T13a kernel, imported CAPTURE buffers: CAPTURE already allows `VB2_DMABUF`. `hantro_buf_init` paints the whole buffer
  whenever `compose` is set, which on a shared canvas would erase the other quadrants: do not paint imported (DMABUF)
  buffers, the owner clears the canvas once. Check that the PP base/stride from COMPOSE are computed from the imported
  buffer's DMA address, that `sizeimage` checks accept a canvas larger than the picture, and the quadrant offset
  alignment (left multiple of 8, top even; 512x300 quadrants of 1024x600 fit). Extend `tests/t_pp_fmt` (COMPOSE on a
  DMABUF CAPTURE queue, offsets, `EBUSY`/`ERANGE` as in T8).
- T13b test app (`tests/t_canvas`, plain V4L2 + KMS, no gst, no Qt): allocates the canvas as a dumb buffer (or CMA
  dmabuf heap), exports it, opens N decoder contexts (stateless H.264 from Annex B files, reusing the T2/T3 test
  decoder code), imports the same canvas into every context with its own COMPOSE rectangle, and sets the canvas as
  the primary plane fb once. Every decoder writes in place, so the plane is never flipped.
  Steps: 1 stream into a quadrant (pixels vs ffmpeg `scale`+`pad`, as T8); 2 streams; 4 streams of 1024x600/720p clips
  scaled to 512x300 (fps per stream, sync to source rate, CMA, no dmesg).
- T13c tearing check on the panel: every quadrant is written while it is scanned out, so a quadrant can show the
  top of the new frame and the bottom of the old one for one refresh. Decode of a 512x300 output is short, so it may
  not be visible; judge on the panel with motion clips. If it is visible, the fix is a second canvas plus a copy
  (option B2, see §6) - not in this stage.
- Pass: 4 streams on the 1024x600 panel at their source rate (within the spec cap), every quadrant correct
  (P12 layer 2 per quadrant from a captured canvas), Qt UI on the overlay unaffected, no CMA errors, no tearing visible
  to the user.
- Not in T13: gst integration (see `gst/plan.md`), layouts other than a fixed grid, mixing JPEG and H.264 sources (`gst/plan.md` T3).

#### T13 results (kernel #122, JPEG sources)
- Deviation: no stateless H.264 request-API test app exists (the T2/T3 runs went through gst), so `tests/t_canvas` feeds raw MJPEG
  streams. The PP, COMPOSE and imported-canvas path is the same for H.264; an H.264 canvas run needs gst or a new app.
- T13a: `hantro_buf_init` no longer paints DMABUF CAPTURE buffers. Before the fix (#121) a context started late erased the
  earlier cells (staged start, 1 frame each: cells 0-2 all Y=16); on #122 all four cells keep their picture.
- A source of exactly the panel size stays native (1024x600 -> CAPTURE 1024x608), so the canvas buffer is 1024x608 and KMS shows
  the top 600 lines (`t_canvas` takes the format the driver returns).
- 2x2 grid of 512x300 cells (1024x600 and 1080p sources): cells are bit-exact with a stand-alone `t_jpeg_dec -s 512x300` decode;
  PSNR-Y 27 dB vs ffmpeg bicubic (PP down-scale differs; `cmp_canvas.sh` threshold 25 dB); unused cells stay Y=16; no dmesg output.
- Rate: decode of one 1024x600 frame 6 ms, one 1080p frame 19.6 ms (into 512x300); the VPU is serial, so 600/1080/600/1080 gives
  about 20 frames/s per source (the sum of the four, 50 ms). Not 30 fps: bounded by the two 1080p JPEG decodes.
- T13c: 2x2 canvas on the panel (weston stopped, 20 fps, 30 s, every quadrant written in place while scanned out): user's visual check shows
  correct output, no flicker, no tearing. Option B2 is not needed for this load.
- Not done: `t_pp_fmt` COMPOSE-on-DMABUF checks, H.264 sources,
  positioning from gst (stock `v4l2videodec` has no per-element canvas/compose property; to be looked at later).

### Split screen from gst
Continued in `gst/plan.md` (repo root) (module `nucanvas`, T1-T5 there): decoders of both codecs write into one canvas positioned from one gst command line.

## 6. Not in scope (now)
- Hardware decode for Qt still images (`QImage` / `QImageIOHandler`); stays on libjpeg-turbo (P11).
- Rotation (not available in JPEG combined mode), deinterlacing, alpha blending, standalone PP
  (memory-to-memory scaler node).
- RGB with alpha channel and RGB as a performance path (NV12 wins in memory and bandwidth).
- Upstream submission (keep patches upstream-shaped anyway).
- gst `v4l2convert` (and any standalone raw-to-raw PP node): does not fit. `v4l2convert` needs a V4L2
  mem2mem device with raw frames on both queues; our node is a stateless decoder (coded slices on OUTPUT)
  and the PP only runs in pipeline mode behind it, so the element finds nothing to use. A standalone PP
  node would be a second m2m device with its own queues and job scheduling (about T9 size) and would only
  add scaling of non-decoder sources (camera, software decode), which the GC520 2D engine (`etna2d`)
  already covers zero-copy. Revisit only if such a source needs the VPU scaler.
- Split screen option B2 (fallback if tearing or B-frame order is a problem; T13c showed no tearing for I-only MJPEG): decoders write small NV12 buffers, the GC520 copies
  them into a canvas as raw planes (Y as an A8 surface, UV as a 16-bit surface at half width/height); the GC520 cannot
  write NV12 as a converting blit (`docs/2D Graphic Engine.docx`: NV12 destination only as multi-destination). No
  conflict with the VPU (separate devices, shared only DDR and CMA; ordering by DQBUF before the blit since Hantro sets
  no fences); the GC520 is time-shared with the Qt QPA plugin. An XRGB canvas through filter blit (YUV to RGB) is the
  last resort (4x the bandwidth). Plain Weston with one `waylandsink` per stream is rejected: only two planes, the rest
  is pixman (CPU).

## 7. Risks
| # | Risk | Mitigation |
|---|---|---|
| R1 | PP scaling not synthesised (swreg100 scale level 0) | T0 first; if 0, the plan stops at T2 |
| R2 | Combined-mode scaling slower than 1080p30 | Measure in T3; fast downscale mode; lower panel targets |
| R3 | 6.18 backport touches shared code (`ref_fmt` in G2/VP9/HEVC) | Only G1 H.264 is built; S1-S6 regression after T1 |
| R4 | `v4l2jpegdec` expects stateful behaviour the Hantro m2m core lacks | Prototype the event sequence early in T9d; model on `mxc-jpeg` |
| R6 | PiP limit: guide says 1920x1088 displays, features table 4096 | Test on the board in T8; 1080p panels need only 1920x1080 |
| R7 | YCbCr to RGB matrix/range wrong or rounding differs from ffmpeg | Test with colour bars first (T7); compare PSNR, not md5 |
| R8 | JPEG register programming (tables, restart, odd sizes) is the largest single task | T9a facts first; vendor `jpegdec*` as reference; small stream set |
| R9 | A large JPEG delays H.264 frames (one core) | Measure in T11; job granularity is one image |
| R10 | `SOURCE_CHANGE` puts gst on its "wait for event" path, which may override the downstream size of good `0001` | Test the stock pipeline first in T12, adapt `0001` if needed |
| R11 | Decoders writing a scanned-out canvas tear | T13c judges on the panel; B2 (second canvas + GC520 copy) as fallback, out of scope now |
| R12 | COMPOSE/PP base wrong on imported dmabufs, or a context clears the shared canvas | T13a: no painting for DMABUF, `t_pp_fmt` checks before the multi-stream app |
| R5 | CMA pressure in (a) at 1080p (about 61 MB with bitstream) | Enlarge CMA (P5); T6 |
