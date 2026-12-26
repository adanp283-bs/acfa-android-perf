# ACFA Android Perf (0.13)

[English](README.md) | **简体中文**

《装甲核心 for Answer》（日版 `BLJM55005 v01.02`）离线 Android ARM64 静态重编译运行时与 OpenGL ES 3.1/3.2 渲染器，基于 MIT 协议的开源移植项目 [ACFA-Port](LICENSE) 与 [AC4-Port](LICENSE-AC4) 扩展与深度优化。

> **免责声明**：本仓库**仅包含源代码、构建脚本、宿主机测试与技术文档**，**不包含**任何游戏本体数据、重编译后的游戏二进制、PlayStation 3 系统固件或解密密钥。《装甲核心 for Answer》（*ARMORED CORE for Answer*）版权归 FromSoftware, Inc. 所有，用户须自行在本地提供合法拥有的正版光盘数据。

---

## 核心特性（`0.8` → `0.13`）

- **移动端 1080p 稳锁 60 FPS**：
  - 在 **iQOO Pad Pro 8.8"**（骁龙 ARM64、Adreno 840、16 GB RAM、2304×1440 屏幕、Android 17）上实测 **18 分钟（64,501 帧）连续战斗**（`1920×1080`）：
    - **平均 60.05 FPS / 中位 60.16 FPS**（`95.5%` 的 120 帧窗口 ≥ 59.5 FPS，`98.7%` 窗口 p95 帧间隔 ≤ 18 ms）
    - **FIFO 渲染线程 CPU 中位耗时 4.45 ms**（较 `0.10` 的 `27.6–29.0 ms` 降低约 84%），每帧富余 **`12.14 ms`** 渲染裕量
    - **18 分钟全程零降频**（`android_thermal_status=0`）、**局内零音频欠载**、预热后**零运行时着色器编译卡顿**
- **一键分辨率与帧率切换**：
  - 启动页左侧提供直观横排按钮，一键直切 **`1080p`（1920×1080）**、**`原生`（按设备横屏自动计算 16:9 点对点分辨率，如 2304×1440 平板为 2304×1296）**、**`720p`（1280×720）**，以及 **60 FPS / 30 FPS** 目标帧率。
- **日版主机键位**：
  - `AC_JP=1` 下正确返回 PS3 日版 `ENTER_BUTTON_ASSIGN = 0`（**`○` 确认、`×` 取消**）。
- **PC ↔ 平板 双向存档同步（零丢档保护）**：
  - 平板端内置按需启停的局域网 / USB（`adb forward`）HTTP 同步服务（[SaveSync.java](java/dev/glint/acfajp/SaveSync.java)）：随机 6 位一次性配对码、Zip-Slip 路径与 CRC 校验、覆写前双端自动备份、`.new → .old → swap` 事务原子提交，同时支持离线 ZIP 导入/导出。
  - 附带零第三方依赖的 PC 端同步脚本 [tools/pc-save-sync/sync_saves.py](tools/pc-save-sync/sync_saves.py)（即使在不含 `zlib` 的精简 Python 环境下也可直接运行）。

---

## 实测参考设备

以下 60 FPS 实机数据均在以下硬件上采集：

| 项目 | 参数 |
| --- | --- |
| **设备型号** | **iQOO Pad Pro 8.8"**（型号代码 `iPA2693`） |
| **CPU** | 8 核 ARM64（6 × 3.63 GHz + 2 × 4.61 GHz） |
| **GPU / 图形驱动** | **Qualcomm Adreno (TM) 840** · OpenGL ES 3.2 `V@0842.44.3` |
| **关键扩展支持** | `GL_EXT_buffer_storage`、`GL_EXT_texture_compression_s3tc`、`EGL_KHR_create_context_no_error`、`EGL_ANDROID_presentation_time` |
| **内存** | 16 GB RAM |
| **屏幕** | 2304 × 1440（16:10，原生 16:9 渲染为 `2304 × 1296`，支持动态刷新率） |
| **系统** | Android 17（OriginOS） |

---

## 性能优化演进记录（`0.8` → `0.13`）

| 版本 | 核心改动 | 实机效果（1080p，iQOO Pad Pro 8.8"） |
| --- | --- | --- |
| **0.8** | Android 13+ `AChoreographer_postVsyncCallback` 硬件 VSync 节拍、SPU ARM64 NEON 与内联 MFC 通道、着色器缓存上限（`2048` / `32 MiB`）与超时去重 | 30 FPS 档位下精确锁定 33.24 ms（0 抖动） |
| **0.9** | 128 槽非阻塞异步遮挡查询池（`271 ms → 0.17 ms`）、三缓冲 `GL_EXT_buffer_storage` 持久一致性环形缓冲区、硬件 S3TC/DXT 纹理直通、`fp_scan` 纹理掩码裁剪、默认 60 FPS + 4 线程 ADPF 性能提示 | 轻中负载达 **60.18 FPS**；重战 20–46 FPS |
| **0.10** | `16 MiB × 3` UBO 环 + `8 KiB` 尾保护区（`uboFallbacks = 0`）、GLES 3.1 独立非零 VAO `glBindVertexBuffer`、外提 NEON 顶点转换、不可变 `samplerPool`、`EGL_KHR_create_context_no_error`、NEON `renderer_transform_constants`、`NV308A` 合包 | 零 UBO 回退、零运行时着色器链接，探针抓出每 60 帧 `79,840` 次信号量 `glFlush()` |
| **0.11** | 移除信号量释放时的冗余 `glFlush()`、64 KiB `texPageBits` 与 4 KiB `localGeoPageBits` O(1) 页位图失效、`VpConst` 按需前缀上传、`android:appCategory="game"`、修复日版 `○` 确认键（`0x0112 = 0`） | 同负载 8.37 万绘制重战帧率 **21.51 → 58.58 FPS（+172%）**，GPU 耗时 **−43%**（`8.31 ms`），两关均值 **58.80 FPS** |
| **0.12** | 默认关闭在 Adreno 840 上致卡的 `GL_TIME_ELAPSED_EXT` 查询（保留 `ACFA_GPU_TIMER=1` 开关）、消除 60 FPS HSync 下 `vblank` 与 `FramePacer` 双层休眠打架、`currentVertex()` O(1) `slotMemo[544]`、网格/索引缓存扩至 16384/8192 + 压力即时回收、无重启动三角形零拷贝快路径、8 路关联 `TextureSlot`、本地显存 `fp_scan` 页位图缓存 | **18 分钟平均 60.05 FPS / 中位 60.16 FPS**，FIFO CPU 中位 **4.45 ms**，`0` 次网格缓存拒绝 |
| **0.13** | 启动页横排一键切换 `1080p` / `原生` / `720p` + 通用 `renderEdge` `[100..225]`、`trimMeshes()` 周期清理分摊（单次上限 256 项）、带 6 位 PIN 的 PC ↔ 平板双向存档同步与离线 ZIP 导入/导出 | 功能完整版 `0.13` |

---

## 环境要求与构建

- **目标设备**：Android 11+（API 30+）、`arm64-v8a`、OpenGL ES 3.1+
- **构建环境**：Android NDK r28+、Android SDK（`platforms/android-35`、`build-tools/35.0.0`）、JDK 11+、CMake 3.22+、Ninja、Python 3.11+，以及相邻 `../NativeJP` 目录下预先准备好的 PPU/SPU 转译源码与个人正版 `BLJM55005 v01.02` 光盘数据。
- 通过环境变量（`ANDROID_NDK_HOME`、`ANDROID_SDK_ROOT`、`JAVA_HOME`）配置工具链路径，或在仓库根目录新建被 `.gitignore` 忽略的 `env.local.ps1`：

```powershell
. ./env.ps1
./build.ps1 -TestOnly
./build.ps1 -SkipNative
& $py -X utf8 verify_delivery.py
```

宿主机单测与回归套件位于 [test/](test/) 目录（包含 `frame_pacer.cpp`、`spu_ops.cpp`、`fp_scan.cpp`、`recent_log.cpp`、`bulk_equal.cpp`、`geometry.py`、`draw_state.py`、`fifo.py`、`pacing.py`、`targets.py`、`hints.py`、`reservation.py`、`warmup.py`、`perf011.py`、`save_sync.py`、`dxt.py`、`vmx.py`、`icall.py`）。

## PC ↔ 平板 存档同步用法

1. 在平板打开 **ACFA 优化版 0.13** 启动页，点击右侧 **「同步 PC 存档」**，弹窗会显示局域网地址与 **6 位随机配对码**（关闭弹窗、切后台或启动游戏时服务自动停止）。
2. 在 Windows 电脑上运行 `tools/pc-save-sync/sync_saves.bat`（可通过环境变量 `ACFA_PC_SAVEDATA` 或 `--pc-dir <目录>` 指定 PC 端 `savedata` 路径）：
   - 插着 USB 且 `adb` 在 `PATH` 中时，会自动执行 `adb forward tcp:18765 tcp:18765` 免输 IP 直连；
   - 无线局域网下输入平板弹窗显示的 IP 即可连接。
3. 输入 6 位配对码后，根据两边存档的时间戳对比表选择 **智能双向同步（取最新）** / **平板 → PC** / **PC → 平板**；每次覆盖前双端均会自动备份旧档到 `savedata_backups/`。
4. 也可不使用脚本：直接在平板弹窗内点击 **「导出存档 ZIP」 / 「导入存档 ZIP」**，或在电脑浏览器打开平板显示的 `http://<平板IP>:18765` 手动上传/下载。

---

## 技术文档与历史实测记录

- [架构说明与优化路线图](ACFA-Android-技术说明与路线图.md)
- 早期版本实测记录：[0.6](测试结果-0.6.md) · [0.5](测试结果-0.5.md) · [0.4](测试结果-0.4.md) · [0.3](测试结果-0.3.md)

## 开源协议与致谢

本项目基于 **MIT License** 开源，详见 [LICENSE](LICENSE)、[LICENSE-AC4](LICENSE-AC4) 与 [THIRD_PARTY.md](THIRD_PARTY.md)。
