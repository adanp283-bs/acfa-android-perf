# ACFA 安卓版技术说明与后续路线

**交接基线为 0.7，已完成训练关短测，待补正式任务样本。** 本文面向继续开发和独立审阅的人。通读前两节即可了解现状，准备接手时从第 4 节开始。

> **下一步最有价值的工作**是找一份玩家在正式任务中掉帧时按下「采集日志」得到的文件，先判断慢在绘制、首次编译、场景加载还是长时间运行，再选择改动。现有证据支持训练关接近 30 FPS，尚不足以承诺全战役稳定 30 FPS。

| 项目 | 当前状态 |
|---|---|
| 范围 | 《装甲核心 for Answer》日版汉化 BLJM55005 01.02，安卓 ARM64 离线单机。AC4 和 Windows 版不在本轮范围内 |
| 目标 | 在 iQOO Pad Pro 8.8 英寸、16 GB、Adreno 840 上维持主场景 1920 × 1080、30 FPS，每帧约 33.3 ms |
| 画质约束 | 保持贴图、精度、阴影、透明效果、景深和后处理。沿用原有 1280 × 720 逻辑坐标及素材分辨率。性能对照固定选择 1080p |
| 版本 | 已在平板安装 0.7，包名 `dev.glint.acfajp.perf`，`versionCode=6`。0.6 的版本码为 5。原数据授权保留，测试后已退出游戏 |
| 本机入口 | 工程 `D:\AC\AndroidFA`，相邻的 `NativeJP` 保存移植基础和生成代码。[安装说明](平板安装/安装说明.txt) · [0.7 APK](平板安装/ACFA-Perf-0.7-arm64.apk) · [校验清单](平板安装/SHA256.txt) |

## 1. 移植如何运行

这是一款针对 ACFA 的静态重编译移植。它沿用社区 [ACFA-Port](https://github.com/SulphurS16/ACFA-Port) 的基础，适配本地日版程序和 Android 运行环境。可以把工作分成三层。

| 层次 | 本工程做了什么 | 审阅入口 |
|---|---|---|
| 游戏逻辑 | 构建前把 PS3 主处理器 PPU 的程序翻译成 C++，通过 NDK 编译为 ARM64。协处理器 SPU 优先执行预编译代码块，未覆盖时有解释器回退 | [构建清单](CMakeLists.txt) · [PPU](src/runtime/ppu_runtime.cpp) · [SPU](src/runtime/spu/spu_interp.cpp) |
| 系统服务 | 运行时承接游戏依赖的线程、文件、音频、输入与存档。仍保留部分 PS3 硬件和系统行为的兼容逻辑 | [启动与 JNI](android/bridge.cpp) · [虚拟文件系统](src/runtime/vfs.cpp) · [安卓音频](android/sound.cpp) |
| 图形 | 读取 PS3 图形芯片 RSX 的命令，将顶点与片段程序翻译成 GLSL，交给平板驱动编译，用 OpenGL ES 和 EGL 绘制及提交 | [RSX](src/runtime/rsx/rsx_core.cpp) · [渲染器](src/runtime/gpu/gles_renderer.cpp) · [显示与帧节奏](src/runtime/gpu/android_surface.cpp) |

**和社区项目的关系**　 [DukePS3](https://github.com/thecrixux/DukePS3/blob/android-refresh/README.md) 面向多款游戏，使用 RPCS3 系的 LLVM 重编译器、缓存和 Vulkan。[PDG3Android](https://github.com/xGowther2102/PDG3Android/blob/main/README.en.md) 与本工程更接近，针对单作提前重编译，图形端采用 Vulkan。本工程采用 OpenGL ES 3.1 接口，实机驱动报告 ES 3.2。单作范围便于围绕已知材质和命令做验证。没有同机同关卡的跨项目跑分，不能据此给图形 API 或项目排性能名次。

## 2. 为什么同一台平板能从约 5 帧升到 30 帧

0.5 和 0.6 启动时都报告 **72,708 个已重编译的 PPU 函数**。静态重编译在两版中已经存在。最有力的线索来自同一训练关的渲染日志。

| 同为 60 次游戏翻页的统计窗口 | 0.5 | 0.6 |
|---|---:|---:|
| 窗口结束时应用内时间 | 133.4525 s | 60.5407 s |
| 与上一窗口末尾的时间差 | 14.06 s | 2.00 s |
| 绘制调用 | 19,601 | 19,601 |
| 顶点总数 | 12,667,768 | 12,667,888 |
| 索引总数 | 39,927,024 | 39,927,438 |
| 20 次遮挡查询读回的累计耗时 | 4,634.9 ms | 145.8 ms |

两段绘制量接近，旧版在等待 GPU 结果上花了更多时间。查询计时包含等待，与 GPU 执行时间有重叠，不能把它再加到总帧耗时里。这里对比的是应用内翻页窗口，下一节另用系统实际显示数据衡量玩家看到的流畅度。

### 哪些改动可能贡献最大

- **0.2 到 0.5 打下基础。** 复用未改变的顶点、索引、纹理和渲染状态，优化 PPU 调用、SPU 等待、指令提交与帧节奏。0.6 预热后的统计中，按元素计算的顶点和索引复用率分别为 99.16% 和 99.73%。这些比例不能直接换算为提帧幅度。
- **0.6 精简着色器。** [顶点程序](src/runtime/gpu/compact_vertex.h) 展开可静态确定的数组访问，去掉后面没有读取的操作数加载。[片段程序](src/runtime/gpu/program_warmup.cpp) 只给实际引用的临时寄存器和纹理坐标做初始化。有一组源码原来为 64 个 R 槽和 9 个 H 槽清零，实际只引用其中 2 个。遇到不支持的形式或精简版编译失败时保留原始路径。
- **0.6 分开处理透明度测试。** [绘制状态](src/runtime/gpu/gles_renderer.cpp) 判断是否可能丢弃片段，[片段代码生成器](src/runtime/gpu/fp_glsl.cpp) 只在需要时发出固定透明度测试的 `discard`。游戏显式 KIL 和深度导出仍保留。这有利于驱动尽早跳过被遮挡的像素，具体收益依赖驱动和材质。[Android 图形优化指南](https://developer.android.com/games/optimize/optimization-tips)
- **0.6 减少额外读写和临时编译。** 深度打包前允许驱动丢弃即将整张覆盖的辅助颜色附件旧内容。预载从 43 组扩为带和不带透明度判断的 86 组组合。新组合仍可能在游玩时编译。
- **0.7 增加采集能力。** 0.7 延续 0.6 的渲染路径，主要新增游戏内回溯日志。约六倍的移动帧率提升发生在 0.5 到 0.6 之间。

对同一批 43 组预载源码计数，临时寄存器初始化从 1,727 降到 209，纹理坐标初始化从 430 降到 108，顶点操作数加载从 2,894 降到 1,892。**这些是源码统计**，未按每种材质每帧出现的频率加权。驱动可能进一步优化。尚未逐项开关对照，也没有 GPU 机器指令计数，无法分配每项改动的贡献比例。

## 3. 实机证据和已知局限

数据来自同一平板、1080p、TUTORIAL 01。帧率取 Android SurfaceFlinger 游戏图层的实际显示时间。P95 表示 95% 的帧间隔不超过该值。整机 GPU 忙碌率取自 KGSL，包含系统和其他进程的工作。

| 版本与场景 | 时长 | 平均 FPS | P95 间隔 | 最长间隔 | 整机 GPU 忙碌率 |
|---|---:|---:|---:|---:|---:|
| 0.5 起点静止 | 18.27 s | 4.27 | 249.30 ms | 249.30 ms | 未采集 |
| 0.6 起点静止 | 19.87 s | 30.00 | 33.25 ms | 49.87 ms | 64.98% |
| 0.5 推进和转向 | 59.65 s | 5.01 | 249.30 ms | 282.55 ms | 99.27% |
| 0.6 推进和转向 | 63.90 s | 30.00 | 33.25 ms | 66.49 ms | 61.23% |
| 0.6 视角和飞行，含切换 | 59.98 s | 29.86 | 33.25 ms | 199.48 ms | 56.08% |
| 0.7 短测，含两次采集 | 31.48 s | 29.99 | 49.87 ms | 49.87 ms | 65.66% |

**如何解读**　 起点静止对照最可比。移动使用相同操作顺序，进度和视角有差异。0.7 的 P95 高于 0.6 移动样本，时长与操作也不同，要用 0.7 同路线按与不按按钮的对照才能评估采集开销。30 FPS 是当前显示上限，不能靠 GPU 忙碌率推算 60 FPS。

**最值得追踪的一次卡顿**　 切入飞行训练时系统显示间隔达到 199.48 ms。应用在启动后 175.6602 s 记录翻页间隔 189.37 ms，其中渲染命令队列（FIFO）空等 188.39 ms，只有两次绘制。附近有文件读取和线程初始化。优先查游戏线程何时再次提供绘制命令。另有运行时着色器链接记录，时间不同，不能直接归为这次停顿的原因。

[0.6 实测详情](测试结果-0.6.md) · [训练起点](test/iqoo06-fixed.png) · [飞行画面](test/iqoo06-flight.png) · [0.7 采集界面](test/iqoo07-capture.png)。已做画面抽查，未做全战役逐像素验证。电脑模拟器适合检查功能与回归，不能替代平板性能测试。

## 4. 下一次拿到掉帧日志怎么查

**玩家只需在掉帧时点一次顶部眼睛右侧的「采集日志」。** 隐藏虚拟手柄后按钮仍可见。等待保存提示，文件位于平板 `Download/ACFA/ACFA-年月日-时分秒-毫秒.txt`。记下关卡和刚才的动作，便于还原现场。日志仅保存到本地。

1. **确认采集范围。** 查文件头的版本、分辨率、`duration_s` 和结尾 `# END ACFA capture`。只覆盖本次启动到点击时的最近 1,800 秒。检查 `burst_lines_omitted` 是否非零，文字过密可能被限量，帧记录另存。温控等级只取保存时的一次读数。
2. **找出最差的一秒。** 先看 `last_frame_age_ms`，它能反映点击时尚未结束的等待。再从每秒表的 `worst_ms`、`ge_50ms`、`ge_100ms` 定位慢帧，必要时查最后 15 秒逐帧明细。模式或窗口切换会断开时间差统计，缺少可比间隔时可能显示 0 FPS。
3. **用同一应用时间轴查原因。** 以 `until_game_s` 或 `game_s` 对照下方运行日志的方括号时间。先看慢帧前后约 2 秒，区分同一帧数据和整段汇总。将 `slow mission flip`、`live links`、`query reads`、纹理上传及线程事件放在一起看。`present` 包含限帧等待。慢帧明细有限频，不能靠数行数计算掉帧率。
4. **分清三种计数。** `flips/s` 是游戏内部翻页，应用帧时间来自成功的 EGL 提交，SurfaceFlinger 才是系统实际显示。若要判断是否实际显示卡顿，另采系统时间戳。`test/surface_stats.py` 读取已录制的系统数据，不能直接拿按钮文件当输入。

本机例子为 `build/iqoo07capture.log`，由平板 TXT 复制而来，覆盖约 83.71 秒。另一个 `build/iqoo07capture.txt` 是约 31.48 秒的系统采样。两者统计范围不同。半小时边界通过[模拟时间测试](test/recent_log.cpp)，还没有在平板上连续玩满半小时验证。

## 5. 后续任务路线

以下为建议顺序。先建立可重复的现象，再决定改哪一段。保留 0.7 作为对照。

| 优先级 | 工作和切入点 | 何时算完成 |
|---|---|---|
| P0　正式任务基线 | 从玩家反馈最明显的关卡开始。记录机体、武器、路线、敌群、爆炸或烟雾、首次进入与重复进入、温控和充电状态。先查已有日志 | 至少能定位一次掉帧的相对时间、场景和可疑环节，说明是否可复现。单列加载和过场，保留未裁剪数据 |
| P1　定位长帧 | FIFO 长时间空等时查资源读取、任务线程和同步。首次出现材质才卡时查 `live links` 及缓存命中。持续高负载时查着色器、透明特效、深度打包与读回等待 | 每次只改变一个因素，用同机、同分辨率、同路线复测。比较平均帧率、P95、P99、最大间隔和每分钟帧间隔超过或等于 100 ms 的次数，给出前后日志 |
| P1　画面与稳定性 | 复查涂装、透明边缘、粒子、阴影、景深、HUD、音画同步。建议做一次 30 分钟以上连续运行，在第 31 分钟后采集 | 对照截图、声音和帧节奏。确认文件可读，时间窗约 1,800 秒，旧记录退出窗口，重复保存互不覆盖。报告持续运行后是否降频或崩溃 |
| P2　解释六倍提升 | 若需要定量归因，在独立测试构建中分别关闭顶点精简、片段精简、透明度专门处理及旧附件丢弃提示。固定缓存条件，区分冷启动与稳定运行 | 每个版本有开关清单、相同场景的重复测量和画面对照。若都碰到 30 帧上限，报告耗时或负载差异，避免按 FPS 强行排名 |
| 探索项 | 仅在实测表明现有后端持续受限时评估 Vulkan。60 FPS 需要约 16.7 ms 的帧预算，还要验证逻辑速度、输入与音频 | 单独立项，保留可用的 GLES 版本。当前目标仍为 1080p、原画质、正式任务稳定 30 FPS |

**建议复测方法**　 每轮先跑训练起点和一分钟推进转向，再跑同一段正式任务。记录版本、画质、热身时间和缓存状态。关键场景尽量重复三次并报告波动。系统采样建议每约 0.5 秒读取一次，同一图层相邻窗口应有重叠。诊断版 0.6a 的移动样本有 26 处断档，算出的 26.47 FPS 已作废。

## 6. 给审阅者的入口

可直接复制下段作为只读审阅任务。

> 请先读本文，以 0.7 为基线。优先检查着色器变换是否等价、固定透明度判断的适用条件、深度打包时旧内容能否安全丢弃，以及日志在卡顿、退出、跨窗口时是否准确。复核实机数据和后续路线。请按影响等级列出文件与函数、证据、用户可见影响、最小复现方式和建议验证方法。将已确认问题、推测和缺失证据分开。此次仅审阅，不改代码、不重打包、不操作设备。

| 审阅问题 | 主要文件与关键点 |
|---|---|
| 着色器结果是否一致 | [compactVertex](src/runtime/gpu/compact_vertex.h)、[compactFragment 和 shader](src/runtime/gpu/program_warmup.cpp)。查动态索引回退、默认输出、写掩码、纹理坐标 9、源码缓存键和编译失败路径 |
| 透明处和深度是否正确 | [gles_renderer.cpp](src/runtime/gpu/gles_renderer.cpp) 的 `draw`、`depthAsColor`、`resolveCounts` 与 [fp_glsl.cpp](src/runtime/gpu/fp_glsl.cpp)。查浮点目标、ALWAYS、显式 KIL、深度写出、模板通道与完整覆盖条件 |
| 计时是否可信 | [android_surface.cpp](src/runtime/gpu/android_surface.cpp) 的 `swap`、[rsx_core.cpp](src/runtime/rsx/rsx_core.cpp) 的任务统计、[surface_stats.py](test/surface_stats.py) 的去重和窗口连续性 |
| 一键采集会不会干扰游玩 | [触控](java/dev/glint/acfajp/PadView.java) → [后台保存](java/dev/glint/acfajp/GameActivity.java) → [JNI](android/bridge.cpp) → [历史快照](src/runtime/recent_log.h)。查多点触控、冻结时刻、记录超限、写入失败、退出和应用切后台 |

### 在本机只读复核

以下 PowerShell 7 命令使用现有记录，不连接平板。`build/`、安装目录、预载资产和日志在 [.gitignore](.gitignore) 中，其他工作副本可能缺少原始样本。缺少时请标明哪些数据只能从报告引用。

```powershell
Set-Location -LiteralPath 'D:\AC\AndroidFA'
. ./env.ps1
& $py -B -X utf8 test/surface_stats.py build/iqoo05fixed.txt build/iqoo05move.txt build/iqoo06fixed.txt build/iqoo06move.txt build/iqoo06extra.txt build/iqoo07capture.txt
& $py -B -X utf8 test/mission_stats.py build/iqoo06.log
& $py -B -X utf8 test/mission_stats.py build/iqoo07capture.log
Select-String -Path build/iqoo05.log,build/iqoo06.log -Pattern '19601 draws','72708 recompiled','slow mission flip 189'
Get-FileHash -LiteralPath '平板安装/ACFA-Perf-0.7-arm64.apk' -Algorithm SHA256
```

`mission_stats.py` 会跳过首次任务窗口，统计后续完整窗口的中位数。短日志若凑不齐窗口，请直接看第 4 节的每秒表。0.7 基线 APK 的 SHA-256 为 `286454ea4afd9c5f3e65bd93be44b7f7ecf788bc91933ae3513eee36512f4042`。

<details>
<summary>用本机保存的 43 组原始样本复算第 2 节的源码计数（可选）</summary>

沿用上面的工作目录和 PowerShell 会话。脚本按旧版固定的 GLSL 生成格式统计引用，计算每组独立使用的槽和同一指令内被读取的操作数。它不执行着色器，也不验证像素等价。

```powershell
@'
from pathlib import Path
import re, struct, sys
sys.path.insert(0, 'test')
from pack_programs import parse
old = list(parse(Path('build/backup05/pairs04.bin').read_bytes()))
new = list(parse(Path('assets/boot/pairs04.bin').read_bytes()))
r0 = r1 = tc = v0 = v1 = 0
for pair in old:
    _, n, _ = struct.unpack_from('<III',pair)
    v, f = pair[12:12+n].decode(), pair[12+n:].decode()
    r0 += sum(map(int,re.search(r'struct Regs \{ vec4 r\[(\d+)\]; vec4 h\[(\d+)\]', f).groups()))
    r1 += len(set(re.findall(r'R\.[rh]\[\d+\]', f)))
    tc += len(set(re.findall(r'\btc\[[0-9]\]', f)))
    for line in v.splitlines():
        for m in re.finditer(r'\b(s[012]) = [^;]+;',line):
            v0 += 1
            v1 += m[1] in line[m.end():]
print('pairs', len(old), len(new), 'registers', r0, r1, 'coords', 10*len(old), tc, 'operands',v0,v1)
'@ | & $py -B -X utf8 -
```

预期输出为 `pairs 43 86 registers 1727 209 coords 430 108 operands 2894 1892`。

</details>

### 以后进入开发阶段

构建步骤见 [README 的本机重建章节](README.md#本机重建)。`build.ps1` 会写入安装目录，`verify_delivery.py` 会重写校验清单。新实验请另起版本并保留基线。不要把 0.6 当作能直接降级覆盖 0.7 的安装包。签名材料仅由工程持有人保管，审阅无需私钥或密码。对外提供材料时优先使用本文、必要源码和脱敏日志片段，避免把包含游戏资源、个人路径和签名文件的整个工作区发出。
