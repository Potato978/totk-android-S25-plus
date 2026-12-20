# XR Optimizations Pack (v1) — Implementation Guide

This archive bundles all **33 concrete optimization files** produced across **Runs 1–8** (December 20, 2026). *(Note: Run 9 did not execute before this bundle was generated.)*

Because `Potato978/totk-android-S25-plus` and `Potato978/XPlayer2-Mirror` were not publicly accessible or present in Drive/local workspace during the scheduled runs, every file is anchored to the public upstream layouts (`AurelioB/totk-android` and `Xandir150/Xplayer2`) so you can drop them straight into your forks.

---

## Tier 1 — Immediate Drop-In Config & CI Wins (Lowest Effort, Highest Safety)

| File | Repo | Where to Drop In | Verification Status |
|---|---|---|---|
| `totk-android-S25-plus/totk.env` | `totk-android-S25-plus` | App config / runtime env dir (`totk.env`) | Ready to drop in; verify FPS/thermals on S25+ |
| `shared/gradle-ci-cache.properties` | Both | Append to `gradle.properties` in repo root | Ready to drop in; verify CI cache hit rate |
| `shared/proguard-xr-rules.pro` | Both | `app/proguard-rules.pro` (or merge) | Ready to drop in; test minified release APK |
| `shared/check_16kb_elf.py` | Both | `scripts/check_16kb_elf.py` (run in GitHub Actions after APK build) | Tested in sandbox against compliant & non-compliant ELF64/APK fixtures |

---

## Tier 2 — `totk-android-S25-plus` High-Impact Engine & Frame-Pacing Integrations

| Run | File | Target Location / Hook | Type | Verification Status |
|---|---|---|---|---|
| 7 | `totk_staging_ring.h` | Native Vulkan upload/UBO allocator (`vkMapMemory` path) | Code integration | Compiled & unit-tested (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 7 | `totk_present_pacing.h` | `VK_GOOGLE_display_timing` / FrameTimeline present loop | Code integration | Compiled & unit-tested (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 8 | `totk_desc_stock.h` | Vulkan descriptor pool allocator (`TOTK_VK_DESC_STOCK`) | Code integration | Compiled & unit-tested (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 8 | `GameBoosterKeepalive.kt` | `com.aure.totk` — hook in `TotkActivity.dispatchKeyEvent` / `dispatchGenericMotionEvent` & `onResume` | Code integration | Syntax-verified; test >5 min gamepad-only session under One UI 7 |
| 1 | `totk_vma_coalesce.h` | Memory / dirty-page tracking flush path | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 2 | `totk_seed_prefetch.h` | `seed.vkpack` startup loader (before sequential `readahead()`) | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 2 | `totk_oryon_affinity.h` | Native thread startup affinity pinning (SM8750 2+6 Oryon) | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 6 | `totk_gpl_cache.h` | `VK_EXT_graphics_pipeline_library` 4-part cache | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 4 | `totk_xlate_pool.h` | Parallel `libtotk_xlate.so` miss queue | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 4 | `totk_audio_slew.h` | AAudio callback dynamic slew resampler | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 5 | `totk_thermal_drs.h` | Frame loop driven by `PowerManager.getThermalHeadroom(10)` | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 5 | `totk_pcache_flush.h` | Background Vulkan pipeline-cache saver | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 6 | `totk_romfs_reclaim.h` | RomFS streaming reader (cold-block `POSIX_FADV_DONTNEED`) | Code integration | Compiled (`gcc -std=c11 -Wall -Wextra -Werror`) |
| 3 | `vk_post_sbs_depth.comp` | Native Vulkan reversed-Z depth SBS 3D post-pass | Shader integration | Needs `glslc` SPIR-V compile + XREAL S25+ device test |

---

## Tier 3 — `XPlayer2-Mirror` Latency, Depth & XR Optics Integrations

| Run | File | Target Location / Hook | Type | Verification Status |
|---|---|---|---|---|
| 7 | `MirrorAudioCaptureBridge.kt` | `MirrorCaptureService` (FGS promotion + low-latency USB-C audio) | Code integration | Syntax-verified; test on Android 15 + XREAL USB-C DAC |
| 6 | `SafeMirrorPresentationHost.kt` | Host managing `MirrorPresentation` / `ExternalPlayerPresentation` | Code integration | Syntax-verified; test rapid XREAL hot-plug/EDID switches |
| 2 | `MirrorDisplayController.kt` | `MediaProjection` + `VirtualDisplay` resize & `Choreographer` loop | Code integration | Syntax-verified; test resize stability |
| 3 | `MirrorCropSolver.kt` | `MirrorCropPosition` aspect-ratio & cutout solver | Code integration | Syntax-verified; math verified on 3120×1440 cutout |
| 1 | `AsyncDepthFrameExtractor.kt` | `DepthFrameWorker` frame readback path (ping-pong PBO) | Code integration | Needs GLES3 device test on S25+ |
| 3 | `depth_preprocess_ssbo.comp` + `TfLiteZeroCopyPreprocess.kt` | TFLite GPU delegate input preprocessor | Shader + Kotlin | Needs GLES 3.1 compute + TFLite device test |
| 4 | `AdaptiveDepthGate.kt` | Gate in `DepthFrameWorker` before MiDaS inference | Code integration | Syntax-verified; tune `sadThreshold` on device |
| 4 | `depth_bilateral_upsample.frag` | Post-MiDaS depth upsampler before DIBR warp | Shader integration | Needs GLES 3.00 compile + visual check on XREAL |
| 1 | `sbs_dibr_temporal.frag` | `OuToSbsGlView` stereo warp pass | Shader integration | Needs GLES 3.00 compile + visual check on XREAL |
| 8 | `birdbath_optics_sbs.frag` | `OuToSbsGlView` final eye-pass (radial CA + soft edge feather) | Shader integration | Math verified in Python; tune `uChromaScale` per XREAL model |
| 2 | `AtwPosePredictor.kt` | `HeadOrientationTracker` late-latch rotational prediction | Code integration | Syntax-verified; tune `leadSeconds` against scanout |
| 5 | `GyroBiasCalibrator.kt` | `XrealImuReader` gyro feed | Code integration | Syntax-verified; test drift stability |
| 5 | `XrealUsbControlQueue.kt` | `GlassesController` / XREAL USB HID command path | Code integration | Syntax-verified; test unplug/replug recovery |
| 6 | `StereoComfortController.kt` | `OuToSbsGlView` stereo parallax ramp / menu flattener | Code integration | Syntax-verified; tune comfort ramp on device |

---

## Suggested Application Order
1. **Drop in Tier 1** (`totk.env`, `gradle-ci-cache.properties`, `proguard-xr-rules.pro`, `check_16kb_elf.py`) and confirm clean CI builds + 16 KB APK compliance.
2. **Integrate `totk-android-S25-plus` frame stability**: `totk_staging_ring.h` → `totk_present_pacing.h` → `totk_desc_stock.h` → `GameBoosterKeepalive.kt`.
3. **Integrate `XPlayer2-Mirror` lifecycle & latency**: `MirrorAudioCaptureBridge.kt` → `SafeMirrorPresentationHost.kt` → `MirrorDisplayController.kt` → `MirrorCropSolver.kt`.
4. **Integrate XR optics & depth upgrades**: `AdaptiveDepthGate.kt` → `sbs_dibr_temporal.frag` → `depth_bilateral_upsample.frag` → `birdbath_optics_sbs.frag`.
5. **Run on S25+ + XREAL**: verify frame pacing, thermal headroom scaling, USB audio lip-sync, and optical fringing.
