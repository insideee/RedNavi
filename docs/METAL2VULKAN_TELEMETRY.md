# Metal-to-Vulkan Architecture Comparison on AMD RX 7600 (Navi 33)

This document records reproducible bare-metal hardware benchmarks on macOS comparing three Metal-to-Vulkan architectures in RedNavi on an AMD Radeon RX 7600 (Navi 33, `1002:7480`, 8 GB VRAM, PCIe 3.0 x8) with Ryzen 5 4500 running macOS 26.6.2 (Darwin 25.6.0 `x86_64`).

## Architectures Compared

1. **Legacy Baseline (`rx7600-daily`):**
   - Uses RedNavi's existing Metal plug-in (`RedNaviMTLDriver.bundle`), the older vendored `metal2vulkan` translator (`librn_air2spirv.dylib`, which depends on `libLLVM.dylib` and `libSPIRV-Tools.dylib`), custom LLVM-IR text stitching (`rn_air_stitch` / `rn_air_link`), and RedNavi's custom Vulkan engine (`rn_vk.c`).
2. **Approach 1 â€” Translator-Only Upgrade (`exp/metal2vulkan-0.2-set1`, opt-in `RN_AIR_V2=1`):**
   - Replaces only the AIR-to-SPIR-V translator seam with upstream `steelbrain/metal2vulkan` `0.2.0` (`219300f`) via `librn_air2spirv_v2.dylib` (13 MB, links only `/usr/lib/libSystem.B.dylib`; **zero `libLLVM` / `libSPIRV-Tools` in the translator**).
   - Keeps RedNavi's own Vulkan layer, adding a Vulkan 1.3 dynamic rendering (`vkCmdBeginRendering`) and Set 1 identity bindless descriptor heap path (`rn_vk_v2.c`) for compute, render, `MTLLinkedFunctions`, and `MTLVisibleFunctionTable`.
3. **Approach 2 â€” Full In-Process Runtime (`exp/metal2vulkan-runtime-inproc`, opt-in `RN_M2V_RT=1`):**
   - Runs upstream `steelbrain/metal2vulkan-runtime` (`219300f`) **directly in-process on Mesa RADV under macOS** via a thin `dlopen` C ABI seam (`librn_m2v_runtime.dylib`, 17 MB, ABI v2; links only `libSystem.B.dylib` + `libiconv.2.dylib`), inspired by `reims-vgpu` (`2e3d9e5`).
   - Uses a single Vulkan 1.3 device (does not open legacy `rn_vk_shared()`), batched multi-pass command buffers with timeline semaphores and automatic hazard tracking, automatic per-slot sRGB storage lowering, and an optional on-disk pipeline cache (`RN_M2V_RT_CACHE`).
   - Delegates `.metallib` loading, function specialization, `MTLStitchedLibraryDescriptor` (CoreImage), and `newLibraryWithDAG:` (MPS) directly to Apple's native `MTLIOAccelDevice`/`_MTLDevice` (`MTLCompilerService` binary AIR), eliminating custom LLVM-IR stitching.
   - Imports `IOSurface` and `newBufferWithBytesNoCopy:` host pages **zero-copy** via `VK_EXT_external_memory_host` (`Device::import_host_memory`), falling back gracefully to staging copies if an allocation cannot be imported.

## Head-to-Head RX 7600 Hardware Benchmark Suite

| Test | Legacy (`rn-air2spirv` + `rn_vk.c`) | Approach 1 (`RN_AIR_V2=1`, Translator Only) | Approach 2 (`RN_M2V_RT=1`, Full In-Process Runtime, Cold) | Approach 2 vs Legacy | Approach 2 vs Approach 1 |
|---|---:|---:|---:|---:|---:|
| `m2v_v2_selftest` / `m2v_rt_selftest` | N/A | PASS `210.3 ms` | **PASS `177.7 ms`** (`165.7 ms` warm) | â€” | **`1.18x`** |
| `m2v_rt_iosurface_bench` (16 MB NoCopy + 1080p + 4K) | PASS | N/A | **PASS `374.8 ms`** (see zero-copy table below) | **up to `4.15x`** | â€” |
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
| `ci_test` (CoreImage built-in filter) | PASS `146.8 ms` | PASS | **PASS `139.7 ms`** | **`1.05x`** | â€” |
| **`ci_kernel_test` (CoreImage `CIColorKernel` stitched graph)** | PASS `163.4 ms` | PASS (fallback) | **PASS `160.0 ms`** (native binary AIR, `40 50 200 255`) | **`1.02x`** | **native!** |
| `render_area_test` (`renderTargetWidth/Height` same-tex clear+sample) | PASS `119.2 ms` | PASS `175.5 ms` | FAIL* (`122.2 ms`, see Note 1) | *see Note 1* | *see Note 1* |
| **Summary** | **15/15 PASS** | **14/15 PASS** | **16/17 PASS** (only `render_area_test` TBDR tile-clear diff) | â€” | â€” |

## Zero-Copy `IOSurface` & `NoCopy` Buffer Benchmark (`m2v_rt_iosurface_bench`)

Measured directly on RX 7600 comparing Legacy (`rn_vk.c`), Approach 2 with zero-copy disabled (`RN_M2V_RT=1 RN_M2V_NO_ZC=1`, staging copies via `replace_region`/`get_bytes`), and Approach 2 with zero-copy enabled (`RN_M2V_RT=1`, `VK_EXT_external_memory_host` via `Device::import_host_memory`):

| Workload | Legacy (`rn_vk.c`) | Approach 2 Copied (`RN_M2V_NO_ZC=1`) | Approach 2 Zero-Copy (`RN_M2V_RT=1`) | Zero-Copy vs Legacy | Zero-Copy vs Copied |
|---|---:|---:|---:|---:|---:|
| `NoCopy` buffer `16 MB` (10 iters, `bad=0`) | `17.20 ms/iter` | `7.73 ms/iter` | **`4.14 ms/iter`** | **`4.15x`** | **`1.87x`** |
| `IOSurface` `1920Ã—1080` BGRA (10 frames, `bad=0`) | `5.11 ms/frame` | `7.12 ms/frame` | **`4.68 ms/frame`** | **`1.09x`** | **`1.52x`** |
| `IOSurface` `3840Ã—2160` 4K BGRA (5 frames, `bad=0`) | `17.68 ms/frame` | `27.29 ms/frame` | **`16.21 ms/frame`** | **`1.09x`** | **`1.68x`** |

## QuartzCore Pixel Accuracy (`ca_renderer_test`)

- Output: `256 Ã— 256` (`65,536` pixels), 64 distinct colors, sample pixel `(30, 200) = (32, 35, 88, 255)` identical across all three backends.
- **Approach 1 vs Legacy:** **65,495 / 65,536 (99.94%) bit-exact**, **65,519 / 65,536 (99.97%) within 1 LSB**.
- **Approach 2 vs Legacy:** **65,495 / 65,536 (99.94%) bit-exact**, **65,519 / 65,536 (99.97%) within 1 LSB**, **65,531 / 65,536 (99.99%) within 2 LSB**, max channel diff `4`.

## GPU Throughput & Startup (`gpu_bench` / `m2v_rt_selftest`)

| Metric | Approach 1 (`RN_AIR_V2=1`) | Approach 2 (`RN_M2V_RT=1`) |
|---|---:|---:|
| Peak FP32 ALU | `8.16 TFLOP/s` | **`8.40 TFLOP/s`** |
| Private â†’ Private VRAM Copy | `224.5 GB/s` | `223.8 GB/s` |
| Managed â†’ Managed VRAM Copy | â€” | **`231.1 GB/s`** |
| Vulkan Device Open (`AMD Radeon RX 7600`) | `~55 ms` | **`~42 ms`** |
| Translator/Runtime Dependencies (`DYLD_PRINT_LIBRARIES` on `ci_kernel_test`) | Zero `librn_air2spirv` / `libSPIRV-Tools` | Zero `librn_air2spirv` / `libSPIRV-Tools` (only `libvulkan_radeon.dylib`'s own RADV LLVM link) |

## Key Technical Notes

1. **Note 1 â€” `render_area_test` (`renderTargetWidth/Height` Same-Texture Clear + Sample):**
   - Isolated A/B/C/D probing confirmed Approach 2 passes single-level `32Ã—32` same-texture clear + sample (`(24, 24) = 195, 195, 128, 255`), but fails subsequent `16Ã—16` / `8Ã—8` / `4Ã—4` passes because `metal2vulkan-runtime` intentionally emulates Apple Silicon's 32Ã—32 TBDR tile clear rounding (`wider clear` in `render_encoder.rs`), so a `16Ã—16` `MTLLoadActionClear` clears `(0..32, 0..32)` and overwrites `(24, 24)` â€” and clears in DRAM before `t.sample()` reads inside the cleared rect. Real QuartzCore (`ca_renderer_test`) is unaffected and passes 99.94% bit-exact at `778.5 ms`.
2. **Native Apple `_MTLDevice` Library & Stitching Delegation:**
   - Because `RedNaviMTLDevice` subclasses `MTLIOAccelDevice`/`_MTLDevice`, delegating `newLibraryWithURL:`, `newLibraryWithData:`, `newLibraryWithStitchedDescriptor:`, and `newLibraryWithDAG:` directly to `super` under `RN_M2V_RT=1` lets Apple's `MTLCompilerService` parse metallibs, specialize function constants, and stitch CoreImage/MPS graphs natively into binary AIR (`0x0B17C0DE`). This fixed `ci_kernel_test` (`160.0 ms` PASS) and dropped `ca_renderer_test` from `908 ms` to **`778.5 ms`** cold (**12.51Ã— faster than Legacy cold**).
3. **Remaining Steps for WindowServer / Daily Desktop Adoption of Approach 2:**
   - Wire the direct display scanout lease bridge (`RedNaviAccel2` `scanSlot`/`scanHead` copy-out) for CoreDisplay scanout IOSurfaces under `RN_M2V_RT=1`.
   - Test persistent desktop workloads (WindowServer Liquid Glass, Firefox WebRender, Geekbench 7 Metal) with `RN_M2V_RT_CACHE` enabled.

