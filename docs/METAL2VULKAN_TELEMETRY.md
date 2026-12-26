# Metal-to-Vulkan Architecture Comparison on AMD RX 7600 (Navi 33)

This document records reproducible bare-metal hardware benchmarks on macOS comparing three Metal-to-Vulkan architectures in RedNavi on an AMD Radeon RX 7600 (Navi 33, `1002:7480`, 8 GB VRAM, PCIe 3.0 x8) with Ryzen 5 4500 running macOS 26.6.2 (Darwin 25.6.0 `x86_64`), dual monitors (DisplayPort `1920x1080@144Hz` on Pipe 0 + HDMI `2560x1080@60Hz` on Pipe 1).

## Architectures Compared

1. **Legacy Baseline (`rx7600-daily`):**
   - Uses RedNavi's existing Metal plug-in (`RedNaviMTLDriver.bundle`), the older vendored `metal2vulkan` translator (`librn_air2spirv.dylib`, which depends on `libLLVM.dylib` and `libSPIRV-Tools.dylib`), custom LLVM-IR text stitching (`rn_air_stitch` / `rn_air_link`), and RedNavi's custom Vulkan engine (`rn_vk.c`).
2. **Approach 1 -- Translator-Only Upgrade (`exp/metal2vulkan-0.2-set1`, opt-in `RN_AIR_V2=1`):**
   - Replaces only the AIR-to-SPIR-V translator seam with upstream `steelbrain/metal2vulkan` `0.2.0` (`219300f`) via `librn_air2spirv_v2.dylib` (13 MB, links only `/usr/lib/libSystem.B.dylib`; **zero `libLLVM` / `libSPIRV-Tools` in the translator**).
   - Keeps RedNavi's own Vulkan layer, adding a Vulkan 1.3 dynamic rendering (`vkCmdBeginRendering`) and Set 1 identity bindless descriptor heap path (`rn_vk_v2.c`) for compute, render, `MTLLinkedFunctions`, and `MTLVisibleFunctionTable`.
3. **Approach 2 -- Full In-Process Runtime (`exp/metal2vulkan-runtime-inproc`, opt-in `RN_M2V_RT=1`):**
   - Runs upstream `steelbrain/metal2vulkan-runtime` (`219300f`) **directly in-process on Mesa RADV under macOS** via a thin `dlopen` C ABI seam (`librn_m2v_runtime.dylib`, 17 MB, ABI v3; links only `libSystem.B.dylib` + `libiconv.2.dylib`), inspired by `reims-vgpu` (`2e3d9e5`).
   - Uses a single Vulkan 1.3 device (**0 legacy `rn_vk_shared()` opens**), batched multi-pass command buffers with timeline semaphores and automatic hazard tracking, automatic per-slot sRGB storage lowering, native `MTLHeap` (`HeapRange` / `Device::new_heap_buffer`) with automatic heap hazard tracking and placement aliasing, and an optional on-disk pipeline cache (`RN_M2V_RT_CACHE`).
   - Delegates `.metallib` loading, function specialization, `MTLStitchedLibraryDescriptor` (CoreImage), and `newLibraryWithDAG:` (Apple MPS) directly to Apple's native `MTLIOAccelDevice`/`_MTLDevice` (`MTLCompilerService` binary AIR), eliminating custom LLVM-IR stitching.
   - Imports `IOSurface`, `newBufferWithBytesNoCopy:`, and `RedNaviAccel2` display BAR VRAM scanout slots **zero-copy** via `VK_EXT_external_memory_host` (`Device::import_host_memory`), falling back gracefully to staging copies when an allocation cannot be imported.

## Head-to-Head RX 7600 Hardware Benchmark Suite

| Test | Legacy (`rn-air2spirv` + `rn_vk.c`) | Approach 1 (`RN_AIR_V2=1`, Translator Only) | Approach 2 (`RN_M2V_RT=1`, Full In-Process Runtime, Cold) | Approach 2 vs Legacy | Approach 2 vs Approach 1 |
|---|---:|---:|---:|---:|---:|
| `m2v_v2_selftest` / `m2v_rt_selftest` | N/A | PASS `210.3 ms` | **PASS `177.7 ms`** (`165.7 ms` warm) | -- | **`1.18x`** |
| `m2v_rt_scanout_test` (Pipe 0 + Pipe 1 BAR VRAM + sRGB view) | N/A | N/A | **PASS `140.2 ms`** (6/6 display slots imported, 0 legacy RADV opens) | -- | -- |
| `m2v_rt_iosurface_bench` (16 MB NoCopy + 1080p + 4K) | PASS | N/A | **PASS `374.8 ms`** (see zero-copy table below) | **up to `4.15x`** | -- |
| **`Geekbench 7.1.2 GPU (Metal)` (11 real workloads + Apple MPS)** | PASS (`545453`, needs `spirv-val`) | N/A | **PASS `62,045`** (`546184`, **11/11 PASS**, 0 validation fails, 0 legacy RADV opens) | **11/11 native** | -- |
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

## Geekbench 7.1.2 Metal Validation (`RN_M2V_RT=1`, ABI v3 + `MTLHeap`)

- Command: `RN_M2V_RT=1 geekbench7 --gpu Metal`
- Published result: `https://browser.geekbench.com/v7/gpu/546184`
- **Overall GPU Score: `62,045`** (measured even with `RN_LOG_FILE=1` enabled; zero external `spirv-val` or `llvm-dis` tools required).
- **11 / 11 workloads passed validation (0 validation errors):**
  - Apple MPS ML workloads (exercising `MTLHeap` `storage=2` Private VRAM sub-allocation + `MPSAutoCache` + `newLibraryWithDAG:`): `Background Blur`, `Face Tracking`, `Super Resolution` -- all 3 PASS after wiring `RedNaviMTLHeap` onto `metal2vulkan-runtime`'s `HeapRange` / `Device::new_heap_buffer`.
  - Compute / imaging / raytracing / physics workloads: `Horizon Detection`, `Photo Filter`, `Video Filter`, `RAW`, `Feature Matching` (workload 503 -- **0 validation errors**, benefitting from `metal2vulkan-runtime`'s ordered GPU zero-fill on new buffers), `Path Tracer`, `Particle Physics`, `Fluid Simulation`.
- Confirmed `grep -c "RADV opened" /tmp/rednavi-metal-501.log == 0`: **zero legacy `rn_vk_shared()` Vulkan instances opened** during the entire benchmark run.

## Dual-Head Direct Display Scanout Bridge (`RedNaviAccel2`, `RN_M2V_RT=1`)

Verified on bare-metal RX 7600 via `tools/m2v_rt_scanout_test.m` (`RN_M2V_RT=1 RN_M2V_SCANOUT_DRYRUN=1`, `PASS 140.2 ms`):

- Resolves `rn_bridge_scanout`, `rn_bridge_scanout_info`, and `rn_bridge_present` directly from the bundled RADV ICD (`libvulkan_radeon.dylib`) via `rn_m2v_rt_icd_symbol()`, opening **zero legacy `rn_vk_shared()` instances**.
- Imports display BAR VRAM scanout slots zero-copy into `metal2vulkan-runtime` via `VK_EXT_external_memory_host`:
  - **Pipe 0 (DisplayPort `1920x1080`, pitch `7680`):** 3/3 display surfaces imported, persistent Private VRAM card copy + `BGRA8Unorm_sRGB` view persistence verified bit-exact (`BGRA=204,153,51,255`).
  - **Pipe 1 (HDMI `2560x1080`, pitch `10240`):** 3/3 display surfaces imported, persistent Private VRAM card copy + `BGRA8Unorm_sRGB` view persistence verified bit-exact (`BGRA=204,153,51,255`).
- In live CoreDisplay/WindowServer commits (without `RN_M2V_SCANOUT_DRYRUN`), leases a free `RedNaviAccel2` display slot (`rn_rt_stage_lease`), appends the `blit_copy_tex` from the Private VRAM card copy into the leased slot inside the **same command buffer submission** (zero extra submit or fence wait), then commits the slot (`rn_rt_stage_commit`) and notifies `RN_PRESENT_FRAME_DONE`.

## Zero-Copy `IOSurface` & `NoCopy` Buffer Benchmark (`m2v_rt_iosurface_bench`)

Measured directly on RX 7600 comparing Legacy (`rn_vk.c`), Approach 2 with zero-copy disabled (`RN_M2V_RT=1 RN_M2V_NO_ZC=1`, staging copies via `replace_region`/`get_bytes`), and Approach 2 with zero-copy enabled (`RN_M2V_RT=1`, `VK_EXT_external_memory_host` via `Device::import_host_memory`):

| Workload | Legacy (`rn_vk.c`) | Approach 2 Copied (`RN_M2V_NO_ZC=1`) | Approach 2 Zero-Copy (`RN_M2V_RT=1`) | Zero-Copy vs Legacy | Zero-Copy vs Copied |
|---|---:|---:|---:|---:|---:|
| `NoCopy` buffer `16 MB` (10 iters, `bad=0`) | `17.20 ms/iter` | `7.73 ms/iter` | **`4.14 ms/iter`** | **`4.15x`** | **`1.87x`** |
| `IOSurface` `1920x1080` BGRA (10 frames, `bad=0`) | `5.11 ms/frame` | `7.12 ms/frame` | **`4.68 ms/frame`** | **`1.09x`** | **`1.52x`** |
| `IOSurface` `3840x2160` 4K BGRA (5 frames, `bad=0`) | `17.68 ms/frame` | `27.29 ms/frame` | **`16.21 ms/frame`** | **`1.09x`** | **`1.68x`** |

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
2. **Native Apple `_MTLDevice` Library & Stitching Delegation:**
   - Because `RedNaviMTLDevice` subclasses `MTLIOAccelDevice`/`_MTLDevice`, delegating `newLibraryWithURL:`, `newLibraryWithData:`, `newLibraryWithStitchedDescriptor:`, and `newLibraryWithDAG:` directly to `super` under `RN_M2V_RT=1` lets Apple's `MTLCompilerService` parse metallibs, specialize function constants, and stitch CoreImage/MPS graphs natively into binary AIR (`0x0B17C0DE`). This fixed `ci_kernel_test` (`160.0 ms` PASS), enabled all 3 Apple MPS workloads in Geekbench 7 Metal (`62,045`), and dropped `ca_renderer_test` from `908 ms` to **`778.5 ms`** cold (**12.51x faster than Legacy cold**).
3. **Next Validation Milestone:**
   - Live opt-in `WindowServer` desktop bring-up (`RN_M2V_RT=1` + `RN_M2V_RT_CACHE`) exercising dual-head direct scanout, Liquid Glass compositing, and Firefox WebRender.
