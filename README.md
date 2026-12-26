# ACFA Android Perf (0.13)

**English** | [简体中文](README.zh-CN.md)

Offline Android ARM64 static-recompilation runtime & OpenGL ES 3.1/3.2 renderer for *Armored Core: For Answer* (JP `BLJM55005 v01.02`), built on top of the MIT-licensed [ACFA-Port](LICENSE) and [AC4-Port](LICENSE-AC4) native ports.

> **Disclaimer**: This repository contains **source code, build scripts, host tests, and documentation only**. It does **not** include any game data, recompiled game binaries, PlayStation 3 firmware, or encryption keys. *ARMORED CORE for Answer* is © FromSoftware, Inc. Users must supply their own legally obtained disc copy locally.

---

## Highlights (`0.8` → `0.13`)

- **Locked 1080p @ 60 FPS on mobile Snapdragon / Adreno**:
  - Measured on **iQOO Pad Pro 8.8"** (Snapdragon ARM64, Adreno 840, 16 GB RAM, 2304×1440 panel, Android 17) across an **18-minute (64,501-frame) continuous gameplay session** at **1920×1080**:
    - **60.05 FPS average / 60.16 FPS median** (`95.5%` of 120-frame windows ≥ 59.5 FPS, `98.7%` p95 frame time ≤ 18 ms)
    - **4.45 ms median FIFO CPU time** (down from `27.6–29.0 ms` in `0.10`), leaving **12.14 ms/frame** of pacing headroom
    - **`0` thermal throttling** (`android_thermal_status=0`), **`0` gameplay audio underruns**, **`0` live shader stutters** after warmup
- **One-Tap Resolution & Frame-Rate Controls**:
  - Direct launcher buttons for **`1080p` (1920×1080)**, **`原生` (dynamic 16:9 native, e.g. 2304×1296 on 2304×1440)**, and **`720p` (1280×720)**, plus **60 FPS / 30 FPS** toggle.
- **Japanese Console Controls**:
  - `AC_JP=1` restores PS3 JP `ENTER_BUTTON_ASSIGN = 0` (**`○` confirm, `×` cancel**).
- **PC ↔ Android Bidirectional Save Sync**:
  - Built-in on-demand LAN / USB (`adb forward`) HTTP sync server in [SaveSync.java](java/dev/glint/acfajp/SaveSync.java) with a one-time 6-digit PIN, Zip-Slip & CRC verification, automatic pre-overwrite backups, transactional `.new` → `.old` atomic commits, and offline ZIP export/import.
  - Companion PC CLI tool in [tools/pc-save-sync/sync_saves.py](tools/pc-save-sync/sync_saves.py) (zero third-party dependencies, even works on `zlib`-less Python).

---

## Reference Test Device

All real-device 60 FPS telemetry below was captured on:

| Spec | Value |
| --- | --- |
| **Device** | **iQOO Pad Pro 8.8"** (model `iPA2693`) |
| **CPU** | Octa-core ARM64 (6 × 3.63 GHz + 2 × 4.61 GHz) |
| **GPU / Driver** | **Qualcomm Adreno (TM) 840** · OpenGL ES 3.2 `V@0842.44.3` |
| **Key Extensions** | `GL_EXT_buffer_storage`, `GL_EXT_texture_compression_s3tc`, `EGL_KHR_create_context_no_error`, `EGL_ANDROID_presentation_time` |
| **Memory** | 16 GB RAM |
| **Display** | 2304 × 1440 (16:10; native 16:9 render target `2304 × 1296`, dynamic refresh rate) |
| **OS** | Android 17 (OriginOS) |

---

## Optimization Progression (`0.8` → `0.13`)

| Version | Key Changes | Real-Device Impact (1080p, iQOO Pad Pro 8.8") |
| --- | --- | --- |
| **0.8** | API 33+ `AChoreographer_postVsyncCallback` hardware VSync pacing, SPU ARM64 NEON + inline MFC channels, shader cache ceiling (`2048` / `32 MiB`) + timeout dedup | Exact 33.24 ms SF lock (`0` judder) at 30 FPS target |
| **0.9** | 128-query non-blocking async occlusion pool (`271 ms → 0.17 ms`), triple-buffered `GL_EXT_buffer_storage` persistent coherent rings, hardware S3TC/DXT passthrough, `fp_scan` `tex_mask` pruning, 60 FPS default + 4-thread ADPF hints | Light/medium scenes hit **60.18 FPS**; heavy combat 20–46 FPS |
| **0.10** | `16 MiB × 3` UBO ring + `8 KiB` tail guard (`uboFallbacks = 0`), GLES 3.1 `glBindVertexBuffer` on dedicated non-zero streaming VAO, hoisted NEON vertex conversion, immutable `samplerPool`, `EGL_KHR_create_context_no_error`, NEON `renderer_transform_constants`, `NV308A` coalescing | Zero UBO fallbacks, zero live shader links, uncovered `79,840` semaphore `glFlush()` calls |
| **0.11** | Removed redundant per-semaphore `glFlush()`, 64 KiB `texPageBits` & 4 KiB `localGeoPageBits` O(1) invalidation bitsets, prefix-trimmed `VpConst` UBO uploads, `android:appCategory="game"`, JP `○` confirm fix (`0x0112 = 0`) | Matched 83.7k-draw heavy combat jumped **21.51 → 58.58 FPS (+172%)**, GPU time **−43%** (`8.31 ms`), 2-mission avg **58.80 FPS** |
| **0.12** | Disabled intrusive `GL_TIME_ELAPSED_EXT` by default (opt-in `ACFA_GPU_TIMER=1`), eliminated 60 FPS HSync double-sleep (`vblank` + `FramePacer`), O(1) `slotMemo[544]` VP lookup, 16384/8192 mesh/index caps + pressure eviction, `!hasRestart` zero-copy triangle fast path, 8-way associative `TextureSlot`, local-VRAM `fp_scan` memo | **18-minute average 60.05 FPS / median 60.16 FPS**, FIFO CPU **4.45 ms** median, `0` mesh rejects |
| **0.13** | One-tap `1080p` / `原生` / `720p` launcher selector + dynamic `renderEdge` `[100..225]`, amortized `trimMeshes()` (256/cycle), PIN-protected PC ↔ Android bidirectional save sync + offline ZIP export/import | Feature-complete `0.13` release |

---

## Requirements & Building

- **Target device**: Android 11+ (API 30+), `arm64-v8a`, OpenGL ES 3.1+
- **Host toolchain**: Android NDK r28+, Android SDK (`platforms/android-35`, `build-tools/35.0.0`), JDK 11+, CMake 3.22+, Ninja, Python 3.11+, and adjacent `../NativeJP` prepared PPU/SPU translation sources & legally obtained `BLJM55005 v01.02` disc data.
- Configure your local toolchain paths via environment variables (`ANDROID_NDK_HOME`, `ANDROID_SDK_ROOT`, `JAVA_HOME`) or create a gitignored `env.local.ps1`:

```powershell
. ./env.ps1
./build.ps1 -TestOnly
./build.ps1 -SkipNative
& $py -X utf8 verify_delivery.py
```

Host unit & regression tests live under [test/](test/) (`frame_pacer.cpp`, `spu_ops.cpp`, `fp_scan.cpp`, `recent_log.cpp`, `bulk_equal.cpp`, `geometry.py`, `draw_state.py`, `fifo.py`, `pacing.py`, `targets.py`, `hints.py`, `reservation.py`, `warmup.py`, `perf011.py`, `save_sync.py`, `dxt.py`, `vmx.py`, `icall.py`).

## PC ↔ Android Save Sync

1. Open **ACFA 优化版 0.13** on Android and tap **「同步 PC 存档」** to start the temporary PIN-protected sync server (automatically shuts down on close, background, or game launch).
2. On Windows, run `tools/pc-save-sync/sync_saves.bat` (set `ACFA_PC_SAVEDATA` or pass `--pc-dir <path>` to your PC `savedata` folder). Over USB with `adb` on `PATH`, it forwards port `18765` automatically; over Wi-Fi, enter the LAN IP shown on the tablet.
3. Alternatively, use **「导出存档 ZIP」 / 「导入存档 ZIP」** directly inside the Android dialog or open `http://<tablet-ip>:18765` in a desktop browser.

---

## Historical Notes & Docs

- [架构说明与优化路线图](ACFA-Android-技术说明与路线图.md)
- Historical early test logs: [0.6](测试结果-0.6.md) · [0.5](测试结果-0.5.md) · [0.4](测试结果-0.4.md) · [0.3](测试结果-0.3.md)

## License & Credits

Licensed under the **MIT License** — see [LICENSE](LICENSE), [LICENSE-AC4](LICENSE-AC4), and [THIRD_PARTY.md](THIRD_PARTY.md).
