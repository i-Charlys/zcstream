# zcstream

[![CI](https://github.com/i-Charlys/zcstream/actions/workflows/ci.yml/badge.svg)](https://github.com/i-Charlys/zcstream/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Formal Model: TLA+](https://img.shields.io/badge/Model-TLA%2B%20%2F%20TLC-6e40c9.svg)](proofs/README.md)

Ultra-low-latency GPU & CPU video streaming pipelines and Parsec/Moonlight-style bidirectional peripheral I/O, built on top of [`zcrudp`](../zcrudp) and [`zcvid`](../zcvid):

1. **Direct NVENC (`nvEncodeAPI64.dll`) + D3D11/DXGI Zero-Copy** (`zcrudp_stream_bench.exe`)
2. **Pyrowave (Vulkan Compute Wavelets) + Winsock RIO Batch TX** (`zcrudp_pyrowave_bench.exe`)
3. **Zcvid HLSL/CPU Hybrid Pipeline + Live Desktop Streamer** (`zcrudp_zcvid_bench.exe`, `zcrudp_stream.exe`) with full peripheral I/O

> [!NOTE]
> **AI-Built Project & Systems Benchmark**
>
> Together with [`zcstream-app`](https://github.com/i-Charlys/zcstream-app) and [`zcvid`](https://github.com/i-Charlys/zcvid), `zcstream` is **designed, written, benchmarked, and model-checked by AI** as a real-world engineering benchmark covering DXGI Desktop Duplication, D3D11 HLSL compute shaders, NVENC/Vulkan GPU interop, Winsock RIO batching, low-latency peripheral forwarding, and TLA+ protocol verification (`proofs/ZcTransport.tla`).
>
> Benchmarks compare our custom Zcvid pipeline directly against NVIDIA hardware NVENC H.264 on identical fractional-motion sequences—documenting openly both where Zcvid wins and where NVENC remains ahead (`2.9`–`4.3 dB` on camera panning), alongside experiments tested and discarded.
>
> The underlying network transport (`zcrudp`) and NAT traversal (`zpsync`) live in separate companion repositories, and standalone research mathematics / Lean 4 formalizations (`48` modules) + Hahn-Weil shaders reside in [`zcmath`](../zcmath) (split from `zcvid` at `82cc51d`, verified at `9e21d6d`).

---

## Measured Pipeline Latency (NVIDIA TITAN RTX, 1920×1080 @ 120 fps, loopback)

| Pipeline | Encode + Decode GPU | Network TX + RX (`zcrudp`) | Total p50 |
| :--- | :--- | :--- | :--- |
| **NVENC Direct (H.264, 25 Mbps, ARGB Zero-Copy)** | ~2.6 ms | ~82 µs | **3.33 ms** *(min 2.23 ms)* |
| **Pyrowave (Wavelets, ~120 Mbps) + Winsock RIO** | **~0.50 ms** *(0.29 + 0.21 ms)* | ~785 µs *(~105 pkts/frame)* | **1.33 ms** *(min 1.20 ms)* |
| **Zcvid HLSL Hybrid (TITAN RTX zero-copy `--synth`, `2.2 Mbps`)** | `~0.61 ms` enc / `0.08 ms` GPU dec | ~28 µs TX | **`0.80 ms` p50** *(vs `1.50–1.73 ms` enc on saturated `26.8 Mbps` `MULTI` motion w/ PCIe upload, 0 px drift)* |

Under simulated degraded network (`--nasty`: 5% random loss + 8% 3-pkt bursts + 15% reordering + 5% duplicates + 2–5 ms OWD/jitter), Cauchy $\mathrm{GF}(2^8)$ FEC (`--fec 3`) runs in **32 µs p50 TX** and recovers frames in 0-RTT.

---

## Parsec / Moonlight-Style Peripheral I/O (`src/zc_periph.h`, `src/zc_periph.c`)

`zcrudp_stream` provides bidirectional input and audio forwarding designed for remote desktop and game streaming:

| Channel | Wire Magic | Payload / Codec | `zcrudp_stream` CLI Flags |
| :--- | :--- | :--- | :--- |
| **Keyboard & Mouse** | `ZCI1` (`20 B`) | AT Set 1 scancodes, normalized absolute (`0..65535`) & relative mouse deltas, buttons (`L/R/M/X1/X2`), H/V wheel | `--input` / `--no-input` *(default: on)* |
| **Gamepads (×4)** | `ZCGP` (`24 B`) | Up to `4` XInput-compatible controllers (bitmask buttons, `LT`/`RT`, dual sticks) | `--gamepad` / `--no-gamepad` *(default: on)* |
| **Host Audio → Client** | `ZCA0` | 48 kHz system loopback (`10 ms` / `480`-sample frames, IMA-ADPCM) | `--audio` / `--no-audio`, `--audio-out <dev>` *(default: on)* |
| **Client Mic → Host** | `ZCM0` | 48 kHz microphone capture → virtual/host playback (`10 ms` / `480`-sample frames, IMA-ADPCM) | `--mic` / `--no-mic`, `--audio-in <dev>` *(default: off)* |
| **Device Discovery** | — | Enumerates monitors, audio output/loopback devices, microphones, and controllers | `--list-devices` |

---

## Transport Model Checking (TLA+ / TLC)

`proofs/ZcTransport.tla` exhaustively models the live `zcrudp_stream` reliability engine (64-frame history, 32 RX slots, 3 ms/10 ms `ZCNK` retries, 100 ms give-up, 150 ms `ZCSY` intra-resync, 200 ms tail probe linger). TLC verified `InOrder`, `Consistent`, `NoSilentCorruption`, and `Ends` across up to 7.9M states (`deliver4`, `safe6`, `burst4`, `resync4`) and uncovered a silent-corruption bug when skipping >8 frames or initial frames before first delivery—fixed in `src/stream_live.c` and documented in [`proofs/README.md`](proofs/README.md).

---

## Zcvid HLSL pipeline (`zcrudp_zcvid_bench.exe`)

Third prototype: the [`zcvid`](../zcvid) compute shaders (`cs_5_0`)
encode and decode YCbCr in VRAM with per-tile motion vectors. Motion vectors
travel on the FEC-protected path, delta records on the unprotected one.

`--psnr` reports the luma PSNR and a closed-loop check: the number of pixels
whose encoder reference differs from the decoder output. It must be `0` on a
clean link; under simulated loss the two diverge until the leaky integrator
and the rolling Intra-Refresh bring them back.

The source is the desktop when Desktop Duplication is available, otherwise a
GPU-rendered test pattern, so bitrate depends on what is on screen. A desktop
of another size or pixel format than the stream (a game that switched the
display mode, an HDR desktop) is scaled and converted on the GPU, aspect ratio
kept with black bars; capture restarts by itself after a mode switch.

### Bitstream

The shaders emit 8-byte records. `gpu_pipeline_zcvid_set_packed` repacks
them losslessly (sorted, gap-coded), and `gpu_pipeline_zcvid_set_entropy`
adds an adaptive range coder on top (the one in `zcvid/include/zcvid_entropy.h`):
trits are coded under the context of their left and upper neighbours, intra
samples as the error of a left/up/up-left prediction. Still lossless, and the
rate control spends the saving on more records. Measured on a 1920x1080 game
frame panned by (7, 5) px per frame at 120 fps:

| Target | Packed only | Packed + range coder |
| :--- | :--- | :--- |
| 10 Mbps | 23.6 dB at 12.5 Mbps | 31.6 dB at 8.5 Mbps |
| 25 Mbps | 31.2 dB at 20.9 Mbps | 38.5 dB at 13.5 Mbps |
| 50 Mbps | 37.5 dB at 34.4 Mbps | 39.5 dB at 20.0 Mbps |
| 400 Mbps | 40.7 dB at 128 Mbps | 40.9 dB at 40.0 Mbps |

The real bitrate stays under the target once the codec reaches its quality
floor (threshold 6).

A frame is cut into up to 32 chunks (`ZCVID_EC_MAX_CHUNKS = 32`, typically `22` at 25 Mbps `MULTI`) coded on as many threads (every logical
processor but one), about 0.3–0.5 ms encode / 0.14 ms decode at 25 Mbps. The coder is bounded in
time, not in size: each side measures what a record word costs it and spends
at most 30 % of the frame period. Records beyond that budget are not dropped
and the frame does not fall back as a whole: they follow, in the same frame,
in the packed layout. On the 400 Mbps pan above, the picture is the same
40.9 dB whether the coder runs on 23 threads (40.0 Mbps), on 1 thread
(40.9 Mbps) or with a budget of 20 000 record words (88.0 Mbps): a slower
machine pays in bitrate, never in quality. The decoder recognises every
layout from the frame header.

`zcrudp_stream` turns the range coder on only after the receiver has
announced it can read it (`ZCEC` on the control port, port + 1), so a sender
keeps working with a receiver built before the coder existed. The notice
carries the receiver's own decoding budget, which the sender never exceeds.

### Motion: quarter pel and transform intra

Tile vectors can be in quarter pels (`gpu_pipeline_zcvid_set_qpel`). The
reference is then interpolated with a separable 4-tap filter (the HEVC chroma
taps), in integers on both sides so encoder and decoder stay bit-exact on any
GPU. Bilinear interpolation was tried first: its blur builds up frame after
frame through the closed loop, and cost 1 to 2 dB against the 4-tap filter.
The motion search (`CSTileMV` + `CSMvSmooth`) refines its whole-pel winner to
the half pel, then the quarter pel, and `CSSubTileMV v2` (`gpu_pipeline_zcvid_set_mv16`,
enabled by default and negotiated via `ZCEC` bit `4`) optionally splits `32×32`
tiles into `16×16` quadrants using a 2-stage RDO closed-loop merge-MV search:
Stage 1 scores spatial `(m0, 0, L, R, U, D)` + half-pel bridge, and Stage 2
refines `±1` qpel across the 8-neighbor diamond (`QOFF[0..7]`). Both encoder
(`CSIntraT`) and decoder (`CSITrans` / `CSITransHarm` + `zcvid_gpu_cpu_dec.h`)
write column `IDCT8` outputs directly to `g_cur_yuvd` without `groupshared int`
(`gs_dec8`/`gs_dct8`) SRAM round-trips, eliminating hardware-induced `+4`
drift (`0` GPU mismatch, `0` CPU/GPU bit-exact mismatch, and `PrevShifted` qpel
indexing fix). On cuts and keyframes, GPU-autonomous **Cut-Only `ZCRB`**
(`pred = 6`, `gpu_pipeline_zcvid_set_zcrb`, enabled by default and negotiated
via `ZCEC` bit `5`) runs 2-pass Red-Black 4-directional harmonic intra via
`CSTqPassBInit` + `CSITransHarm` (`-15.4%` cut bytes on `CINEMA f60`), while
inter frames bypass Pass B via 0-group `DispatchIndirect` (`CSTqPassBInit` + indirect args only, `0 dB` quality overhead).
Rate control also tracks consecutive over-budget frames (`zcvid_rc_over_streak`)
to tighten `zcvid_tq_qp` instead of camping at the `1.25×` slack ceiling.

Measured on NVIDIA TITAN RTX (`1920×1080 @ 120 Hz`, `25 Mbps` target, `180 frames`,
`PACK=1 EC=1 QPEL=1 TQ=1 TQI=1 MV16=1` with `ZCRB=1`; clean latency timing with
`CPUDEC=0` and bit-exact verification with `CPUDEC=1 FUZZ=1`, `0` GPU mismatch,
`0` `zcvid_gpu_cpu_dec` bit-exact mismatch, `4,520` fuzzed decodes with `0` errors):

| Scene (`1920×1080`) | `Zcvid` (`MV16=1`, Cut-Only `ZCRB`) | Bitrate & Frames | Clean Latency *(avg enc / dec)* | `NVENC` Ref *(MFT NV12 BT.601)* |
| :--- | :--- | :--- | :--- | :--- |
| **`MULTI=1`** *(pan BG + UI card + HUD + sprites)* | **`48.70 dB`** *(min 48.18)* | `26.8 Mbps` (`27.9 kB/fr`, `ec 164/180`) | **`1.73 ms`** moving enc *(`0.47 ms` GPU active + 8.3 MB upload)* / `0.14 ms` dec | `30.26 dB` *(21.2 Mbps, 2.46 / 0.15 ms)* |
| **`FPAN=2.5,1.25`** *(bicubic fractional pan)* | **`40.11 dB`** *(min 39.15)* | `28.3 Mbps` (`29.4 kB/fr`, `ec 170/180`) | **`2.69 ms`** enc / `0.17 ms` dec | `31.40 dB` *(24.5 Mbps, 3.10 / 0.17 ms)* |
| **`ZOOM=2`** *(optical zoom)* | **`42.02 dB`** *(min 41.61)* | `29.3 Mbps` (`30.6 kB/fr`, `ec 170/180`) | **`2.76 ms`** enc / `0.19 ms` dec | `31.57 dB` *(22.4 Mbps, 3.08 / 0.18 ms)* |
| **`CINEMA=1`** *(hard cuts + fade + zoom)* | **`43.15 dB`** *(min 38.69)* | `26.3 Mbps` (`27.4 kB/fr`, `ec 180/180`, `f60=113.6 kB`) | **`2.20 ms`** enc / `0.17 ms` dec | `29.60 dB` *(min 27.22, 20.9 Mbps, 3.12 / 0.15 ms)* |

> **Rejected trade-offs & comparator note:** Always-on inter `ZCRB` (`-0.35 dB` on `FPAN` and `+0.44 ms`
> inter dispatch overhead due to the `52%/48%` Red/Black split), tighter Stage-2
> qpel penalties (`-1.2` to `-1.6 dB` on `FPAN`/`ZOOM`), and `8×8` MV splitting
> (`32,640` MVs ≈ `5 Mbps` bitrate overhead at a `25 Mbps` target) were measured
> and rejected. Note also that the `NVENC` comparator uses the repo's MFT/VP NV12
> 4:2:0 BT.601 conversion path while `Zcvid` stays full-chroma 4:4:4.
>
> **TITAN RTX `ZCVID_PROFILE=1 CPUDEC=1` GPU Timestamp Breakdown (`zcvid_motion_bench.exe`):**
> - **1080p `MULTI=1` (`1920×1080 @ 120 Hz`, `25 Mbps`)**: `48.70 dB` avg (`48.18` min), `26.8 Mbps`, GPU stages `584 µs` (`luma=23 mv=180 pred=57 tq=287 enc=5 dma=32`), `enc avg=1836 µs` / `dec avg=121 µs`, `mismatch=0`, `zcvid_gpu_cpu_dec bit-exact mismatch=0`.
> - **4K `v=(2,1)` (`3840×2160 @ 120 Hz`, `50 Mbps`)**: `48.14 dB` avg (`47.57` min), `34.8 Mbps`, GPU stages `2198 µs` (`luma=82 mv=652 pred=236 tq=1146 enc=6 dma=76`), `enc avg=5492 µs` / `dec avg=269 µs`, `mismatch=0`, `zcvid_gpu_cpu_dec bit-exact mismatch=0`.
> - **Standalone Hahn-Weil / Tropical Kernels (`zcmath/shaders`)**: `CS_BlellochTropicalRDO` (`82.38 µs`), `CS_J2TubularResolvent` (`39.07 µs`), `CS_TreeSurgZ2Step` (`56.71` / `85.56 µs`), and `CS_BrualdiScoreUpdate` (`16.82` / `761.76 µs`) — see [`zcmath/shaders/README.md`](../zcmath/shaders/README.md).

---

## Hardware-Agnostic GPU, SIMD & Experimental Hahn-Weil RC

- **Multi-vendor DXGI adapter selection (`src/gpu_pipeline_win32.c`)**: enumerates hardware DXGI adapters (filtering out WARP/software `0x1414`), prefers active desktop output, and supports `ZC_GPU_VENDOR` (vendor name or PCI ID) and `ZC_PREFER_NVIDIA=1` overrides. Direct NVENC (`setup_direct_nvenc`) is strictly gated on `vendor_id == 0x10DE`; non-NVIDIA adapters (AMD `0x1002`, Intel `0x8086`, Qualcomm `0x5143`/`0x4D4F4351`, ARM `0x13B5`, Apple `0x106B`) fall back cleanly to the vendor-agnostic D3D11 Zcvid `cs_5_0` compute backend.
- **Wave-agnostic HLSL `cs_5_0` shaders**: [`zcvid_encode.hlsl`](../zcvid/shaders/zcvid_encode.hlsl) and [`zcvid_decode.hlsl`](../zcvid/shaders/zcvid_decode.hlsl) use `groupshared` reductions + `GroupMemoryBarrierWithGroupSync()` with zero SM 6.0 `Wave*` intrinsics.
- **Zero-SDK Vulkan compute probe (`src/gpu_vulkan_probe.h`)**: `zc_vk_probe_devices()` dynamically loads `vulkan-1.dll`, `libvulkan.so.1`, `libvulkan.1.dylib`, or `libMoltenVK.dylib` at runtime with zero Vulkan SDK headers at compile time.
- **Portable CPU + runtime SIMD dispatch**: `CMakeLists.txt` (`ZC_SIMD=AUTO|PORTABLE|AVX2|NEON|SCALAR`) never forces `-mavx2` on ARM64, Apple Silicon, or RISC-V 64; [`zcvid_simd.h`](../zcvid/include/zcvid_simd.h) gates AVX2 behind runtime `CPUID` + `OSXSAVE`/`XGETBV`, supports NEON and pure C11 scalar fallback, and honors `ZCVID_DISABLE_SIMD=1` (verified by `tests/test_hardware_agnostic.c`).
- **Experimental Hahn-Weil Causal Rate Control (opt-in, OFF by default)**: `gpu_pipeline_zcvid_set_hahn_weil_rc(p, enable)` (`src/zc_hahn_weil_rc.h`, `tests/test_zcstream_hahn_weil.c`) is **OFF by default** and experimentally opt-in on `gpu_pipeline_portable.c` (with a no-op stub on `gpu_pipeline_win32.c`).

Blocks that need intra (disocclusion) can be coded with the 4x4 integer
transform of H.264 instead of raw samples (`gpu_pipeline_zcvid_set_transform`,
`CSIntraT` / `CSITrans`). Rolling refresh keeps the exact sample intra: making
it lossy costs more than it saves.

The same transform also codes the residual against the motion prediction
(`gpu_pipeline_zcvid_set_transform_inter`): a hybrid mode where any 4x4
block whose coded residual brings it clearly closer to the source (by a
quarter of its error at least) is transform-coded, at a qp that follows the
rate control, and the zcvid deltas refine everything else. Blocks where
the transform would not help (too coarse a qp) are left to the deltas, so
none can get stuck on a bad prediction.

Pans by a whole number of pixels per frame, which earlier tables used, hide
what sub-pixel motion costs; a real camera rarely moves that way. Same game
frame, 1920x1080 at 120 fps, 25 Mbps target, packed + range-coded; fractional
pans are rendered with bicubic resampling so every frame is equally sharp:

| Motion | Whole pel, deltas only | Quarter pel + transform intra | + hybrid (default) |
| :--- | :--- | :--- | :--- |
| pan (2.5, 1.25) px/frame | 23.8 dB | 29.1 dB | 33.0 dB |
| pan (0.3, 4.6) px/frame | 22.7 dB | 28.1 dB | 32.7 dB |
| zoom 0.2 %/frame | 26.2 dB | 32.2 dB | 36.7 dB |
| pan (0, 24) px/frame | 31.8 dB | 34.7 dB | 39.6 dB |
| pan (7, 5) px/frame | 41.7 dB | 43.5 dB | 47.5 dB |

All at the 25 Mbps target. The deltas-only codec, given 165 Mbps, reaches
32.1 dB on the (2.5, 1.25) pan and 36.7 dB on the zoom (at 157 Mbps): what
the default now does at 25 Mbps, about a sixth of the bitrate.

What makes the hybrid work is its own qp loop. Tied to the delta threshold,
the transform went as coarse as the deltas whenever they saturated and gave
up the blocks it codes best; now its qp only rises when a frame asks for more
than twice the budget, and falls as soon as it fits. Blocks are taken from a
different starting point every frame, so a full budget never starves the
same rows. Bench pattern: 49.1 dB at 35.7 Mbps (45.1 dB at 31.2 Mbps without
the new modes), 4K / 50 Mbps: 42.9 dB, `--nasty`: 46.7 dB, all 0 mismatched
pixels. The pan (0, 24) dips to 31.4 dB on some frames (39.6 dB average).

Against hardware H.264 (this repo's own NVENC path: P1 or P7, ultra-low
latency, CBR, one-frame VBV, IDR every 2 s), same sequences, 25 Mbps, both
measured against the source in luma. NVENC's decoded luma plane is compared
with the source converted the way NVENC converts it (fitted on a 300 Mbps
still: BT.709 limited range, 61.5 dB at 300 Mbps), in full-scale units:

| Motion | NVENC H.264 P1 | NVENC P7 | Zcvid (default) |
| :--- | :--- | :--- | :--- |
| pan (2.5, 1.25) px/frame | 36.3 dB (min 27.3) | 37.0 dB | 33.5 dB (min 30.6) |
| pan (0.3, 4.6) px/frame | 36.8 dB | 37.5 dB | 33.2 dB |
| zoom 0.2 %/frame | 39.8 dB | 40.3 dB | 37.4 dB |
| pan (0, 24) px/frame | 47.5 dB at 33.9 Mbps | 48.0 dB at 31.0 Mbps | 41.8 dB at 24.8 Mbps |
| pan (7, 5) px/frame | 41.7 dB (min 27.5) | 42.0 dB | 47.2 dB |
| still | 46.2 dB at 20 Mbps | 46.3 dB | 49.1 dB at 1.3 Mbps |

H.264 stays 2.9 to 4.3 dB ahead on camera motion (the vertical pan is not
comparable: NVENC overshoots its rate by a quarter). The zcvid codec wins
on whole-pel motion and still pictures, never dips (every NVENC IDR frame
falls to about 27.5 dB), and codes chroma at full resolution where H.264 has
4:2:0. Coarser chroma in the transform (qp + 15 instead of + 3) lifts the
vertical pan to 46.4 dB luma but costs 2 to 6 dB of chroma elsewhere, so it
is not the default. Coding every residual with the transform and no zcvid
deltas at all was tried too: 0.1 to 0.8 dB worse than the hybrid. Transform
coefficients are range-coded block by block (gap to the previous coded
block in blocks, per-plane presence, qp and count, zigzag steps and levels
under context): a scattered block's position cost dropped from about 19
bits, the transform took about ten times more blocks, and quality rose by
0.5 to 1.3 dB. A block is only transform-coded when that removes a quarter
of its error and at least half a level per pixel, so converged content is
not recoded every frame. A smaller inter rounding offset (1/6, 1/4 as in
H.264) lost 0.1 to 0.7 dB. What is left is 4x4 blocks only, no intra
prediction and one vector per 32x32 tile.

Tried towards a full hybrid codec, measured, and not kept (25 Mbps, same
scenes, all bit-exact):

- 8x8 luma transform (H.264 High-profile core, four 4x4 per chroma plane):
  0.1 to 0.9 dB worse. The residual left after quarter-pel prediction is fine
  detail on edges, where 8x8 brings nothing, and larger disocclusion blocks
  recode pixels that were already right. H.264 picks 4x4 or 8x8 per block.
- CABAC-style significance map (per-position "nonzero" / "last" decisions,
  levels in reverse with a "greater than 1" flag): 0.3 to 0.7 dB worse than
  the count + zigzag-step coding, with about 4 sparse coefficients a block.
- HEVC 8-tap interpolation again, now that the transform carries most of the
  residual: still 1.3 to 1.9 dB worse than the 4-tap filter.

On a fractional pan the codec codes about 6 % of the 4x4 blocks per frame, at
about 22 bits each; H.264 touches every macroblock for the same budget. The
remaining difference is in how blocks are chosen and signalled, not in
transform size, coefficient coding or interpolation.

Fractional pans still saturate the rate control at 25 Mbps (threshold 14,
half horizontal resolution for the deltas): interpolation leaves a small
residual on every edge of every frame. Disabling the half-resolution fallback
was tried and loses 0.6 to 2.6 dB.

End-to-end p50 on the bench pattern goes from 0.96 to 1.31 ms (search
refinement and the transform pass); CPU decoding drops to 0.5-0.7 ms per
frame on camera motion, fewer delta records being left to unpack. When saturated (threshold at its maximum), frames are capped at the
target instead of 25 % above it.

`zcrudp_stream` enables them only when the receiver lists them in its `ZCEC`
notice (bit 0: quarter pel, bit 1: transform blocks, bit 2: CABAC v3, bit 3: 8x8 DCT8 v4, bit 4: 16x16 merge-MV, bit 5: Cut-Only ZCRB `pred=6`). Start
the receiver first: it compiles its shaders for a few seconds before it listens. Streams that use them
are marked (a byte after the vectors, a header flag for the 9th record class),
so the plain layouts stay readable by older decoders.

### Reassembly, ordering and loss

The receiver reassembles up to 32 frames side by side. With a single slot,
the first datagram of a newer frame threw away an older one that was a
datagram short, so reordering or jitter alone, without any loss, was enough
to wreck the picture.

`zcrudp_stream` retransmits. The sender keeps its last 64 frames; the
receiver hands frames to the decoder in order, and when one is short (or
missing altogether) it asks for the fragments again (`ZCNK` on the control
port: after 3 ms, then every 10 ms) while later frames wait behind it, 100 ms
at most. Only a frame given up on after that triggers the 16-frame intra
resync (`ZCSY`). `--sim-loss PCT` and `--sim-burst PCT LEN` make the sender
drop its own datagrams to try it. 1200 frames at 120 fps over loopback,
1 parity shard:

| Sender drops | Frames lost | Resyncs |
| :--- | :--- | :--- |
| nothing | 0 | 0 |
| `--sim-loss 5` (5 % of datagrams) | 0 | 0 |
| `--sim-loss 5 --sim-burst 8 3` (about 31 %) | 0 | 0 |

`zcrudp_zcvid_bench` under impairment sends the records as small
FEC-protected slices and sends again whatever is still missing, 8 times at
most (`--resend N`, 0 to disable). A resend does not wait for datagrams the
link merely delayed: past the ordinary transit time the missing slices go out
again and the first copy to arrive is used. The bench knows what its receiver
is missing without `ZCNK` datagrams travelling back, so its latency leaves out
that return trip; `zcrudp_stream` does the real exchange.

300 frames of the test pattern, 1 parity shard. The bitrate is everything put
on the wire: fragment headers, parity and resends included.

| Link | Y-PSNR | Mismatched pixels (last frame) | Bitrate | Latency p50 |
| :--- | :--- | :--- | :--- | :--- |
| clean | 42.0 dB | 0 | 22.7 Mbps | 1.0 ms |
| `--reorder 15` | 41.9 dB | 0 | 38.6 Mbps | 2.6 ms |
| `--loss 5` | 41.9 dB | 0 | 34.1 Mbps | 1.2 ms |
| `--nasty` (about 31 % of datagrams lost) | 42.0 dB | 0 | 40.3 Mbps | 15.6 ms |
| `--nasty --fec 3` | 41.9 dB | 0 | 41.5 Mbps | 10.3 ms |
| `--nasty --resend 0` | 17.2 dB | 347 027 | 28.1 Mbps | 24.9 ms |

Protection is not free: one parity shard per 1680-byte slice adds about half
the payload as soon as any impairment is configured, and early resends
duplicate part of what reordering only delayed. Under `--nasty` a third of the
datagrams are lost and every one spends 2 to 5 ms in transit.

At 3840x2160 the same pattern gives 38.1 dB with 0 mismatched pixels. The
4-pixel intra record addresses pixel pairs on 22 bits, which reaches 8.3 Mpx;
it used to address pixels and wrapped past 4.19 Mpx (11.0 dB at 4K).

### Live session details

- **Shader cache.** Compiled shaders are kept in
  `%LOCALAPPDATA%\zcrudp\shaders`, keyed by a hash of the source, entry point,
  profile and flags. The first start after a shader change compiles (about
  2.5 s); later starts load the bytecode in about 4 ms. Creating the zcvid
  pipeline then takes about 190 ms, 145 of them in `D3D11CreateDevice`.
- **Adaptive FEC.** `zcrudp_stream` sends no parity while the receiver reports
  no loss; the first retransmission request or resync turns the `--fec`
  parity on, and 2 s without one turns it off again. The rate control is
  given what is left of the link once headers, parity and retransmissions are
  paid for (`zc_rate_budget_update`), so the wire stays at or under
  `--bitrate`.
- **Capture hints.** With desktop duplication, the move and dirty rectangles
  DXGI reports become per-tile hints: tiles nothing touched skip the motion
  search, tiles inside a moved rectangle get its vector as a candidate. On
  Windows 11 (build 26300) DXGI reports no move rectangles at all, even for a
  window dragged with the mouse, only dirty ones: the unchanged-tile hint
  works, the moved-tile one is never exercised (the motion search finds such
  vectors anyway).
- **Pacing.** The pacer runs at twice `--bitrate` (up to 4x when the delay
  feedback allows): at exactly the bitrate, any frame larger than average
  queued the frames behind it. The delay fed back to it is measured from the
  last datagram of a frame (not from before the pacer) and never from a frame
  that needed a retransmission: counting either made the pacer cut its own
  rate on every large frame, down to its minimum. Bench at 25 Mbps,
  120 fps: TX p50 / p99 from 5.3 / 15 ms to 0.17 / 0.24 ms, end to end
  0.83 / 1.37 ms; with 5 % loss and 2 ms ± 0.5 ms delay, end to end
  3.0 / 7.0 ms (was 6.3 / 12.3 ms).
- **End of session.** The sender keeps answering retransmission requests for
  200 ms after its last frame, and sends that frame's last fragment again
  (a tail probe): a last frame that lost every datagram leaves no gap for the
  receiver to notice.
- **No allocation after start-up.** Host buffers (record sort, range coder,
  decoder, capture metadata, TX history, RX slots) are sized and touched at
  creation; growing one later still works and is reported once on stderr.
- **Display deblocking.** `CSYCbCrToRGBA` smooths luma steps of at most 6
  across 4x4 block edges, after the closed loop (no drift possible). Effect
  on PSNR: 0 to +0.08 dB.
- **Dither** (`gpu_pipeline_zcvid_set_dither`, off by default): ordered 4x4
  dither on the 6-bit rolling refresh. Removes banding on gradients, costs
  about 2.6 dB of PSNR on the bench pattern.

### Motion bench

`zcvid_motion_bench` (built with the rest, needs a D3D11 GPU) moves a
picture through the encoder and decoder without the network: whole-pixel and
sub-pixel pans, zoom, PSNR, bitrate, timings, reference mismatch and decoder
fuzzing. Its header lists the options; the codec settings `zcrudp_stream`
uses by default are `PACK=1 EC=1 QPEL=1 TQ=1 TQI=1 MV16=1 ZCRB=1`:

```powershell
$env:PACK=1; $env:EC=1; $env:QPEL=1; $env:TQ=1; $env:TQI=1; $env:MV16=1; $env:ZCRB=1; $env:FPAN="2.5,1.25"
.\build\zcvid_motion_bench.exe - 2 1 25 180   # generated picture, 25 Mbps, 180 frames
```

The zcvid bench's simulated losses have no resync: a slice lost beyond
the resends leaves the last frame a few pixels off the encoder (seen once,
17 pixels, under `--nasty`). `zcrudp_stream` resyncs and lost no frame in
the same conditions.

---

## Benchmark options

All three benchmarks accept `--frames N`, `--width W`, `--height H`,
`--fec N` (0-4 parity shards per frame) and the impairment simulator:
`--loss PCT`, `--burst PCT LEN`, `--reorder PCT`, `--dup PCT`, `--owd US`,
`--jitter US`, or `--nasty` for the preset above.

| Benchmark | Extra options |
| :--- | :--- |
| `zcrudp_stream_bench` | `--bitrate BPS`, `--no-fec`, `--live` (show the window) |
| `zcrudp_pyrowave_bench` | `--target-bytes N` |
| `zcrudp_zcvid_bench` | `--psnr`, `--synth`, `--no-rio`, `--no-fec`, `--resend N`, `--no-qpel`, `--no-transform`, `--bitrate BPS`, `--live` |

With `--fec N`, up to N lost fragments per frame are rebuilt from parity. A frame split in
more than 239 fragments reuses coefficient columns, so two losses a multiple
of 239 fragments apart cannot both be rebuilt.

Once Winsock RIO is enabled on a socket, every datagram (data, parity,
delayed packets) goes through RIO: ordinary `WSASendTo` calls were observed
to fail on the connected `WSA_FLAG_REGISTERED_IO` socket these benchmarks use.

---

## Quick Install & Build (Zero-Config)

You do **not** need to manually clone 5 repositories or edit hardcoded paths:

### Option A — Full Suite One-Command Installer (Recommended)
Run `install.ps1` (Windows) or `install.sh` (Linux/macOS) from either `zcstream` or `zcstream-app`. It automatically clones/updates `zcrudp`, `zcvid`, `zpsync`, `zcstream`, and `zcstream-app` side by side, detects your compiler (`clang`, `gcc`, or MSVC), downloads `nvEncodeAPI.h`, builds all binaries + GUI, runs the test suites, and stages a ready-to-run bundle in `../dist/`:

```powershell
# Windows (PowerShell)
powershell -ExecutionPolicy Bypass -File .\install.ps1

# Linux / macOS
chmod +x ./install.sh && ./install.sh
```

### Option B — Standalone CMake Build (Auto-Fetch Enabled)
If you only cloned `zcstream`, CMake automatically downloads `zcrudp`, `zcvid`, `zpsync`, and `nvEncodeAPI.h` into `build/_deps/` when they are not present in `../` (disable with `-DZCSTREAM_AUTO_FETCH=OFF` or override paths with `-DZCRUDP_DIR=... -DZCVID_DIR=... -DZPSYNC_DIR=...`):

```powershell
cmake -S . -B build
cmake --build build --config Release -j 8
ctest --test-dir build --output-on-failure   # fragment/FEC bridge & portable pipeline tests, no GPU needed
```

*(Optional for `zcrudp_pyrowave_bench`: place `Themaister/pyrowave` in `third_party/pyrowave-master` and build `libpyrowave.a`.)*

---

## License & Citations

This repository is licensed under the **MIT License** — see [LICENSE](LICENSE).

Third-party attributions (`Pyrowave`, FFmpeg `nv-codec-headers`) and scientific/standards references (Cauchy FEC, H.264/HEVC, Jayant ADM, TLA+) are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
