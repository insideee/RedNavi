# RedNavi Runtime (`rt.bundle`) + VCN 4.0.4 Zero-Copy Telemetry (RX 7600 / Navi 33)

Date: 2026-12-26
Branch: `feat/runtime-vcn-zerocopy` (base `7894e86`)
Hardware: AMD Radeon RX 7600 (RADV NAVI33, `1002:7480`), dual-head DisplayPort 144 Hz + HDMI 60 Hz, macOS 26.6.2 (25G83)
Runtime companion: `rn-air2spirv-rt` (`9bf1673`, `Sampled16` untimed CBs by default) over `metal2vulkan-1c0a4de8` (`727e46629`, `Device::import_dma_buf_device`)

## 1. Modular PR Commit Stack (`7894e86..HEAD`)

| Commit | PR Scope | Summary |
| --- | --- | --- |
| `2b18708` | PR-1 | `fix(mesa-bridge)`: serialize `dev->bos` mutations and `bo_query_info` against concurrent free |
| `727bdaa` | PR-2 | `perf(kext)`: dynamic 4-band SMU13 clocks, adaptive 992 us `RN_WAIT_STEP`, `readVa()` lock guard |
| `9f37f11` | PR-3 | `feat(video)`: unlock VCN 4.0.4 hardware decode for `vp09`, `av01`, and `hev1` (5/5 codecs) |
| `7c189c3` | PR-4a | `feat(uapi,mesa-bridge)`: UAPI v12 VRAM BO sharing + Seatbelt-safe pipe token FD |
| `3791881` | PR-4b | `feat(kext)`: UAPI v12 VRAM BO export/import and share registry (`uapi-version` pinned at 11 in IORegistry) |
| `8b8e306` | PR-4c | `feat(video)`: VCN->VRAM zero-copy 32-slot / 896 MiB twin producer (Phase 1+2) |
| `209133a` | PR-5a | `fix(rt)`: track IOSurface use-count across commits; fix failed-commit `s->last` |
| `756d21b` | PR-4d | `feat(rt)`: VCN->VRAM zero-copy consumer in `surface.m` (32-slot / 896 MiB LRU, no ABI bump) |
| `25f8ea2` | PR-5a | `fix(rt)`: per-UID `rednavi-rt-starts-<uid>` counter and quiet default logging |
| `9712f23` | PR-5c | `fix(rt)`: 8 MB pipeline stack trampoline, OpenGL caps, deferred MSAA resolve, scissor clamp |
| `7afbd58` | PR-5d | `perf(rt)`: 3-tier Seatbelt-probed shader cache, non-WS RDNA 3 DCC, FP16/SIMD/Quad caps |
| `b4a51ef` | PR-4d/5a | `fix(rt)`: harden ZC flush, lag guard, failed-commit reset, idle sweep, atomic fail streak, use-count ordering |
| `a014a19` | PR-5b | `fix(rt)`: dual-head scanout isolation, `BGR10A2Unorm` conversion kernel, per-head `rn_newest`, commit race |
| `c43f5c3` | Tests | `test(tools)`: add `gl_browser_p0_verify`, `vcn_5codec_verify`, and `vcn_vram_share_test` |

## 2. Installed Bundle Verification (`mtl-both`)

- Strict `otool -L` audit: `OTOOL_ZERO_BAD_DEPS_OK` across all 20 non-symlink binaries and dylibs.
  - Relocated `rt.bundle/Contents/Resources/vk/libvulkan_radeon.dylib` zstd reference to `@loader_path/libzstd.1.dylib`.
  - Rewrote `Contents/Resources/vk/librn_air2spirv_v2.dylib` install name ID to `@rpath/librn_air2spirv_v2.dylib`.
- `codesign --verify --deep --strict /Library/GPUBundles/RedNaviMTLDriver.bundle`: `rc=0` (`Signature=adhoc` on all 20 items).
- `CDHash`: `librn_m2rt.dylib` = `b4b198df1cf011609fbed88f6a8e5958c61ded20`, `libvulkan_radeon.dylib` = `a601a706e31ff733ce49ffc2a4ac11899bee87a0`.
- Live switches enabled: `/Library/GPUBundles/rednavi-rt-on`, `/Library/GPUBundles/rednavi-rt-apps`.
- Quiet production logging: `/Users/Shared/rednavi-log` removed (`rednavi-metal-0.log` delta = `0` bytes over 6 s).

## 3. Automated Test Suite Results

| Test | Result | Notes |
| --- | --- | --- |
| `_windowserver` (UID 88) `srgb_uid88_test` | `6/6 PASS` (`rc=0`) | `AMD Radeon RX 7600 (RADV NAVI33)` |
| `rt_surface_test` | `PASS: 0 failures` (`rc=0`) | All 11 sub-checks including in-flight and failed CBs |
| `rt_scanout_test` | `PASS: 0 failures` (`rc=0`) | `second surface starts from the newest frame` |
| `rt_features_test` | `17/17 ok`, `0` wrong (`rc=0`) | CoreImage, MPS, MSAA, indirect, VFT/RFT, stitched/linked, residency, IO queue, argbuf all ok (11 intentionally unimplemented reported `no`) |
| `gl_browser_p0_verify` | `PASSED=29 FAILED=0 INFO=3` (`rc=0`) | Seatbelt `MTLEvent`, BC7 guard-page, GL negative-Z, provoking vertex, primitive restart, polygon offset, depth clamp, `GL_LINE`, deferred 4x MSAA resolve, default GL viewport |
| `vcn_5codec_verify --require-all` | `5/5 PASS` (`rc=0`) | `avc1`, `hvc1`, `hev1`, `vp09`, `av01` all `UsingHW=YES` |
| `vcn_vram_share_test lifecycle 1000` | `LIFECYCLE_OK` (`rc=0`) | `cycles=10000`, `vram_free=3967340544` |
| `vcn_vram_share_test kext A + B` | `B_OK fails=0` (`rc=0`) | `version=12`, `size=24883200`, `gpu_va=0xac563000` |
| `make test` (host unit suite) | `PASS` (`rc=0`) | Includes `smu13_policy_test` and `vram_pool_test` |
| `rt_compute_test` | Skipped | Missing `Metal Toolchain` (`xcrun -sdk macosx metal`) |

## 4. Live Desktop, Firefox & VCN Telemetry

- **WindowServer (with `/Users/Shared/rednavi-log` present, `pid 208`)**:
  - `surfaces`: `561` CBs / 5.0 s, **`0.01 ms` of the card each**, `423` copies to display, `139` kept on card, **`0` waits of `0 ms`**, `362` frames / 5.0 s (longest gap 90.2 ms at boot settle, dropping to 14.2 ms at steady state).
  - `vcn-zc`: `0 hits, 500 miss, 0 layout, 0 lag, 0 imports` during non-video desktop snapshot (`WallpaperAerialsExtension` idle at `0.0%` CPU).
- **Quiet Idle/Desktop (`/Users/Shared/rednavi-log` removed)**:
  - `WindowServer` (`pid 208`): **`0.0%` CPU**, `WallpaperAerialsExtension` (`pid 531`): **`0.0%` CPU**.
  - SMU13: `band=desktop`, `gfxclk=1275 MHz`, `board_power_w=38 W`, `temp_edge_c=47 C`, `temp_hotspot_c=49 C`, `fan_rpm=1367 RPM`.
- **Firefox Cold Launch (`launchctl asuser 501 open -a Firefox`)**:
  - Wall time: **`0.35 s`** (`firefox` `pid 1076`, `Firefox GPU Helper` `pid 1080`).
  - `lsof` confirmed `rt.bundle/Contents/MacOS/RedNaviMTLDriver`, `librn_m2rt.dylib`, `libvulkan_radeon.dylib`, `libvulkan.1.dylib`, and `libzstd.1.dylib` loaded in `firefox`, `Firefox GPU Helper`, and `plugin-container`.
  - Crashes / SIGBUS: **`0`**.

## 5. Geekbench 7 Metal Progression (RX 7600 / Navi 33)

| Configuration | GPU Score | Wall Time | Hotspot / Edge / Fan Max | URL |
| --- | ---: | ---: | --- | --- |
| Legacy `exp/vcn-vram-zerocopy` (`v12_default`) | `74,063` | `157.1 s` | `83 C` / - / `2,763 RPM` | `https://browser.geekbench.com/v7/gpu/548167` |
| `rt.bundle` (`RN_RT_USE=1`, prior `rn-m2rt`) | `78,416` | `157.1 s` | `82 C` / `66 C` / `2,385 RPM` | `https://browser.geekbench.com/v7/gpu/548329` |
| **`rt.bundle` + `Sampled16` untimed (default `rednavi-rt-apps`, quiet desktop)** | **`82,996`** | **`150.9 s`** | **`79 C` / `60 C` / `2,074 RPM`** | `https://browser.geekbench.com/v7/gpu/548370` |
| `rt.bundle` + `Sampled16` + `#79`/`#86` (3rd public run, default `rednavi-rt-apps`) | `81,712` | `151.4 s` | `78 C` / `62 C` / `2,215 RPM` | `https://browser.geekbench.com/v7/gpu/548446` |

- All 11/11 workloads passed (`rc=0`) with **0 new crash reports** in `/Library/Logs/DiagnosticReports/`.
- Clean desktop `rt.bundle` run (`82,996`) improves **`+8,933` pts (`+12.1%`)** over `v12_default` (`74,063`) while cutting hotspot temp by 4 C (`83 C -> 79 C`), average board power to **`55.2 W`** (max `164 W`), and max fan speed by `689 RPM` (`2,763 -> 2,074 RPM`).
- SMU band distribution during `82,996` run (75 samples @ 2 s): `idle=35`, `desktop=15`, `burst=25`; `gfxclk=1525.6/2963 MHz`, `uclk_activity=3.2/61%`, `completed_jobs=11.4/100%`.

## 6. Companion Repo States

- `rn-air2spirv-rt`: `9bf1673` (clean)
- `metal2vulkan-1c0a4de8`: `727e46629` (clean)

## 7. Follow-up API & Live App Verification (`#74`, `#79`, `#86`, `#87`)

- **Device Info (`#79`, `81ff14e`) & Trivial SPI Selectors (`#86`, `21a78c9`)**:
  - Added `-gpuCoreCount` (`32` on RX 7600 / Navi 33) and `-singleFPConfig` (`0x3Full`).
  - Added `-protectionOptions`, atomic GPU/background queue priority getters/setters, `-globalTraceObjectID` (device, queue, command encoder, command buffer), `-isDrawable`/`-length` on textures, `-externFunctionNames` on libraries, and `-bitCodeFileSize`/`-bitCodeOffset`/`-libraryData` on functions.
  - Verified on installed `mtl-both` bundle: `_windowserver` (UID 88) `srgb_uid88_test` **`6/6 PASS`** (`UID88_RC=0`), `sel_79_86_test` **`TOTAL FAILS=0`** (`gpuCoreCount=32`, `singleFPConfig=0x3f`, non-zero trace IDs across device/queue/CB/compute/blit/render encoders, priorities `2->4->1` and `2->3`, protection `0`, texture `isDrawable=0`/`length=4096`, library/function metadata).
- **Upstream `#74` Suite & Preview Verification**:
  - `rt_compute_test`: `all passed` (`24.7 us`/CB).
  - `rt_render_test`: `all passed` (`15/15`, `0.056 ms`/pass).
  - `rt_texture_test`: `all passed` (`11/11`).
  - `gl_probe`: `0 failed`.
  - `Preview`: verified on `rt.bundle` with Seatbelt container cache.
- **QuickTime Player VCN Hardware Decode (`#87`)**:
  - 1080p HEVC playback verified with `libavcodec.62` and `libavutil.60` actively loaded in `QuickTime Player` + `VTDecoderXPCService` on `rt.bundle`.
- **3rd Public Geekbench 7 Metal Run (`#74` 3/3 complete)**:
  - Score: **`81,712`** (`11/11 PASS`, `151.4 s`, `AMD Radeon RX 7600 (RADV NAVI33)`), URL: `https://browser.geekbench.com/v7/gpu/548446` (claim `260502`).
  - New crash reports in `/Library/Logs/DiagnosticReports/` and `~/Library/Logs/DiagnosticReports/`: **`0`**.
  - SMU13 (75 samples @ 2 s): bands `burst=31`, `desktop=35`, `idle=8`, `medium=1`; `gfxclk=1901.6/2963 MHz`, `board_power_w=62.6/160 W`, `temp_hotspot_c=58.3/78 C`, `temp_edge_c=53.3/62 C`, `fan_rpm=1729.5/2215 RPM`, `uclk_activity_pct=4.5/67%`, `completed_jobs_pct=17.1/100%`.
