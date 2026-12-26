# Metal-to-Vulkan Architecture Comparison on AMD RX 7600 (Navi 33)

This document records reproducible bare-metal hardware benchmarks on macOS comparing three Metal-to-Vulkan architectures in RedNavi on an AMD Radeon RX 7600 (Navi 33, `1002:7480`, 8 GB VRAM, PCIe 3.0 x8) with Ryzen 5 4500 (24 GB RAM) running macOS 26.6.2 (Darwin 25.6.0 `x86_64`), dual monitors (DisplayPort `1920x1080@144Hz` on Pipe 0 + HDMI `2560x1080@60Hz` on Pipe 1).

## Architectures Compared

1. **Legacy Baseline (`rx7600-daily`):**
   - Uses RedNavi's existing Metal plug-in (`RedNaviMTLDriver.bundle`), the older vendored `metal2vulkan` translator (`librn_air2spirv.dylib`, which depends on `libLLVM.dylib` and `libSPIRV-Tools.dylib`), custom LLVM-IR text stitching (`rn_air_stitch` / `rn_air_link`), and RedNavi's custom Vulkan engine (`rn_vk.c`).
2. **Approach 1 -- Translator-Only Upgrade (`exp/metal2vulkan-0.2-set1`, opt-in `RN_AIR_V2=1`):**
   - Replaces only the AIR-to-SPIR-V translator seam with upstream `steelbrain/metal2vulkan` `0.2.0` (`219300f`) via `librn_air2spirv_v2.dylib` (13 MB, links only `/usr/lib/libSystem.B.dylib`; **zero `libLLVM` / `libSPIRV-Tools` in the translator**).
   - Keeps RedNavi's own Vulkan layer, adding a Vulkan 1.3 dynamic rendering (`vkCmdBeginRendering`) and Set 1 identity bindless descriptor heap path (`rn_vk_v2.c`) for compute, render, `MTLLinkedFunctions`, and `MTLVisibleFunctionTable`.
3. **Approach 2 -- Full In-Process Runtime (`exp/metal2vulkan-runtime-inproc`, opt-in `RN_M2V_RT=1` / `/Users/Shared/rednavi-m2v-rt`):**
   - Runs upstream `steelbrain/metal2vulkan-runtime` (`219300f` + opt-in `Unplaced::HostInPlace` patch) **directly in-process on Mesa RADV under macOS** via a thin `dlopen` C ABI seam (`librn_m2v_runtime.dylib`, 17 MB, ABI v8; links only `libSystem.B.dylib` + `libiconv.2.dylib`), inspired by `reims-vgpu` (`2e3d9e5`).
   - Uses a single Vulkan 1.3 device (**0 legacy `rn_vk_shared()` opens**), batched multi-pass command buffers with timeline semaphores and automatic hazard tracking, automatic per-slot sRGB storage lowering, native `MTLHeap` (`HeapRange` / `Device::new_heap_buffer`), untimed command buffers with inline encoder reuse, and per-UID on-disk pipeline caches (`/Users/Shared/rednavi-m2v-cache/u<euid>` and `/private/var/tmp/rednavi-m2v-cache/u88`).
   - Delegates `.metallib` loading, function specialization, `MTLStitchedLibraryDescriptor` (CoreImage), and `newLibraryWithDAG:` (Apple MPS) directly to Apple's native `MTLIOAccelDevice`/`_MTLDevice` (`MTLCompilerService` binary AIR), eliminating custom LLVM-IR stitching.
   - Imports `IOSurface`, `newBufferWithBytesNoCopy:`, and `RedNaviAccel2` display BAR VRAM scanout slots **zero-copy** via `VK_EXT_external_memory_host` (`Device::import_host_memory`), using seed-gated `Form::Tiled` VRAM copies for read-only surfaces (such as 4K `'x420'` Aerial video), cached `Form::InPlace` linear GART (`Unplaced::HostInPlace`) for writable `BGRA8` surfaces, and direct `blit_copy_tex_to_buf` into leased BAR VRAM scanout buffer slots.

## Head-to-Head RX 7600 Hardware Benchmark Suite

| Test | Legacy (`rn-air2spirv` + `rn_vk.c`) | Approach 1 (`RN_AIR_V2=1`, Translator Only) | Approach 2 (`RN_M2V_RT=1`, Full In-Process Runtime) | Approach 2 vs Legacy | Approach 2 vs Approach 1 |
|---|---:|---:|---:|---:|---:|
| `m2v_v2_selftest` / `m2v_rt_selftest` | N/A | PASS `210.3 ms` | **PASS `177.7 ms`** (`165.7 ms` warm) | -- | **`1.18x`** |
| `m2v_rt_scanout_test` (Pipe 0 + Pipe 1 BAR VRAM + sRGB view) | N/A | N/A | **PASS `140.2 ms`** (6/6 display slots imported, 0 legacy RADV opens) | -- | -- |
| `m2v_rt_iosurface_bench` (16 MB NoCopy + 1080p + 4K, `bad=0`) | PASS (`5.11` / `17.68 ms`) | N/A | **PASS (`1.74 ms` 1080p / `6.66 ms` 4K / `4.16 ms` NoCopy)** | **up to `4.13x`** | -- |
| **`Geekbench 7.1.2 GPU (Metal)` (11 real workloads + Apple MPS)** | PASS (`545453`, needs `spirv-val`) | N/A | **PASS `71,322`** (`547175`, **11/11 PASS**, 0 validation fails, 0 legacy RADV opens) | **11/11 native (`+14.95%` vs ABI v3)** | -- |
| `simd_test` (7 SIMD subgroup ops) | PASS `86.5 ms` | PASS `162.1 ms` | **PASS `112.1 ms`** (`106.5 ms` warm) | `0.77x` | **`1.45x`** |
| **`atomic_test` (11 kernels, 12.5M device adds)** | PASS `2757.4 ms` | PASS `2790.8 ms` | **PASS `209.0 ms`** (`196.3 ms` warm) | **`13.19x`** | **`13.35x`** |
| `argbuf_test` (Tier 2 BDA argument buffers) | PASS `123.2 ms` | PASS `177.8 ms` | **PASS `128.6 ms`** | `0.96x` | **`1.38x`** |
| `argbuf_tex_test` (Set 1 bindless texture in argbuf) | PASS `177.4 ms` | PASS `185.1 ms` | **PASS `136.7 ms`** (`133.4 ms` warm) | **`1.30x`** | **`1.35x`** |
| `managed_test` (12 checks + texture-over-Managed-buf) | PASS `794.5 ms` | PASS `920.9 ms` | **PASS `793.7 ms`** | **`1.00x`** | **`1.16x`** |
| `linked_function_test` (`MTLLinkedFunctions`) | PASS `87.5 ms` | PASS `162.2 ms` | **PASS `112.3 ms`** | `0.78x` | **`1.44x`** |
| `function_table_test` (`MTLVisibleFunctionTable`) | PASS `88.1 ms` | PASS `164.5 ms` | **PASS `117.2 ms`** | `0.75x` | **`1.40x`** |
| `srgb_pow_test` (3 sRGB render pipelines) | PASS `125.4 ms` | PASS `185.5 ms` | **PASS `127.1 ms`** (`124.3 ms` warm) | `0.99x` | **`1.46x`** |
| **`srgb_write_test` (4 render + 2 compute sRGB)** | PASS `129.4 ms` | FAIL (4/6, compute=`51`) | **PASS `127.1 ms` (6/6, compute=`124`)** | **`1.02x`** | **fixed!** |
| `lut1d_test` (render + 1D LUT texture) | PASS `116.0 ms` | PASS `171.7 ms` | **PASS `120.2 ms`** (`118.7 ms` warm) | `0.97x` | **`1.43x`** |
| **`ca_renderer_test` (QuartzCore `CARenderer`, 60 FCs, blurs, FB fetch)** | PASS `9742.8 ms` cold / `6439.7 ms` warm | PASS `1622.1 ms` | **PASS `778.5 ms`** | **`12.51x` cold** / **`8.27x` warm** | **`2.08x`** |
| `gpu_bench` (FP32 ALU / VRAM copy / atomics) | PASS `1103.8 ms` | PASS `1032.7 ms` | **PASS `1098.1 ms`** (`1068.3 ms` warm) | **`1.01x`** | `0.94x` |
| `ci_test` (CoreImage built-in filter) | PASS `146.8 ms` | PASS | **PASS `139.7 ms`** | **`1.05x`** | -- |
| **`ci_kernel_test` (CoreImage `CIColorKernel` stitched graph)** | PASS `163.4 ms` | PASS (fallback) | **PASS `160.0 ms`** (native binary AIR, `40 50 200 255`) | **`1.02x`** | **native!** |
| `render_area_test` (`renderTargetWidth/Height` same-tex clear+sample) | PASS `119.2 ms` | PASS `175.5 ms` | FAIL* (`122.2 ms`, see Note 1) | *see Note 1* | *see Note 1* |
| **Summary** | **16/16 PASS** | **14/15 PASS** | **18/19 PASS** (only `render_area_test` TBDR tile-clear diff) | -- | -- |

## Live WindowServer & Desktop Optimization Campaign (Rounds 1-8, `2faa2d8..84fc438`)

Live bare-metal measurements on macOS 26.6.2 (`WindowServer` PID 208 with `RN_M2V_RT=1` active via `/Users/Shared/rednavi-m2v-rt`), comparing the initial live desktop baseline against the Round 7-8 optimized pipeline (`84fc438`, ABI v8):

| Live Metric (`WindowServer` + Clients) | Initial Live Baseline (`2faa2d8`) | Optimized Round 7-8 (`7b0964f` / `84fc438`) | Improvement |
|---|---:|---:|---:|
| **WindowServer Idle Commit (avg / worst)** | `~1.8 ms` / `> 12 ms` | **`0.21-0.24 ms` / `1.26-1.52 ms`** (`0` slow commits, `0.4%` CPU) | **`~8x` faster** |
| **WindowServer 4K Aerial Wallpaper Steady (Dual-Head, 301-307 frames/5s)** | `5.19-6.09 ms` avg / `> 15 ms` worst | **`0.35 ms` avg / `3.00-4.63 ms` worst** (`0` slow commits, `sync=0`, `drains=0`) | **`~15x` lower commit** |
| **WindowServer 4K Aerial Wallpaper Steady (Single-Head, 150 frames/5s)** | `5.19-6.09 ms` avg / `> 15 ms` worst | **`0.38-0.40 ms` avg / `1.62-2.12 ms` worst** (`card wait = 0 ms`, `0` slow commits) | **`~14x` lower commit** |
| **WindowServer 4K Wallpaper + Window Drag (Dual-Head, 301-309 frames/5s)** | `> 6 ms` avg / frequent slow commits | **`0.34-0.37 ms` avg / `3.21-6.06 ms` worst** (`0` slow commits, `0` dup presents) | **`> 16x` lower commit** |
| **WindowServer Duplicate Presents (`same surface within 4 ms`)** | `~50%` of frames | **`0 / 1,217` frames (`0.00%`)** | **eliminated** |
| **WindowServer CPU under 4K Aerial Load (Single-Head, diag ON)** | `~40%` (`33.7%` in Round 6) | **`21.4%` avg (`20.2%` min)** (`m2v-blocks = 0.0%`, `rednavi.commit = 5.4%`) | **`-18.6%` absolute (`-46%` rel.)** |
| **WindowServer IOSurface Cache Hit Rate (`m2v-rt paths`)** | Thrashing (`256 MB` cap -> `0%` hit) | **`100.0%` (`ioHit=450 ioMiss=0 ioEvict=0 cache=34/493.0MB`)** | **0 BO re-imports/s** |
| **Wallpaper Client Steady Commit (avg / worst)** | `> 5 ms` | **`0.56-0.72 ms` / `0.56-0.72 ms`** | **`~8x` faster** |
| **Firefox Cold Launch (`RN_M2V_RT=1`, cached `u501`)** | Stuttered / slow | **`0.87s` clean launch** (`0` errors, cache `/Users/Shared/rednavi-m2v-cache/u501` `6.6 MB`) | **instant** |
| **Crashes & Real Log Errors** | Round 1 GTT OOM fixed in Round 2 | **`0` crashes, `0` real errors** across `/private/var/tmp/rednavi-metal-*.log` | **clean** |

### Summary of Architectural Changes (Rounds 1-8)

- **Round 1 (`9cf3aa8`):** Seed-gated `Form::Tiled` VRAM copies for read-only IOSurfaces (4K `'x420'` Aerial planes), async intermediate CBs, split-frame scanout coalescing, and per-phase commit telemetry (`g_passes`, `rn_ph`, `rn_vk_fence_ticks`).
- **Round 2 (`2b0cd9a`, ABI v8):** Added opt-in `Unplaced::HostInPlace` (`Form::InPlace` coherent linear GART) in `metal2vulkan-runtime` for writable `BGRA8` IOSurfaces; exported `cb_commit_async`, `metrics`, `texture_create_over_buffer_ex`, and `texture_in_place`; moved async completion to `rednavi.rt.tail`; imported BAR VRAM scanout slots as `Buffer` + `blit_copy_tex_to_buf` (with persistent Private `BGRA8` scratch for `BGR10A2`); added per-encoder state-delta caching, draw slot bitmasks, and precise `DontCare -> Load` gating.
- **Round 3 (`9729436`):** Removed eager `surfSeedCheck` drain stall; added `rtAsyncPipeOnly` for `Managed`-buffer luma dispatches; fixed `HostInPlace` usage inflation and tightened small-surface refill (`< 4096` px -> exact `2 x 150 = 300` tiled fills/5s); converted `RNDraw` to `__unsafe_unretained` + per-CB `keepAlive` and bump-allocated `inlineBuf`.
- **Round 4 (`11b10ae`):** Implemented async scanout commit (`cb_commit_async` with independent per-head `g_rt_scan_inflight[2]` gate + 100 ms timeout fallback, immediate `rn_rt_publish_scheduled`, and tail-ordered `stage_commit`/`frame_done`/`last_shown`); replaced 6 ObjC collections in `rn_rt_commit_body` pre-scan with zero-alloc epoch-deduped C scratch arrays.
- **Round 5 (`ee6eb7b`):** Moved `postSignals` and zero-copy IOSurface seed bumps to `rn_rt_async_tail`; added 512-entry `RNDraw` recycling pool (eliminated `bzero_sse_np`) and `m2v-rt paths (5s)` X-ray telemetry.
- **Round 6 (`67578af`):** Pipelined `RNBlit` `synchronizeResource:` (`bk == 6`) and plain `-commit` CBs in `WindowServer`, driving steady-state `sync` commits to `0`.
- **Round 7 (`7b0964f`):** Added 64-bit FNV-1a content hash skipping unchanged `srcRaw <= 64 KB` LUT uploads and gated `rn_rt_async_drain(0)` strictly on actual pending uploads (`queued_ > selfQ`), cutting `card wait` from `864 ms` -> `0-12 ms` and dual-head steady commit to `0.35 ms` avg / `3.00-4.63 ms` worst.
- **Round 8 (`efcd016` + `84fc438`):** Replaced the thrashing `256 MB` IOSurface cache with an O(1) `lastUse` 3-tier dead/idle/inuse cache (`192` cap, `512 MB` soft / `768 MB` hard for `WindowServer` + emergency sweep retry) plus cache-first `IOSurfaceGetBaseAddress` peek skipping `IOSurfaceCopyValue`/`Lock`/`Unlock` (`100%` hit rate, `m2v-blocks = 0.0%` CPU); silenced hot `supports*` `rn_log()` spam; converted `RedNaviMTLRenderCommandEncoder` ivars to `__unsafe_unretained` with `ended` draw guards; switched written-only scans to `draws:NO` + `rtPipeEvaluated` + stack-hashed `queuedTex`; replaced 2.7 KB per-pass stack zeroing with validity bitmasks; added inline reusable `RnM2vRtRendEnc` and `queue.untimed_command_buffer()` in `rn-m2v-runtime`.

## Geekbench 7.1.2 Metal Validation (`RN_M2V_RT=1`)

| Build | Published Result URL | Overall GPU Score | Validation | Notes |
|---|---|---:|---|---|
| Approach 2 Baseline (ABI v3 + `MTLHeap`) | `https://browser.geekbench.com/v7/gpu/546184` | `62,045` | 11/11 PASS (0 fails) | First full in-process run (`0` legacy RADV opens) |
| Round 3 (`9729436`, ABI v8 + `HostInPlace` + Async) | `https://browser.geekbench.com/v7/gpu/546995` | `70,943` | 11/11 PASS (0 fails) | `+14.3%` (`+8,898` pts) over baseline |
| **Round 8 Final (`84fc438`, ABI v8 + Inline Enc + Untimed CBs)** | **`https://browser.geekbench.com/v7/gpu/547175`** | **`71,322`** | **11/11 PASS (0 fails)** | **`+14.95%` (`+9,277` pts) over baseline; 0 errors, 0 crashes** |

- All 11 workloads pass validation without external `spirv-val` or `llvm-dis`: `Background Blur`, `Face Tracking`, `Super Resolution` (Apple MPS + `MTLHeap`), `Horizon Detection`, `Photo Filter`, `Video Filter`, `RAW`, `Feature Matching`, `Path Tracer`, `Particle Physics`, `Fluid Simulation`.

## Zero-Copy `IOSurface` & `NoCopy` Buffer Benchmark (`m2v_rt_iosurface_bench`)

Measured directly on RX 7600 (`bad=0` across all runs) comparing Legacy (`rn_vk.c`), Approach 2 with zero-copy disabled (`RN_M2V_NO_ZC=1`), Approach 2 Initial Zero-Copy (ABI v3, `Form::Copied`), and Approach 2 Round 8 (`84fc438`, ABI v8, cached `Unplaced::HostInPlace` linear GART):

| Workload (`bad=0`) | Legacy (`rn_vk.c`) | Approach 2 Copied (`RN_M2V_NO_ZC=1`) | Approach 2 Initial ZC (ABI v3) | Approach 2 Round 8 (`84fc438`, `HostInPlace`) | Round 8 vs Legacy | Round 8 vs Initial ZC |
|---|---:|---:|---:|---:|---:|---:|
| `NoCopy` buffer `16 MB` (10 iters) | `17.20 ms/iter` | `7.73 ms/iter` | `4.14 ms/iter` | **`4.16 ms/iter`** | **`4.13x`** | `1.00x` |
| `IOSurface` `1920x1080` BGRA (10 frames) | `5.11 ms/frame` | `7.12 ms/frame` | `4.68 ms/frame` (`6.62 ms` live) | **`1.74 ms/frame`** (`1.71-1.83 ms`) | **`2.94x`** | **`2.69x` (`3.80x` live)** |
| `IOSurface` `3840x2160` 4K BGRA (5 frames) | `17.68 ms/frame` | `27.29 ms/frame` | `16.21 ms/frame` (`17.56 ms` live) | **`6.66 ms/frame`** (`6.66-6.74 ms`) | **`2.65x`** | **`2.43x` (`2.64x` live)** |

## Dual-Head Direct Display Scanout Bridge (`RedNaviAccel2`, `RN_M2V_RT=1`)

Verified on bare-metal RX 7600 via `tools/m2v_rt_scanout_test.m` (`RN_M2V_RT=1 RN_M2V_SCANOUT_DRYRUN=1`, `PASS`) and live dual-head `WindowServer` desktop sessions:

- Resolves `rn_bridge_scanout`, `rn_bridge_scanout_info`, and `rn_bridge_present` directly from the bundled RADV ICD (`libvulkan_radeon.dylib`) via `rn_m2v_rt_icd_symbol()`, opening **zero legacy `rn_vk_shared()` instances**.
- Imports display BAR VRAM scanout slots once as zero-copy `rt::Buffer`s (`VK_EXT_external_memory_host`):
  - **Pipe 0 (DisplayPort `1920x1080`, pitch `7680`):** 3/3 display slots imported, persistent Private VRAM card copy + `BGRA8Unorm_sRGB` view verified bit-exact (`BGRA=204,153,51,255`).
  - **Pipe 1 (HDMI `2560x1080`, pitch `10240`):** 3/3 display slots imported, persistent Private VRAM card copy + `BGRA8Unorm_sRGB` view verified bit-exact (`BGRA=204,153,51,255`).
- In live `WindowServer` commits, leases a free `RedNaviAccel2` display slot (`rn_rt_stage_lease`), appends `blit_copy_tex_to_buf` from the Private VRAM card copy directly into the leased BAR VRAM slot (avoiding OverCopy shadow images), submits via `cb_commit_async` gated by `g_rt_scan_inflight[head]`, publishes scheduled immediately, and executes `rn_rt_stage_commit` + `RN_PRESENT_FRAME_DONE` in `rn_rt_async_tail`.
- Pre-login colorful wallpaper `/var/db/Wallpapers/0CE37F9C-7EB6-45AD-9AC5-2CA1C05E228A/Wallpaper.png` (`8,073,472` bytes) verified active.

## QuartzCore Pixel Accuracy (`ca_renderer_test`)

- Output: `256 x 256` (`65,536` pixels), 64 distinct colors, sample pixel `(30, 200) = (32, 35, 88, 255)` identical across all three backends.
- **Approach 1 vs Legacy:** **65,495 / 65,536 (99.94%) bit-exact**, **65,519 / 65,536 (99.97%) within 1 LSB**.
- **Approach 2 vs Legacy:** **65,495 / 65,536 (99.94%) bit-exact**, **65,519 / 65,536 (99.97%) within 1 LSB**, **65,531 / 65,536 (99.99%) within 2 LSB**, max channel diff `4`.

## GPU Throughput & Startup (`gpu_bench` / `m2v_rt_selftest`)

| Metric | Approach 1 (`RN_AIR_V2=1`) | Approach 2 (`RN_M2V_RT=1`) |
|---|---:|---:|
| Peak FP32 ALU | `8.16 TFLOP/s` | **`8.40 TFLOP/s`** |
| Private -> Private VRAM Copy | `224.5 GB/s` | `223.8 GB/s` |
| Managed -> Managed VRAM Copy | -- | **`231.1 GB/s`** |
| Vulkan Device Open (`AMD Radeon RX 7600`) | `~55 ms` | **`~42 ms`** |
| Translator/Runtime Dependencies (`DYLD_PRINT_LIBRARIES` on `ci_kernel_test`) | Zero `librn_air2spirv` / `libSPIRV-Tools` | Zero `librn_air2spirv` / `libSPIRV-Tools` (only `libvulkan_radeon.dylib`'s own RADV LLVM link) |

## Key Technical Notes

1. **Note 1 -- `render_area_test` (`renderTargetWidth/Height` Same-Texture Clear + Sample):**
   - Isolated A/B/C/D probing confirmed Approach 2 passes single-level `32x32` same-texture clear + sample (`(24, 24) = 195, 195, 128, 255`), but fails subsequent `16x16` / `8x8` / `4x4` passes because `metal2vulkan-runtime` intentionally emulates Apple Silicon's 32x32 TBDR tile clear rounding (`wider clear` in `render_encoder.rs`), so a `16x16` `MTLLoadActionClear` clears `(0..32, 0..32)` and overwrites `(24, 24)` -- and clears in DRAM before `t.sample()` reads inside the cleared rect. Real QuartzCore (`ca_renderer_test`) is unaffected and passes 99.94% bit-exact at `778.5 ms`.
2. **Note 2 -- WindowServer CPU Floor Under 4K Aerial Wallpaper (macOS 26 Liquid Glass):**
   - Profiling `WindowServer` with `sample 208 3` and `ps -M` after Round 8 (`84fc438`) shows that our driver threads now use `m2v-blocks = 0.0%`, `m2v-submit = 0.8%`, `m2v-complete = 1.2%`, and `rednavi.commit = 5.4%` CPU (single-head total `21.4%` avg / `20.2%` min with `/Users/Shared/rednavi-log` diagnostics enabled; idle `0.4%`). On dual-head 4K Aerial (301-309 frames/5s, ~22,000-24,500 Liquid Glass variable-blur render passes/5s), Apple's closed-source `QuartzCore` + `SkyLight` layer-tree traversal (`CA::Render::Updater::prepare_layer0` + `CA::OGL::render_layers`) accounts for `31.6%` CPU on its own; further CPU reduction on dual-head requires either a static wallpaper or macOS Reduce Transparency.
3. **Note 3 -- 4K `'x420'` Aerial Alignment & Future VCN VRAM Sharing:**
   - RADV GFX11 linear image descriptors require 256-byte base alignment, while VideoToolbox 4K `'x420'` IOSurface planes have `poff % 256 == 32` (`32` and `16,588,832`), so `Form::InPlace` is hardware-impossible for `'x420'`. Seed-gated `Form::Tiled` (exact `2 x 150 = 300` fills/5s = `3,559.6 MB/5s`) with 100% `RNRTBufBox` cache hit rate is optimal in userspace; eliminating that last PCIe transfer requires sharing decoded frames directly in VRAM between `RedNaviVideo` and `RedNaviMTL` in a future milestone.
