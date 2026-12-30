# Sleep / Wake Telemetry (RX 7600 / Navi 33 Dual-Head)

Reference issue: Helemen7/RedNavi#75
Branch: `feat/sleep-wake` (based on `upstream/main` `70434e3`)
Date: 2026-12-27

## Test Hardware & Environment

- GPU: AMD Radeon RX 7600 (Navi 33, PCI `1002:7480`, rev `0xcf`, 8 GiB VRAM, 256 MiB BAR0, PCIe 3.0 x8)
- Host: MacPro7,1 SMBIOS, AMD Ryzen 5 4500 (6C/12T), 24 GiB RAM, Gigabyte AM4 (BIOS `ErP = Enabled`)
- OS: macOS 26.6.2 (Build 25G83, Darwin 25.6.0 x86_64)
- Displays: Dual-head (`fb-head-count = 2`, `ordered-inherit`)
  - Head 0 (DP, Pipe 0, DIG4/PHY4): AOC 24G50F `1920x1080`
  - Head 1 (HDMI, Pipe 1, DIG0/PHY0): LG ULTRAWIDE `2560x1080@60Hz`
- Active PM / Thermal Boot-Args:
  - `rednavi_thermal_mode=0` (autonomous hardware SMU13 + SDMA1 unhalted, `sdma1_f32_cntl = 0x08084000`)
  - `rednavi_navi33_dpms=1`
  - `rednavi_s3=1`
  - `rednavi_fb_notify=1`
  - `rednavi_fb_exp=16`
  - `uapi-version = 11` (`RedNavi/vram_pool.h` untouched)

## Modular Architecture

Sleep/Wake is structured into cohesive, single-responsibility modules with minimal hooks in `RedNavi/kern_probe.cpp`:

1. `RedNavi/pm_state.h` + `tests/host/pm_state_test.cpp`: pure C++17 state machine (`Running -> Quiescing -> Suspended -> Resuming -> Running`, plus `Failed`), submission/cleanup gates, and per-head DPMS quarantine state.
2. `RedNavi/vram_suspend.h` + `tests/host/vram_suspend_test.cpp`: pure C++17 chunked (4 MiB) SDMA0 VRAM backup/restore manager preserving exact `vramOff`, coalescing `vmPool[]` page-table runs, enforcing strict memory caps, and freeing partial allocations on error.
3. `RedNavi/pm_sequence.h`: ordered Navi 33 Display Sleep (DPMS) and Full ACPI S3 suspend/resume orchestrator (PCIe/BAR restore, PSP SOS/TOC/TMR, pre-SMU MMHUB aperture, SMU13 + UCLK, GC FW/RLC, GFXHUB/MMHUB/GART, SDMA0 VRAM restore, GFX ring/MES/VMIDs, VCN 4.0.4, cold PSP-loaded DMUB 3.2.1, 9-phase BAR5-guarded dual-head DCN 3.2.1 restore with DCHUBBUB watermarks/ALLOW_PSTATE and DSCL0 1:1 bypass, hardware cursor restore, and `IOFramebuffer` wake handshake).
4. `RedNavi/gfx11.cpp`: `rn_sdma0_copy_linear` and `rn_gfx11_reset_for_resume` helpers.
5. `RedNaviFB/kern_fb.cpp`: emits `handleEvent(kIOFBNotifyDidWake, (void *)1)` alongside `kIOFBNotifyDidPowerOn` on `kIOPowerAttribute` wake so `IOGraphicsFamily` restores `serverNotified`, re-enables VBL (`updateVBL()`), and `IOAcceleratorFamily2` clears `fSystemSleeping` and re-runs `RedNaviDisplayPipe::initFramebufferResource()` on both pipes.

## Build & Host Unit Test Verification

- `make test`: 100% PASS (`pm_state_test: ALL PASS`, `vram_suspend_test: ALL PASS`, `smu13_policy_test: ok`, `navi33_gfx_test: ok`, `dp_stream_test: ok`, `boot_args_doc_test: 0 error(s)`).
- Clean Navi 32 build (`make clean && make`): PASS, 0 warnings in touched files.
- Clean Navi 33 build (`RN_FW_DIR=fw/navi33 RN_FW_ASIC="Navi 33" RN_OUT_SUFFIX=-navi33`): PASS, 0 warnings in touched files.
- Symbol audit (`nm -u` vs `/System/Library/Kernels/kernel`):
  - `RedNavi.kext`: 420 undefined symbols, 0 unexpected (only the 6 standard `IOPCIFamily` `IOPCIDevice` exports, 0 `IOGraphicsFamily` refs).
  - `RedNaviFB.kext`: 0 non-kernel undefined symbols beyond installed baseline.

## Phase 1 & Phase 2: Full ACPI S3 (3/3 Consecutive) + Display Sleep DPMS (3/3 Consecutive)

All 3 Full S3 cycles entered true hardware ACPI S3 (`ErP = Enabled`, full ATX power-off of fans/LEDs/GPU, PCIe `PERST#` cold reset confirmed via `s3-resume-probe`: `fb_loc_base=0, fb_loc_top=0, bios_scratch_7=0, mp0_c2p_81=0, pci_cmd=7, vram_probe_ok=1`) and woke automatically via RTC alarm (`pmset schedule wake`), with Firefox (PID 1028) and Aerial 4K wallpaper open across Cycles 2 and 3.

| Cycle | Type | Off Time | Suspend (`SetState 0`) | VRAM Saved (Regions / Chunks) | Wake (`SetState 1`) | SMU Probe (`hub/vcn/dcn/cg`) | Post-Wake Idle (`gfxclk / W / C`) | `WS_PID` / `FF_PID` | Crashes / Panics |
|-------|------|----------|------------------------|-------------------------------|---------------------|------------------------------|-----------------------------------|---------------------|------------------|
| S3 #1 | Full S3 | 52 s | 347 ms | 864.5 MiB (64 / 222) | 4.881 s | `0 / 0 / 0 / 0` | `12 MHz / 27 W / 47 C` | `208` / -- | `0 / 0` |
| S3 #2 | Full S3 | 52 s | 533 ms | 1.13 GiB (84 / 297) | 5.032 s | `0 / 0 / 0 / 0` | `12 MHz / 27 W / 48 C` | `208` / `1028` | `0 / 0` |
| S3 #3 | Full S3 | 53 s | 587 ms | 1.24 GiB (91 / 324) | 5.048 s | `0 / 0 / 0 / 0` | `12 MHz / 27 W / 47 C` | `208` / `1028` | `0 / 0` |
| DPMS #1-3 | Display Sleep (post-S3) | 3x 4 s | instant | N/A | instant | active | `12 MHz / 28 W / 46 C` | `208` / `1028` | `0 / 0` |

Key verified post-3rd-S3 invariants:
- `Total Sleep/Wakes since boot : 3`, `fb-head-count = 2`, `vcn-ready = Yes`, `smu-power-status = "active"`
- `s3-gfx-ring = ok`, `s3-cp-stat-after-restore = 0`, `s3-dcn-steps: last_step=9, dead_at=0, aux_ok=1, train_ok=1, p1_ok=1`
- `s3-p0-diag`: `dscl_snap=1 -> dscl_now=0`, `optc0_ctrl=0`, `otg0_dbuf=0x02000000`, `dp_stream=0x00010201`
- `IOAccelDisplayPipe::display_change_handler` received `event = <4>` (`kIOFBNotifyDidWake`) + `event = <8>` (`kIOFBNotifyDidPowerOn`) and re-ran `RedNaviDisplayPipe::initFramebufferResource` on both Head 0 and Head 1; flips advanced smoothly (`inherit-flip-count = 5184`, `pipe1-flip-count = 2496`, `display-tx-count = 8928`, `tx-wait-timeout = 0`).
- Visual confirmation: both monitors (DP + HDMI), hardware cursor, and 4K Aerial wallpaper resumed crisply with zero artifacts or flicker.

## Phase 3: Full Post-Wake Regression (After 3rd S3 Wake, Without Rebooting)

| Suite / Benchmark | Result | Details |
|-------------------|--------|---------|
| `vcn_5codec_verify --require-all` | **5/5 PASS** | `avc1`, `hvc1`, `hev1`, `vp09`, `av01` all `UsingHW = YES`, `FAIL = 0` |
| `gl_browser_p0_verify` | **29/29 PASS** | `PASSED=29, FAILED=0, INFO=3` |
| `gl_probe` | **PASS** | OpenGL 4.1 Metal - 90.5, 0 failed |
| `rt_features_test` | **17/17 ok** | Matches upstream baseline (`11 not ok` for unimplemented Metal 4/RT/sparse/mesh/counters) |
| `rt_surface_test` | **PASS** | `0 failures` |
| `rt_scanout_test` | **PASS** | `0 failures` |
| Geekbench 7 Metal (7.1.2) | **11/11 PASS** | Score **69,563** (`https://browser.geekbench.com/v7/gpu/551772`), 0 validation errors, Firefox + Aerial 4K open, `rednavi_thermal_mode=0` |
| SMU13 Dynamic Scaling (during Geekbench 7) | **PASS** | Idle `12 MHz / 27 W / 45 C / 1273 RPM` -> Peak `2,701 MHz / 162 W / 60 C edge (78 C hotspot) / 1,751 RPM (62% PWM)` -> Returned to `28 MHz / 28 W / 47 C / 1346 RPM` within 6 s (`od-fan-curve` active, `uclk = 1124 MHz` locked) |

## Operational Notes

- Pre-sleep WindowServer timeout (~30 s before power-off): macOS `powerd` logs `[WindowServer timed out(30000 ms)]` while `AMDRedNaviFB` runs with `rednavi_fb_exp=16` (where `setAttribute('powr', 0)` falls through to `kIOReturnUnsupported`). Display DPMS blanks immediately and S3 sleep/wake completes cleanly.
- Gigabyte AM4 ATX fan/LED power-off in S3: requires BIOS `Settings -> Platform Power -> ErP = Enabled`; RTC auto-wake (`pmset schedule wake`) continues to operate normally with `ErP = Enabled`.
