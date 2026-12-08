# SpectraScope 频谱瀑布分析仪

面向信号文件分析的桌面工具：打开 WAV、SigMF 或原始数据文件（样点类型与实/复可选），用频谱图与瀑布图观察信号随频率和时间的变化，并完成标记测量、信号检测、回放与片段导出。SDR / 声卡作为可选实时输入。

## 当前状态

- 阶段：需求与技术方案 v4.3 + 用户手册 v1.1；**M0 八项全部完成、M1 100%、M2 100%、M3 10%（整体 ≈86%，按人日口径，见文档 9.1，2026-12-06）**；`SpectraScope.exe` 已能打开文件连续出图（**DSP 已在独立线程跑，UI 只重绘**；**声卡可作实时输入，与文件走同一条 worker**；**20 MS/s 自动 2× 多相抽取到 10 MS/s，每行覆盖 100%**；**中央三块：频谱 / 瀑布 / 信号列表，都能拖动、都能右键隐藏**；瀑布可滚轮回看、右键挑行看历史谱，两图共用一份频率范围可缩放/平移，十字游标跨视图联动，M1/M2 频段标记与 Δ，检测表八列全可拖宽/列序可搬/可排序/右键/单击跳转，且宽度铺满面板不留空（OBW 99%、占空比、漂移、带内 SNR 名副其实），频谱/检测 CSV 导出，全文件扫描与批量扫描、**批量扫描目录（后台排队 + 汇总 CSV）**、监视目录自动打开，**右栏数据健康卡片（削波/直流/IQ 不平衡/近乎全零 + 64 桶直方图）**，**具名预设（工程 → 预设，一键切视角）**，瀑布色条与行高缩放，全屏与窄屏折叠与高 DPI，3 dB 带宽 / CNR / OBW 99% / 信道功率 / 滚动统计，工程保存/载入（含三栏布局），片段 SigMF / raw / WAV 导出，播放变速与入/出点，raw 边车与试读统计，**导入检查（工程 → 检查文件参数…：打开前先看 I/Q 波形 + 统计，raw 类型猜错一眼可见；**采样率与中心频率也能手填**，raw 无元数据时这是唯一标定入口，填了时长/频率轴/RBW/导出头全跟着走；图片/文档按魔数挡掉）**，拖入打开 + 最近文件 + Ctrl+G 跳频 + F1 速查），**v4.0 五条体验修正**（打开文件先停在第一帧看参数、频率轴写绝对频率而不是以 0 为中轴、点检测表行只在频谱上打半透明带宽色块不再抢视野（双击才放大）、`Shift`+拖动做区间测量给出带宽/起止/峰均/峰−噪声底、左栏「刷新率」5–120 帧/s 可设），**没有 GPU 也能跑（v4.1：瀑布有 QPainter 软件后端，`--no-gpu` 一行切换，GL 起不来还会自动兜底重启）**，**740 余项断言（实测 740–744）+ 36 项 ctest 全绿**；程序放在 `App\` 文件夹里（**不再打 zip**）
- **逐项进度以文档第 9 章「实施进度」为准** —— 每完成一项就在那里打 ✅ 并附可复现证据；聊天里的结论不算数
- 主路径：文件读取 → 频谱/瀑布 → 标记测量 / 检测列表 → 回放/片段导出
- 目标平台：Windows 10/11 x64 首发；Ubuntu 22.04+ 同步
- 技术栈：C++20、Qt 6.8.3（`C:/Qt/6.8.3/mingw_64`）、Qt 配套 MinGW 13.1（`C:/Qt/Tools/mingw1310_64`）、CMake、OpenGL 3.3、PocketFFT、nlohmann/json

## 已实现（可跑、可测）

```text
src/core/SampleFormat.{hpp,cpp}     样点类型矩阵（ci8…cf64、ri…rf64、WAV RI24）、归一化、SigMF datatype 映射
src/core/SampleDecoder.{hpp,cpp}    字节流 → 归一化 float；小端/大端、交错/planar、stride、多通道选路
src/io/WavReader.{hpp,cpp}          RIFF 解析：PCM 8/16/24/32、float 32/64、extensible
src/io/SigMfMeta.{hpp,cpp}          .sigmf-meta 解析（nlohmann/json）：datatype/rate/center/hw/gain/captures
src/io/FlatFileSource.{hpp,cpp}     只读头 + 算术 seek + 分块读；自动识别 wav / sigmf-meta / sigmf-data
tools/inspect.cpp                   CLI 检查器：元数据 + 统计（峰值/RMS/DC/削波）+ ASCII 包络预览
src/core/RowPyramid.{hpp,cpp}        CPU 侧行金字塔（7 层，1/2/4/…/64 行合一），无 GL 依赖，可单测
src/render/WaterfallRenderer.{hpp,cpp}  瀑布渲染器：R8 纹理数组 + GPU LUT + PBO/fence + 选层（spike 与正式 App 共用）
tools/bench_seek.cpp                M0-5 大文件读取/seek 压测（对照首帧 <3 s、seek <1 s 预算给 PASS/FAIL）
tools/gen_big_file.py               生成定长全 0 大文件，让 10 GB 压测可复现而不入库大文件
spike/gl_exit.cpp                   M0-7/M0-8 探针：完整生命周期 + readback + PNG，ctest 常驻回归
src/dsp/SpectrumAnalyzer.{hpp,cpp}  一行瀑布的完整链路：加窗 → FFT → 按列取最大 → dBFS → 自动量程 → uint8，无 GL/Qt 依赖
src/dsp/DspWorker.{hpp,cpp}         DSP 线程：读样本 + FFT 全在这里跑，行节拍自驱；输出「最新帧（latest-wins）+ 有界行队列」，UI 只取结果
src/dsp/FrameSnapshot.hpp          帧/行的跨线程载荷（列 dB、每列功率、量程、峰值列、行号）：只带数据，不带算法
src/dsp/Decimator.hpp              多相抽取（header-only）：15 抽头半带 Blackman sinc，偶数抽头正落零点 → 非零系数减半；inputFor() 给出「一帧要多少原始样本」
src/io/SampleReader.hpp            样本源接口：文件源与声卡源共用（streaming/seekable/availableSamples 决定 worker 走哪条分支）
src/io/AudioRing.hpp               声卡 → DSP 的 2 s 单声道环形缓冲：写满覆盖最旧，丢样本数 = 写入总量 − 容量
src/io/AudioSource.{hpp,cpp}       声卡采集：winmm waveIn（系统自带，不引 QtMultimedia/ffmpeg），枚举设备、16-bit PCM、失败退 44.1k/双声道下混
src/dsp/TraceBank.{hpp,cpp}         迹线保活：最大/最小保持在 dB 域，平均在功率域（α 可调），列数变化自动重建
src/core/ViewRange.hpp              可见频率范围（归一化列）+ zoomed/panned/minSpanForBins，纯 header、无 Qt 依赖，两视图共用
src/core/FreqAxis.hpp               唯一的「归一化 t ↔ 频率」换算（复信号 DC 居中、实信号自 0 起），频谱/瀑布/CSV 共用
src/core/MarkerModel.hpp            M1/M2 标记模型：只存归一化 t（换文件、换缩放都不失效），含 Δ、下一个空位与频段宽度
src/dsp/Detector.{hpp,cpp}          阈值检测：连续列成段 + 跨帧按频率合并（同频粘住、超上限淘汰最弱）
src/dsp/Detector.cpp                另有 writeDetectionRows()：检测表 → CSV 行，UI 导出与全文件扫描共用一份格式化
src/ui/Theme.{hpp,cpp}              文档 3.3.1 色板：深/浅两套运行时取值 + 绘图区左右内边距（频谱与瀑布共用，保证频率轴对齐）
src/ui/SpectrumView.{hpp,cpp}       频谱视图：网格/渐变填充/四条迹线/噪声底/峰值读数卡/十字游标/联动竖线/M1/M2 标记与 Δ 盒 + 拖动/滚轮缩放、中键平移（QPainter，1.6 ms 每帧）
src/ui/WaterfallView.{hpp,cpp}      瀑布控件（GL 后端）：上下文生命周期、行推送、真实换帧计数、滚轮回看、拖动缩放/平移、色条、行高缩放、游标读卡叠层、带水印的 PNG 导出
src/ui/WaterfallApi.hpp           瀑布后端接口：Config + 31 个纯虚方法 + 5 个 std::function 回调（无 QObject：GL 版已是 QOpenGLWidget 子类）
src/ui/SoftwareWaterfallView.{hpp,cpp} 瀑布控件（QPainter 后端，无 GPU）：环形 uint8 缓冲 + Indexed8 QImage + 同一组 LUT，行/列合并平均，手势与叠层全自绘
src/ui/ScopeWindow.{hpp,cpp}        主窗口：顶栏/左栏/中央三块/右栏/状态栏，播放链路与全部读数，标记区，PNG/CSV 导出，拖入打开、最近文件、面板显隐与布局持久化
src/dsp/FileScanner.{hpp,cpp}        全文件扫描（命令行 --scan 与 UI 后台扫描共用；进度回调可按行取消）
src/core/FileProbe.{hpp,cpp}        导入检查的探针（无 Qt：格式/样本/时长/中心 + 前 8192 样本统计 + 前 1024 样本 I/Q + 告警；含魔数嗅探）
src/ui/IqPreviewPlot.{hpp,cpp}      自绘 I/Q 时域双线与复平面散点（导入检查用）
src/ui/FileInspectDialog.{hpp,cpp}  导入检查对话框：波形 + 统计 + 17 种类型下拉 + 结论配色
src/app/main.cpp                    SpectraScope.exe 入口（<file>、--audio/--audio-rate/--list-audio、--selftest、--shot/--shot-window/--shot-after、--export-csv/detections/clip、--scan、--scan-ui、--save-project/--project、--row-height、--above-noise、--check-layout、--hide-pane/--pane-sizes、--goto、--help-overlay、--stall-ui、--dump-state、--col-drag/--col-move、--wf-history/--wf-trim、--play-seconds/--replay/--fft/--seek、--rate/--center（手填 MHz）、--inspect/--inspect-ui/--inspect-shot/--inspect-scatter/--inspect-rate/--inspect-center、--no-gpu/--gpu（强制软件渲染 / 强制用显卡）、--gpu-info（不打窗口，只打印这台机器的 GL 能力与 nvidia-smi 的设备表/TCC）、--jobs N（批量扫描并发数）、--log-dir/--log-level（日志落点/级别）、--version、--crash-probe 1|2（崩溃取证自测））
tools/soak.ps1                      长跑观测：启进程跑 N 秒，每 15 s 记工作集/私有/句柄/线程/CPU 到 CSV
tools/gen_rate_probe.py              生成高采样率探针 SigMF（验 hop 与 FFT 上限的覆盖关系）
tools/shot_window.ps1               抓本进程窗口截图（PrintWindow，不用全屏 CopyFromScreen）
tools/probe_lookback.ps1            投递真实滚轮/双击验证历史回看，出两张证据图
tools/probe_zoom.ps1                 投递真实拖动/中键/双击/滚轮验证频率缩放与平移，出四张证据图
tools/probe_cursor.ps1               投递真实鼠标移动验证跨视图十字联动，出两张证据图
tools/probe_marker.ps1               投递真实单击/拖动/右键验证 M1/M2 标记，出三张证据图
tools/probe_band.ps1                 keybd_event 按住 Shift + 拖动，验证频段标记与带宽读数
tools/probe_time.ps1                 右键挑行验证时间游标与频谱历史迹线（含拖动）
tools/probe_keys.ps1                 检测表单击跳转 / Alt+→ 逐 bin 平移 / 空格暂停
tests/test_all.cpp                  **740 余项断言（742/744，随样本时序浮动）**：归一化、大小端、planar、stride、双声道、24bit、WAV、seek、SigMF、行金字塔、频谱分析 + 黄金向量（dBFS 标定/列号/实单边谱 +6 dB/双音/半 bin）、迹线、视图范围、频率映射、标记模型（含频段宽度）、检测、**DSP 线程（节奏/暂停/循环/seek/到期/有界队列/帧镜像同口径）**、**声卡环形缓冲与实时流**、**多相抽取（直通延迟/2× RMS/带外抑制/DC 增益/inputFor 边界）**
spike/fft_bench.cpp                 M0-1 DSP 预算实测
spike/decode_bench.cpp              解码吞吐实测
spike/qt_smoke.cpp                  M0-2 Qt/OpenGL 探针（GL 版本、纹理数组层数）
spike/waterfall_ring.cpp            M0-4/M0-6 验收壳：造数据、驱动 WaterfallRenderer、出判定与截图
build/app_window.png               M1 主界面（PrintWindow 抓取本进程窗口）
```

## 跑起来（M1 第一个可运行版本）

```powershell
# 先把 Qt 与配套 MinGW 放进 PATH，否则缺 DLL
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH

.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta   # 打开并开始播放
.\build\SpectraScope.exe                                    # 空窗口，用「打开文件」选

# 无交互自检：跑 8 s、出图、按判定退出（ctest 里就是这条）
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --selftest 8 --shot build\app_selftest.png
```

2026-12-06 实测：

```
行速率   : 60.0 行/s（目标 60，定时器 64.3 拍/s）
写入行数 : 465（headRow=479）
瀑布选层 : L0，可见跨度 8.0 s
自动量程 : -60.6 … -42.8 dB，噪声底 -58.0 dB
峰值     : -36.9 dBFS @ 1.626437 GHz
频谱重绘 : 465 帧，平均 1.57 ms/帧
判定     : PASS
```

窗口现在是「顶栏 + 左栏文件源 + 中央上半区频谱 / 下半区瀑布 + 右栏测量与迹线开关 + 状态栏」六段式，每个数字都是真算的：采样率/FFT/RBW 来自文件元数据与 FFT 参数，峰值/噪声底/SNR 来自 `SpectrumAnalyzer`，fps 来自 `QOpenGLWidget::frameSwapped`（不是重绘次数），显存与选层来自渲染器。

中央上下分栏之间是 `QSplitter`，可以拖着改比例；两图左右内边距由 `Theme.hpp` 的 `kPlotInsetLeft/Right` 统一，同一个频率在频谱和瀑布里落在同一条竖线上。频谱里有当前迹线（青）、最大保持（蓝灰）、最小保持（深青）、平均（琥珀虚线，功率域 α=0.125）、噪声底参考线、峰值读数卡和十字游标读数，右栏可逐条开关、可一键清空保持值。

**操作**（按文档 2.7 / 交互表）：

| 手势 | 位置 | 效果 |
|---|---|---|
| 左键横拖 | 频谱 / 瀑布绘图区 | 频率缩放：向右放大、向左缩小，每 100 px ≈ 2×，锚点是按下处的频率；松手保持 |
| 中键横拖 | 频谱 / 瀑布绘图区 | 频率平移（往右拖看更低频）；`Esc` 撤销本次拖动 |
| 滚轮上/下 | 频谱区 | 以光标为中心缩放，1.25×/格 |
| 双击 | 频谱区 | 复位到全带宽 |
| 滚轮上/下 | 瀑布区 | 时间回看：一格走 1/20 可见跨度，自动暂停，状态栏黄字「历史 −N s」，时间轴左端改成回看时刻 |
| 双击 | 瀑布区 | 回到实时；如果回看前正在播放，会自动接着播 |
| 移动鼠标 | 频谱 / 瀑布 | 十字游标跨视图联动：另一边画同频虚线，瀑布侧同时给频率与该点时间（回看态带负号） |
| 左键单击 | 频谱绘图区 | 落标记（先 M1，再 M2；位移 <4 px 才算单击，拖过就是缩放）；命中已有标记则改为拖动它 |
| 右键单击 | 频谱标记上 | 删除该标记；右栏「清除标记」清空全部 |
| 点击「导出 CSV」 | 顶栏 | 把当前可见区间逐列写成 `frequency_hz,dbfs`，头部 `#` 行带文件/中心频率/采样率/跨度/RBW/列数/标记频率 |
| 调整「阈值高出噪声底」 | 右栏检测区 | 0–40 dB（默认 8），阈值 = 噪声底 + 它；改动即清表重来 |
| 点击「导出检测 CSV」 | 右栏检测区 | 导出现在这张检测表（峰值频率/带宽/峰值/SNR/首末时刻/次数） |
| 调节「行高」「色条」 | 右栏瀑布区 | 行高 0 = 铺满整段历史，>0 = 每行多少像素（时间轴跨度随之变）；色条用当前自动量程标 dBFS |
| `F11` / 点「全屏」 | 任意位置 | 全屏切换；全屏下 `Esc` 退出（其它时候 `Esc` 仍归视图的「撤销本次缩放」） |
| 点「隐藏 / 显示右栏」 | 顶栏 | 手动折叠右栏；窗口宽 <1340 px 会自动收起、>1420 px 自动展开 |
| 点击「暂停」 | 顶栏 | 在历史里按播放会先跳回实时，否则新行进来视野不动，看着像卡住 |
| 右键单击 / 拖动 | 瀑布区 | 时间游标：挑一行看它当时的谱；频谱把那一帧画成琥珀虚线并标「历史 −N s」，自动暂停（不停住的话"秒数"会一直变）；`Esc` 清除 |
| `Shift`+拖动标记 | 频谱标记上 | 把 M1/M2 从"一条线"拉成"频段框"（以中心对称展开），标签与右栏直接给带宽 |
| 单击检测表某行 | 信号列表（中央第三块） | 频谱/瀑布跳到该信号（4 倍带宽定视野），并高亮该行 |
| 单击检测表表头 | 信号列表 | 三态排序：最近命中优先 → 该列降序 → 升序（排序在数据层做，不是排字符串） |
| 右键检测表某行 | 信号列表 | 缩放到该信号 / 设为 M1 / 设为 M2 / 复制频率 / 复制整行（TSV）/ 隐藏信号列表 |
| 拖分隔条 | 中央三块之间 | 每块高度随便调，实时跟手；高度写进工程与 QSettings |
| 右键面板 / 顶栏「视图」/ `1` `2` `3` | 中央任意一块 | 隐藏或显示该块；三块不许全藏（最后一块会拒绝并提示） |
| 拖入文件 | 窗口任意位置 | 直接打开并播放；多文件只认第一个（会说一声）；后缀不认识不接 |
| 工程菜单 → 最近打开 | 顶栏 | 最近 8 个文件，丢失的置灰，可一键清空 |
| `Ctrl+G` | 任意位置 | 跳到某个绝对频率（`1626.271M` / `1.626271G` / `1626271000` 都认）；全带宽时会顺带缩到 1/4 带宽 |
| `F1` | 任意位置 | 速查浮层：所有键位与鼠标手势，任意键关闭 |
| `Space` | 任意位置 | 播放/暂停（走 `qApp` 事件过滤器，焦点在按钮/表格上也生效） || `Alt+←` / `Alt+→` | 任意位置 | 平移一个 FFT bin（32768 点时 61 Hz），用于把峰对准网格 |
| 工程菜单 → 导出片段 | 顶栏 | 把播放头往前 2 s 的原始字节导出成 `.sigmf-data` + `.sigmf-meta` |
| 工程菜单 → 监视目录 | 顶栏 | 勾上以后盯这个目录：2 s 轮询一次，冒出新文件就自动打开并播放（只认勾上之后新出现的，多个同时到只开最新的） |
| 工程菜单 → 保存/打开工程 | 顶栏 | 把「看什么、怎么看」存成 JSON：文件、FFT/列数、范围、标记（含宽度）、阈值、行高、三栏布局、窗口尺寸 |
| 调「速度」 | 左栏播放区 | 0.25×–4.00×：只改每秒出多少行，文件时间不变；瀑布水印的「行/s」跟着变成真实吞吐 |
| 点「设入点 / 设出点 / 清除」 | 左栏播放区 | 设了入出点后只在这一段里走，越界按「循环」勾选决定绕回入点还是停 |

缩放上下限写死在 `src/core/ViewRange.hpp` 与单测里：最小 = 16 bin（32768 点 FFT 时 ≈ 977 Hz @ 2 MS/s），最大 = 采样带宽；撞到边界就停住，不会出现"1 bin 铺满屏"的假精度。状态栏「频率跨度」同时给出实际跨度与放大倍数（如 `659.784 kHz ×3.0`），全带宽时显示「全带宽」。

回看行为可以用脚本复现（投递真实 `WM_MOUSEWHEEL` 与双击，不用手点）：`pwsh tools/probe_lookback.ps1`，产出 `build/app_lookback.png`（历史态）与 `build/app_live.png`（回实时）。

缩放/平移同理：`pwsh tools/probe_zoom.ps1` 向窗口投递真实的按下-移动-抬起序列，产出 `build/app_zoom.png`（拖动 ×3）、`app_zoom_pan.png`（中键平移，刻度整体右移）、`app_zoom_reset.png`（双击回「全带宽」）、`app_wheel.png`（滚轮 ×2）。

游标与标记也有探针：`pwsh tools/probe_cursor.ps1` 出 `build/app_cursor_wf.png`（瀑布悬停：白十字 + 「1.626 GHz −3.90 s」读数卡，频谱同列灰竖线 + 顶部频率标签）与 `app_cursor_spec.png`；`pwsh tools/probe_marker.ps1` 出 `app_markers.png`（M1/M2 与 Δ）、`app_markers_drag.png`（拖 M2，Δ 跟着变而量程不变）、`app_markers_del.png`（右键删 M2）；`pwsh tools/probe_band.ps1` 出 `app_band.png`（Shift+拖出频段框、标签带带宽）与 `app_band_panel.png`（右栏带宽读数）；`pwsh tools/probe_time.ps1` 出 `app_timecursor.png`（右键挑行 + 频谱历史迹线）与 `app_timecursor_drag.png`（往下拖，时间更早）；`pwsh tools/probe_keys.ps1` 出 `app_det_jump.png`（点检测行跳转）、`app_alt_pan.png`（Alt+→ ×20 平移 1.2 kHz）、`app_space.png`（空格暂停）。

探针的三条铁律：Windows 上 Qt 只把 `WM_LBUTTONDBLCLK` 当双击，两击间隔必须 >750 ms，否则会被合成双击并撤掉刚落下的标记；**鼠标消息里的修饰键读的是真实键盘状态**，`PostMessage` 的 lParam 带不上 Shift，要用 `keybd_event` 真按下去；键消息用 `SendMessage`（`PostMessage` 会被 Qt 的激活态判断吃掉，实测窗口明明在前台也不响应）。

CSV 导出用命令行就能复核（与菜单同一条写盘路径）：

```powershell
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --export-csv build\spectrum_demo.csv
# CSV: 2048 行 → build\spectrum_demo.csv   然后 ctest -R csv_export 做常驻回归
```

## 先诊断：这台机器到底能不能用显卡

换机器（尤其是 Tesla K80 这类计算卡、远程桌面、虚拟机）时先跑这一条，比猜快：

```powershell
.\SpectraScope.exe --gpu-info
```

打印 `Qt 上下文 3.3 profile=core` / `GL_RENDERER` / 纹理数组层数上限，再带出 `nvidia-smi` 的 Display Mode，最后给一句结论（「显卡模式可用」或「只能用软件后端」）。本机（RTX 4070）实测输出：

```
Qt 上下文        : 3.3 profile=core
GL_RENDERER      : NVIDIA GeForce RTX 4070/PCIe/SSE2
纹理数组层数上限 : 2048（瀑布要 22 层）
结论             : 显卡模式可用（NVIDIA GeForce RTX 4070/PCIe/SSE2）→ 不加 --no-gpu 就走 GL 后端
```

加了 `--no-gpu` 再跑一次，看到的就是软件后端眼里的世界（本机是 `Gallium 0.4 on llvmpipe ... 3.0 profile=none` → 结论「只能用软件后端」）。

## 多核 / 多卡：批量扫描怎么并行

界面的瀑布是单窗口单 GL 上下文，**多卡渲染没有意义**（也没有跨适配器 present 的路）。多卡机器上，界面要么用一块卡、要么走软件后端；真正能吃掉多张卡的是**不建窗口的批量扫描**。

```powershell
# 12 = nvidia-smi 列出的设备数（K80 是双芯卡，一张卡占两个设备号）
.\SpectraScope.exe --scan-batch D:\data\2026-12 --jobs 12 --scan D:\out\scan.csv
```

`--jobs N` 是进程内 N 线程、每个文件一份报告、最后按文件名顺序合并 CSV —— 并发只影响墙钟，不影响结果字节序（实测 jobs=1 与 jobs=4 除 `elapsed_ms` 列外逐行一致，`ctest -R scan_jobs` 锁住这条）。

**先量 IO，再谈 CUDA**：cf32 每行要读 hop×8 B，20 MS/s 数据在 60 行/s 下就是 160 MB/s/流；12 个流并发约 2 GB/s 持续读，单盘 NVMe 喂不饱 6 张 K80。跑一次 `--jobs 12` 看墙钟，再用任务管理器的磁盘队列深度确认瓶颈在哪，再决定要不要做 CUDA 版（见设计文档 4.6.7）。

## 没有 GPU 也能跑（v4.1 软件渲染）

远程桌面、虚拟机、只装基础显示驱动的机器常常给不出 OpenGL 3.3，瀑布会黑掉并打印 `FATAL: WaterfallView 无法初始化 GL 3.3 core（当前上下文 3.0，profile=0）`。v4.1 起了第二条完整的瀑布后端：

- `src/ui/WaterfallApi.hpp` 是后端契约（`Config` + 31 个纯虚 + 5 个回调）。`WaterfallView`（GL，纹理环 + GPU LUT）与 `SoftwareWaterfallView`（QPainter，环形 `uint8` + `QImage::Format_Indexed8` + 自建 LUT）都实现它，`ScopeWindow` 只认 `WaterfallApi* wf_`——**上层调用一字未改**。
- 软件版的合并口径与 GL 版对齐：每输出像素最多合并 4 行，覆盖完整时取平均（相当于 GL 的金字塔平均），行更密时取最大；列压缩同样取平均（相当于 GL 的线性过滤）。同一份数据两版颜色一致，因为色表用的是同一组 5 个停靠点。
- 三层开关：`--no-gpu` / `--gpu`、菜单 **视图 → 软件渲染（无 GPU，重启生效）**（QSettings `ui/softwareGl`）、以及 GL 初始化失败后 **3.5 秒自动记住并带 `--no-gpu` 重启一次**。

```powershell
# 软件渲染自检：61.5 行/s、丢行 0、频谱 1.17 ms/帧、判定 PASS
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --no-gpu --selftest 2      # ctest -R soft_render

# 模拟「这台机器拿不到 GL 3.3」：先 FATAL → 写 ui/softwareGl → 自动重启 → 软件后端出图
$env:QT_OPENGL = "software"
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --settings build\ctest_settings_gl --shot-window build\v41_fallback.png --shot-after 7000

# 两后端同屏对照（同一份 6 s 合成样本）
python tools\gen_iridium.py -o build\iridium_6s.sigmf-data --seconds 6 --seed 777
.\build\SpectraScope.exe build\iridium_6s.sigmf-meta --gpu    --shot-window build\v41_gl6s.png    --shot-after 2500
.\build\SpectraScope.exe build\iridium_6s.sigmf-meta --no-gpu --shot-window build\v41_soft6s2.png --shot-after 2500
```

**为什么不用 Qt 自带的 `opengl32sw.dll` 兜底**：那份 Mesa 太老（`Gallium 0.4 on llvmpipe (LLVM 3.6)`），要 3.3 core 只给回 `3.0 / NoProfile`，`initializeOpenGLFunctions()` 必然失败（日志在 `build/soft_out.txt`）。它在包里仍保留，但只用来让无 GL 的机器能造出上下文、从而走到上面那条自动兜底。

**唯一的降级点**：软件版没有行金字塔，600 s 全视图这种极端压缩下窄带突发不如显卡模式锐利。软件模式下建议刷新率 10–20 帧/s、瀑布历史 ≤60 s（文档 4.6.6 与 9.6 有取舍数字）。

## 日志（出问题先看这里）

程序默认就落盘日志，不用加任何参数：

```
%LOCALAPPDATA%\SpectraScope\logs\SpectraScope-20261207.log
```

- 每次启动的头两行是「版本 / 后端 / Qt / 系统」和「完整命令行」——排查时先看这两行，能确认是在什么环境、用什么参数跑的。
- 之后逐条记：打开的文件（采样率、中心频率、样本数、时长）、批量扫描汇总、以及所有错误（打开失败、扫描失败、GL 起不来自动切软件渲染）。
- 崩了会留现场：`[E] 未处理异常 code=0xC0000005 addr=0x7ff78ca07044 module=D:\...\SpectraScope.exe`；未捕获异常则是 `[E] terminate` + 异常文本。每行写完就 flush，崩在下一毫秒也不丢。
- 单文件超过 8 MB 滚成 `.1`（只留一代），启动时清掉 14 天前的日志。

```powershell
.\SpectraScope.exe --log-dir D:\logs      # 换个目录（默认在 %LOCALAPPDATA%）
.\SpectraScope.exe --log-level debug      # 调试级也写下来（默认 info）
.\SpectraScope.exe --version              # 只打印版本，不建目录、不开窗
```

界面里也找得到：**视图 → 日志与版本…**，里面显示当前日志路径，按钮可直接打开所在文件夹。
要报问题，把这个 `.log` 发过来比截图有用。

## 跑不了界面？用无 Qt 的扫描 CLI（v4.3）

界面版依赖 Qt 6.8，而 `Qt6Core.dll` 用了 Windows 10 才有的 API。在 **Server 2012 R2 / 2008 R2 / Win7/8.1**
上双击会直接弹：

```
无法定位程序输入点 SetThreadDescription 于动态链接库 Qt6Core.dll 上
```

这不是打包缺 DLL，是系统版本不够——换插件、换 `opengl32sw.dll`、补 VC 运行库都没用。
那类机器（包括多卡 GPU 服务器）通常只需要批量扫描，所以单独出一个 CLI：

```powershell
.\SpectraScopeScan.exe --scan-batch D:\data\2026-12 --scan D:\out\scan.csv --jobs 12
```

- **单文件 3.4 MB，全静态**：`objdump -p` 看导入表只有 `KERNEL32.dll` 与 `msvcrt.dll`，
  没有 Qt、没有 MinGW 运行时，拷过去就能跑。
- 扫描口径与界面版 `--scan-batch` **完全一致**（同一份 `FileScanner`、同一个 CSV 头）。实测同一批
  3 个文件，两边 **10 行逐行相同**（除 `elapsed_ms`）。
- `--jobs N` 是唯一并发旋钮，几张卡/多少个核都靠它。
- 退出码：0 = 有检出，3 = 扫完没检出或写不出，2 = 参数/目录错。
- 日志同样落 `%LOCALAPPDATA%\SpectraScope\logs`，`--log-dir` 可改。

界面版的最低系统：**Windows 10 1809 / Server 2019 以上**（Qt 6.8 的硬要求）。

## 播放控制（变速 / 入出点）

左栏「播放」区：速度 0.25×–4.00×、设入点 / 设出点 / 清除、循环勾选，下面是 `入 1.00 s → 出 3.00 s` 的文本。

变速的语义要说清楚：**只改"每秒出多少行"，每行仍推进 `hop` 个样本**，所以文件时间尺度、时间轴刻度、跨度都不变，只有吞吐与截图水印的「行/s」变。实测 `--speed 2` 时 120.0 行/s（目标 60×2）、581 行。

```powershell
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --speed 2 --in 1 --out 3 --selftest 5
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --speed 0.5   # 半速慢看
```

`build/app_playback.png` 是整窗证据：速度 2.00×、入 1.00 s → 出 3.00 s、位置 2.87 s（被出点挡住没跑到 5 s）。

## raw 文件的试读统计

没有元数据的 `.raw/.bin` 会先按 ci16 猜，猜完立刻**试读前 8192 个样本**，在文件卡上给四个数：

```
raw 文件按 ci16 猜测解析，请在文档第 2.3 节口径下核对；试读 16384 样本：
峰值 -10.5 dBFS / RMS -16.5 dBFS / 直流 0.0000 / 削波 0.0%
```

判读方法只有一条：**RMS 贴 0 dBFS 说明把整数当 float 读了，RMS 近 −∞ 说明反过来**；直流与削波用来判有符号/无符号和饱和。见 `build/app_raw.png`。

## M2 已开工：OBW 99% / 信道功率 / 高采样率

右栏「测量（本帧）」新增两行：

- **占用带宽 OBW 99%**：在**当前可见列**里找"包含 99% 总功率的最短连续列区间"（双指针 O(n)），乘列宽得 Hz。注意它把宽带噪声也算进功率，所以信噪比低时读数会趋近满带宽——这是定义本来的样子，不是 bug（铱星样本全带宽下 1.973 MHz）。
- **信道功率（M1→M2）**：两个标记都落下就取 M1→M2 之间的积分功率；只拉了 M1 的频段宽度就取那条带子。每列功率按 ENBW 归一，所以"整段选满"等于信号总功率：0 dBFS 复正弦读 0.0 dBFS。

右栏还有一块**「统计（最近 60 帧）」**（`src/dsp/FrameStats.hpp`）：峰值均值（功率域）、最大/最小、波动（max−min）、超阈占空比（噪声底 + N，与检测表同口径）。看突发信号"有多常驻"比看单帧读数直观：铱星样本上读数 −42.4 dBFS 均值 / −34.8 与 −51.3 极值 / 16.5 dB 波动 / 63% 占空比（`build/app_stats.png`）。

两项都由 `testOccupiedBandwidth` 用手算值钉住（满量程单音 OBW=1 列 / 信道功率 0.0 dBFS、双音相距 4 列不能只报一个峰、平坦噪声趋近全区、全零输入报「—」）。

**FFT 上限从 32768 抬到 262144**：10 MS/s 时 hop = 166667，原来只能覆盖 20%（行间漏 4/5 样本），现在一帧盖满，实测 60.1 行/s、欠账 0.06 行、0.78 ms/帧。

**20 MS/s 走多相抽取**（v3.3）：hop 333333 超上限，worker 内部先 2× 半带抽取到 10 MS/s，hopEff = 166666，FFT 取 196608（2048×96，只含 2/3 因子——167936 含 41 会走 Bluestein，反而更慢），覆盖 100%，代价是可见带宽 ±5 MHz，文件卡黄字明示。实测 20 s：59.9 行/s、单行 8.48 ms、丢行 0、PASS（`build/app_20msps_win.png`）。

**浅色主题**（v3.4）：色板从 constexpr 常量改成运行时两套（`src/ui/Theme.cpp` 的 `kDark/kLight`），取色一律走 `theme::bgBase()/textPrimary()/accent()`——只在 paint / setStyleSheet 时取，不缓存进成员。零散控件用 `styleWidget(w, 模板, {&角色函数})` 注册（模板里 `%1..%n` 存的是函数指针而不是色值），切主题时 `applyTheme()` 把调色板、主 QSS、注册表、自绘控件一次刷完，不会残留旧色。入口：「视图 → 浅色主题」+ `--theme light`，QSettings `ui/theme` 记住。两处坑：`QPalette` 默认构造是全黑（未覆盖 role 会让 spinbox 变黑块，要从 `style()->standardPalette()` 起步）；QSS 给 `QSpinBox::up-button` 设 background 会顶掉 native 箭头。证据：`build/app_light.png`、`build/app_theme_dark.png`。

顺带修掉一个只在长跑里现形的节拍问题：Windows 的 `wait_until` 精度 1 ms，16.67 ms 每拍都被等成 17 ms，长跑恒等于 58.8 行/s；worker 里 `timeBeginPeriod(1)` 并把下一拍提前 0.4 ms 抵消取整损失，现在 10/20 MS/s 与声卡都在 59.9–61.5 之间。

```powershell
python tools\gen_rate_probe.py --rate 10e6 --seconds 2 --out build\hi10m
.\build\SpectraScope.exe build\hi10m.sigmf-meta --selftest 5 --shot build\app_10msps.png
```

## raw 边车（同名 .json）与 raw 切片

没有元数据的 `.raw/.bin` 现在先找**同名边车**：`a.raw` → 先试 `a.raw.json`，再试 `a.json`。字段与文档 8.2 一致：

```json
{ "sample_format": "cf32", "sample_rate": 2000000, "center_frequency": 1626270833,
  "is_complex": true, "endianness": "le", "offset": 0, "stride": 1,
  "channels": 1, "channel": 0, "planar": false, "description": "..." }
```

找到就完全按它走，文件卡写明「按边车 clip_raw.raw.json 解析（cf32），不用再猜样点类型」；边车自相矛盾（`ri16` + `is_complex:true`）、类型不认识、通道越界都会被拒并说明原因，不会静默退回 ci16。

**导出 raw 切片时会顺手写边车**，所以"导出的切片能被自己直接打开"这条闭环成立：

```powershell
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --export-clip build\clip_raw.raw --clip-seconds 1
.\build\SpectraScope.exe build\clip_raw.raw --selftest 2      # 不用 --format，靠边车
ctest --test-dir build -R "clip_raw"
```

## WAV 片段（PCM16，复信号存成 IQ）

`--export-clip xxx.wav` 与「工程 → 导出片段」选 `*.wav` 走同一条路：16 bit PCM，±1.0 映射到 ±32767 并限幅。

- **实信号** → 单声道。
- **复信号** → 双声道 `L=I R=Q`，并在 `LIST/INFO/ICMT` 里写 `SpectraScope IQ …`。自家读回路径见到这个标记才把双声道当 I/Q，**普通立体声录音不受影响**（仍按实信号取 channel 0）。

WAV 不带中心频率：打开后中心读作 0，**偏移与带宽一点都不变**。要绝对频率或比特级无损就导 SigMF / raw。

```powershell
# 2 MS/s、频偏 +100 kHz、−10.6 dBFS 的探针：源读 1.620100 GHz，片段读 100.098 kHz
python tools\gen_rate_probe.py --rate 2e6 --seconds 1 --center 1.62e9 --tone-offset 100e3 --out build\tone100k.ci16
.\build\SpectraScope.exe build\tone100k.ci16.sigmf-meta --export-clip build\tone100k_clip.wav --clip-seconds 0.5
.\build\SpectraScope.exe build\tone100k_clip.wav --selftest 1.5
ctest --test-dir build -R "clip_wav"
```

## 后台全文件扫描（进度可取消）

「工程 → 全文件扫描（后台）…」或 `--scan-ui`：扫描跑在独立线程里（`src/dsp/FileScanner.*`，命令行 `--scan` 共用同一份实现），右栏检测区多一条进度条和「取消扫描」，**不弹模态框**——扫描期间照样能缩放、回看、看实时瀑布。

- 扫完结果“顶班”检测表并注明是全文件结果，单击行仍可跳转；换文件或改阈值自动退回实时检测。
- 取消不是“什么都没了”：已经扫出来的条目照样入表。
- 命令行版每 5 s 打一行进度：

```powershell
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --scan build\scan_demo2.csv
# 扫描: 719 行 / 24000000 样本 / fft 65536 / 1.0 s 用时 1031 ms / 6 条检出
```

## 长跑实测（15 分钟版，为 8 h soak 铺路）

`pwsh -File tools\soak.ps1 -File build\soak60.ci16.sigmf-meta -Seconds 900` 跑 875 s（2 MS/s / 60 s 素材循环回放）：

| 项 | 读数 |
| --- | --- |
| 行速率 | 59.99 行/s（目标 60），欠账 0.60 行 |
| 写入行数 | 52516 行（历史 600 s 被 60 s 素材绕满多圈） |
| 频谱重绘 | 52513 帧，平均 0.79 ms/帧 |
| 工作集 | 215 → 180 MB，线性斜率 −1.5 MB/min（无泄漏） |
| 句柄 | 961–973，无单调增长 |
| 读数一致性 | 峰值全程 −10.5 dBFS @ 1.620250 GHz 不漂 |

原始采样在 `build/soak.csv`，结束截图 `build/soak_end.png`。

## 批量扫描（一个目录一份表）

```powershell
.\build\SpectraScope.exe --scan-batch testdata --scan build\batch_demo.csv
# 批量扫描: 3 个文件（2 个有检出）/ 9 条 → build\batch_demo.csv
```

每行带 `file` 列，一个信号的多个检出挨在一起；**空检出也留一行**（`rows,samples,…,frames=0`）——“扫了但没东西”本身就是结论。`ctest -R scan_batch` 常驻。

## 工程、片段与全文件扫描

三条都是"不点鼠标也能复核"的命令行路径，与菜单共用同一段代码：

```powershell
# 工程：存一份 → 手改 → 载回来（JSON 里 view/markers/row_height 都是归一化量）
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --save-project build\demo.spectrascope.json
.\build\SpectraScope.exe --project build\demo_edit.spectrascope.json

# 片段：播放头往前 2 s 的原始字节 → .sigmf-data + .sigmf-meta（不转采样率、不重排）
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --export-clip build\clip_demo.sigmf-meta --clip-seconds 2
.\build\SpectraScope.exe build\clip_demo.sigmf-meta --selftest 2          # 片段能被自己当普通文件打开

# 全文件扫描：不建窗，按 60 行/s 的行距把整份文件喂给 Detector
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --scan build\scan_demo.csv --above-noise 8
```

12 s 铱星样本的实测：扫描 720 行 / 24,000,000 样本 / 0.44 s，出 7 条（4 条常驻信道 + 3 条弱突发），片段 2 s = 32,000,000 B。`ctest -R "project|clip|full_scan"` 常驻回归。

工程只存"看什么、怎么看"，不存数据：文件路径、FFT/列数/行速率、可见范围、标记（含频段宽度）、检测阈值、行高、窗口尺寸。载入时先校验 `app` 字段与文件是否存在，再 `openFile`，然后逐项套用——坏工程不会把界面弄成半截状态。

## 检测（阈值线 + 检测表）

阈值是「噪声底 + N dB」而不是绝对值：噪声底本身在变，写死 −50 dBFS 换个文件就失效。右栏「检测」区可调 N（默认 8 dB，改动即清表重来，避免新旧口径混在一张表里）。

一帧里连续超阈值的列算一段（允许单列凹口，至少 2 列），段内取峰值列；跨帧按频率重叠合并，**同一频率后面再出现也并回同一条**——铱星同一个信道会反复突发，不粘频率的话 8 秒就能刷出几十行一模一样的频率。表上限 64 条，超了淘汰最弱的，而不是最旧的（噪声毛刺是源源不断的，按时间淘汰会把真信号挤出去）。

![](build/app_detect.png)

实测 8 秒铱星数据出 6 条，前四条正是 Ring Alert ch7（DC）、Primary ch11（+58%）和两条较弱的双工信道；主信道 −33.4 dBFS @ 1.626437 GHz、带宽 36.1 kHz、命中 111 帧。

```powershell
pwsh tools/shot_window.ps1 -Exe build/SpectraScope.exe -Args @("testdata/iridium_demo.sigmf-meta") -Out build/app_detect.png -WaitMs 9000
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --export-detections build\detections_demo.csv
ctest --test-dir build -R detect_export
```

频谱有意用 `QWidget + QPainter` 而不是 GL（文档 9.6 已登记偏差）：2048 列先降到 1 像素一个点再画，实测 1.67 ms/帧。**改画笔宽度前务必先看这个数字** —— 宽度 >1 会让 raster 引擎走 stroker，同一张图从 0.4 ms 变 100 ms。

## M0-4 / M0-6 瀑布纹理环与行压缩（2026-12-06 复测）

| 项 | 实测 |
|---|---|
| 纹理规格 | 2048 × 4096 × **22 层瓦片**（7 层金字塔拼进一张 `GL_TEXTURE_2D_ARRAY`），R8 = **176.0 MB**（仅 L0 时 72.0 MB） |
| 预填 36000 行（600 s 历史） | **1623 ms**（无金字塔时 411 ms；预填期不设 fence 已省约 390 ms） |
| 持续 60 行/s 写入 | 行上传 P50 ~13 µs / P99 **108.7 µs**（预算 500 µs），稳态平均 1.98 次上传/行 |
| 帧耗时 | P50 0.09 ms / P99 **0.25 ms**（预算 20 ms） |
| PBO 同步等待 | **0 次/秒**（双缓冲 + fence 生效） |
| 实际行速率 | 62.0 行/s（定时器 16 ms，符合预期） |
| 600 s 全历史可见性 | 窄带突发（每 40 行一次）：着色器 8 采样 **17.1%** → 行金字塔 **100.0%**（`--compress-test`，判定 PASS） |

结论：文档 4.6 的「环形纹理 + 8 bit + GPU LUT + 只改 uniform 滚动」方案成立；行压缩上限由 CPU 侧金字塔解决（ADR-005）。

原先登记的两个限制都已关闭：行压缩改由 `src/core/RowPyramid` 承担；`glReadPixels` + QImage→PNG 在统一工具链后完全正常（`gl_exit_probe` 已进 ctest）。

已知代价（文档 9.6 技术债）：预填 1.6 s 会被用户感知；显存 72 → 176 MB；窗口被遮挡时 `update()` 会被合成器跳过，fps 计数需在正式 App 里改用真实 swap 次数。

跑法：

```powershell
./build/waterfall_ring.exe --seconds 8 --shot build/wf_renderer_run.png
./build/waterfall_ring.exe --file testdata/iridium_demo.sigmf-meta --seconds 6
./build/waterfall_ring.exe --compress-test --shot build/wf_renderer_ab.png   # 行压缩 A/B，自动退出
```

第三方：`third_party/pocketfft`（BSD，**2019 C 版双精度**，见其 NOTE.md 待替换）、`third_party/nlohmann`（MIT，json 3.11.3）。

## 用 inspect 验自己的文件

```bash
./build/inspect build/demo.sigmf-meta              # SigMF：自动读 datatype/采样率/中心频率
./build/inspect capture.wav                        # WAV：自动识别位深与声道
./build/inspect dump.bin --format ci16 --rate 10e6 --center 2.45e9
./build/inspect dump.bin --format cf32 --big-endian --stride 2 --channels 2 --channel 1
```

输出包含：样点类型/字节序/采样率/中心频率/样本数/时长、峰值与 RMS（dBFS）、直流偏移、削波占比（>0 会提示"采集可能饱和，谱会失真"）、64 列 ASCII 包络预览。1 MSample 的 ci16 文件全量统计耗时约 66 ms（含进程启动）。

## M0 实测

| 项 | 结果 |
|---|---|
| DSP 整帧（FFT 4096、50% 重叠、2048 列） | P50 30.8 µs / P99 65.7 µs → 10 MS/s 仅需 0.16 核，20 MS/s 0.32 核 |
| 解码吞吐 | ci16 1245、cf32 1595、cf64 1099、ri24 1341 Msample/s（需求 10–20） |
| Qt/OpenGL | GL 3.3.0 core、RTX 4070、`GL_MAX_ARRAY_TEXTURE_LAYERS` 2048（纹理环只需 9 层） |

原按预算推的"10 MS/s 吃单核 73%"已在文档 4.4/6.5 修正为 0.16 核；**CPU 不是瓶颈，磁盘才是**。

## 构建

```bash
./build_and_test.sh          # 配置 + 构建 + ctest，只输出摘要（完整日志在 build/last_build.log）
./build_and_test.sh --bench  # 附带跑 FFT 基准
./run.sh ./build/inspect.exe testdata/iridium_demo.sigmf-meta   # 带正确运行环境跑任意可执行文件
```

## 工具链（硬约束，踩过坑）

**Qt 6.8 的 mingw 包是 msvcrt 运行时，系统里的 WinLibs GCC 是 UCRT——两个堆，混用必崩。**

1. 构建与运行都必须用 Qt 自带的 MinGW 13.1：`C:/Qt/Tools/mingw1310_64`
   （安装：`python -m aqt install-tool windows desktop tools_mingw1310 -O C:/Qt`）
2. `build_and_test.sh` 已强制指定 `CC`/`CXX`，并把工具链指纹写进 `build/.toolchain`，变化时自动清 build
3. 运行时用 `./run.sh <可执行文件>`，它把 MinGW 13.1 的 bin 放在 PATH 最前
4. **Git Bash 里 PATH 必须写 `/c/Qt/...`，写 `C:/Qt/...` 会被静默忽略**，于是退回错误运行时

违反任一条的症状：`QString::toStdString()`、`QByteArray`/`QImage` 析构时 `Invalid address specified to RtlFreeHeap`，或随机段错误。

## 铱星测试数据

公开的真实铱星 IQ 数据集在本机都拿不到（Mendeley 10 KB/s、Zenodo 13 KB/s、sigidwiki 403、archive.org 不通），因此提供两条路：

1. **真实记录器写出的 SigMF**（来自 gr-iridium 的 test-data，内容是 PRBS 而非真实信号，但元数据是真实格式）：
   `testdata/iridium_prbs_test.sigmf-meta`（2 MS/s、1.622 GHz）
2. **结构仿真的铱星数据**：`tools/gen_iridium.py` 生成，参数按公开文献（MDPI Sensors 26(20):6418）：
   TDMA 90 ms 帧、单工时隙 6.5–20.32 ms、25 ksym/s、突发=未调单音+BPSK+QPSK、Ring Alert ch7 与 Primary ch11 信道分配、多普勒 ±300 Hz 漂移。

> **Git 仓库不含 `testdata/iridium_demo.sigmf-data`**（192 MB，超过 GitHub 单文件 100 MB 上限）。
> clone 之后首次跑演示前，先执行下面的 `gen_iridium.py` 生成；仓库已附带 `samples/` 与
> `testdata/iridium_prbs_test.sigmf-*` 两份小样本，可直接用于快速验证。

```bash
python tools/gen_iridium.py --seconds 12        # 192 MB / 12 s / 359 个突发，写入 testdata/
./run.sh ./build/waterfall_ring.exe --seconds 15 --file testdata/iridium_demo.sigmf-meta
```

`build/waterfall_iridium.png` 是渲染结果：中心那条红色断续竖列是 Ring Alert ch7（DC），右侧 58% 处是 Primary Message ch11，另有 3 条更弱的双工信道短突发。**这是合成数据，不能用于结论性的信号分析。**

## M0-5 文件模式瀑布

瀑布 spike 现在能直接吃文件（`--file`），走 解码 → 加窗 → FFT → 按列取最大值 → 纹理 的完整链路：

```
文件模式: testdata/iridium_demo.sigmf-meta | SigMF | fs=2000000 Hz | 样本 24000000 | hop=33333 | FFT=32768（8 bin/列）
自动量程: -61.1 … -51.1 dB（1%/99% 分位 + 200 ms 平滑）
```

## v1.1 相比 v1.0 的变化

- **样点格式矩阵**：raw 支持 `ci8/ci16/ci32`、`cu8/cu16/cu32`、`cf32/cf64` 与实信号 `ri*/ru*/rf32/rf64`；补归一化口径、交错/planar、偏移/步长、参数试读预览与格式自动猜测。
- **拖动缩放**：绘图区左右拖动 = 缩放（右放大、左缩小），平移改到坐标轴刻度区/中键；瀑布只改纹理坐标，不重算历史。
- **迹线保持语义**：最大/最小保持在 seek、暂停、循环时保留，在 FFT/窗/检波/采样率/样点类型变更时清空；补保持时长与一键复位。
- **检测列表**：新增信号特征表，SNR/CNR 与分位数噪声底从 V1 提到 MVP；阈值线可拖动、band marker 带宽框、可导出 CSV。
- **硬件配置**：新增最低/推荐/高负载三档配置与磁盘瓶颈说明（见文档 6.5）。

## 核心指标

| 项目 | 目标 |
|---|---|
| 首帧 | 打开文件到出图 < 3 s（NVMe） |
| 大文件 | 10 GB 级文件不整体载入，任意位置 seek < 1 s |
| 瀑布 | 10 min 历史，2048 列，60 行/s，60 fps |
| 端到端延迟 | 10 MS/s 时 < 100 ms |
| 稳定性 | 连续回放 8 h 无泄漏、无崩溃 |
| MVP 周期 | 2 人约 9–12 周（含评审与缓冲） |
| 硬件 | 最低 4 核 / 8 GB / SATA SSD；推荐 6–8 核 / 16 GB / NVMe |

## 目录

```text
SpectraScope/
├─ CMakeLists.txt              # 构建入口（Qt 6.8.3 + MinGW 13.1）
├─ README.md                   # 本文档
├─ build_and_test.sh           # 一键构建 + 测试
├─ run.sh                      # 运行包装器（固定 Qt/MinGW 运行时 PATH）
├─ .gitignore / .gitattributes # 换行与二进制口径、大文件排除
├─ src/                        # 应用源码：core / dsp / io / render / ui / app
├─ spike/                      # 技术验证：FFT/解码基准、Qt OpenGL 冒烟、瀑布纹理环
├─ tests/                      # 断言测试（样点格式 / WAV / SigMF / 算术 seek）
├─ tools/                      # inspect CLI、数据生成脚本、PowerShell 探测脚本
├─ third_party/                # nlohmann/json、pocketfft（各带许可证）
├─ samples/                    # 随仓库附带的小样本 SigMF（约 3 MB）
├─ testdata/                   # 测试用 SigMF；iridium_demo 大文件需脚本生成
├─ docs/                       # 设计与用户手册（md / docx / pdf）+ assets/
│  └─ 频谱瀑布分析仪-需求与技术设计.md   ← 第 9 章是进度唯一来源
└─ build/                      # 构建产物，本地生成，不入库
```

发布包（`SpectraScope/`、`App.zip`）与 12 GB 的 `build/` 均被 `.gitignore` 排除，
需要分发走 GitHub Release，不要塞进 git 历史。

## 文档

- [PDF 预览版](docs/SpectraScope-频谱瀑布分析仪-需求与技术设计.pdf)
- [Word 可编辑版](docs/SpectraScope-频谱瀑布分析仪-需求与技术设计.docx)
- [Markdown 源文档](docs/频谱瀑布分析仪-需求与技术设计.md)
- **用户手册**：[PDF](docs/SpectraScope-用户手册.pdf) / [Word](docs/SpectraScope-用户手册.docx) / [Markdown](docs/SpectraScope-用户手册.md)（v1.1，17 页 / 8,051 字，17 章 + 5.1「没有 GPU 的机器怎么用」，含「一页纸判读清单」）
- [界面效果图](docs/assets/ui-mockup.png)
- [系统架构图](docs/assets/architecture.png)

## 重新生成

依赖 Python 3、python-docx、Pillow、numpy。设计文档与用户手册共用同一套构建脚本，靠环境变量换输入输出与封面文案（`SS_MD`/`SS_OUT`/`SS_COVER`/`SS_COVER_OUT`/`SS_META`/`SS_KICKER_EN`/`SS_KICKER_CN`/`SS_TAG1..3`/`SS_FOOT`/`SS_RUNNING_HEAD`），不带变量时出的就是设计文档。

```powershell
python build\make_cover.py; python build\make_docx.py      # 设计文档封面 + docx
$env:SS_MD='docs\SpectraScope-用户手册.md'; $env:SS_OUT='docs\SpectraScope-用户手册.docx'
$env:SS_COVER_OUT='docs\assets\cover_manual.png'; $env:SS_COVER='docs\assets\cover_manual.png'
$env:SS_KICKER_CN='用户手册'; $env:SS_RUNNING_HEAD='用户手册'
python build\make_cover.py; python build\make_docx.py      # 用户手册封面 + docx
```

```powershell
# 在项目根目录执行
python build/make_mockup.py
python build/make_cover.py
python build/make_architecture.py
python build/make_docx.py
```

`make_docx.py` 输出 Word 文档；PDF 可通过 Word 或 LibreOffice 转换。脚本使用相对于项目根目录的路径，移动到其他目录后仍可直接运行。

## 打包（免安装）

```powershell
$env:PATH = "C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.8.3\mingw_64\bin;" + $env:PATH
cmake --build build
# 只出一个文件夹，不打压缩包：exe + Qt DLL + 两个样本 + README.txt
$dist = "SpectraScope"
Copy-Item build\SpectraScope.exe $dist -Force
windeployqt --release --no-translations --no-system-d3d-compiler --dir $dist "$dist\SpectraScope.exe"
```

当前产物：`SpectraScope\`（**30 个文件 / 60.7 MB**，含 `SpectraScope.exe` 1,729,505 B、无 Qt 的 `SpectraScopeScan.exe` 3,423,440 B、Qt6 运行库、`samples\` 两个样本、`SpectraScope-用户手册.pdf` 19 页、`README.txt`）。**不再生成 zip**——直接把这个文件夹拷走即可。验证方式是把 Qt 从 `PATH` 里拿掉再跑（注意 `samples\` 在 `SpectraScope\` 里面，所以要先 `cd SpectraScope`）：`cd SpectraScope` → `.\SpectraScope.exe samples\iridium_small.sigmf-meta --gpu --selftest 2` 与 `... --no-gpu --selftest 2`，**两条都 PASS**（61.5 / 61.2 行/s，频谱 1.17 / 1.19 ms 每帧，丢行 0）。扫描 CLI 再补一条：`cd SpectraScope` → `.\SpectraScopeScan.exe --scan-batch samples --jobs 2`（2 文件 / 1 个有检出 / 3 条，退出码 0）。

`opengl32sw.dll`（20.1 MB）**保留在包里但不再承担渲染**：它不是我们的渲染路径，作用只是让「完全没有硬件 GL」的机器也能造出一个上下文，从而走到 4.6.6 的兜底逻辑（打印 FATAL → 记住设置 → 用 `--no-gpu` 重启）。删掉它会让 Qt 在无 GL 时直接报错，反而少一条已实测过的退路。

仓库根也放了一份同名 `samples\`（内容和 `SpectraScope\samples\` 一样，2.8 MB）：文档里所有 `samples\iridium_small.sigmf-meta` 的示例都能从项目根直接跑，不用先 `cd App`。

## 下一步（M2 已收口，下一站 M3）

M0 的验收数据见文档 9.2、M1 的逐项证据见 9.3、M2 的见 9.4（都带可复现命令）。M1 的清单已全部打勾：频率缩放/平移、跨视图游标、M1/M2 与频段标记、频谱/检测 CSV、阈值检测表（含单击跳转、表头排序、表项右键、全文件扫描）、3 dB 带宽/CNR、色条与行高缩放、全屏与窄屏折叠、时间游标、工程保存/载入、片段 SigMF 导出、快捷键、播放变速与入/出点、raw 试读统计；v3.0 又补了中央三栏可拖可藏、拖入打开、最近文件、Ctrl+G 跳频、F1 速查。

M2 五项剩余（浅色主题、检测表扩展列 + 列宽可拖、数据健康卡片、预设、批量编排）已在 v3.6 全部收口；v3.7 又按用户四条反馈补了播放语义、瀑布清空、八列铺满与带内 SNR；v4.0 按用户五条反馈收口"用着别扭"的地方：打开即暂停（`--no-autoplay`）、频率轴改绝对频率、点行打色块 + 双击放大、`Shift` 区间测量、刷新率 5–120 帧/s；v4.1 补上无 GPU 适配（瀑布 QPainter 后端 + 三层开关 + 自动兜底，见下节）。文档 9.1 里 M2 = 100%（22.5 人日）、整体 ≈86%，M3 = 10%（用户手册已出）。取证命令：

```powershell
# v4.0：打开文件停在第一帧（状态 playing=0），绝对频率轴 / 刷新率下拉同屏可见
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --no-autoplay --dump-state 1500   # ctest -R v40_paused
# 点检测表行 → 频谱上打半透明色块（不缩放），截图里能看到「29.3 kHz」标签
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --click-row 0 --fps 20 --shot-window build\v40_fps20.png --shot-after 8000
# 区间测量读数（注意单位是 GHz）
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --measure 1.6258 1.6267 --shot-window build\v40_measure.png --shot-after 6000
```

```powershell
# 检测表八列能左右拖、能搬列序（往表头投真实鼠标事件，不是只看配置）
.\build\SpectraScope.exe --check-layout          # 23 项断言，含 990/990 px 铺满视口
ctest --test-dir build -R "col_drag|col_move"    # 同一条逻辑的常驻回归

# 播放语义：播完停在末尾（之前默认循环，永远到不了末尾）
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --play-seconds 1.6   # 退出码 0 = PASS
# 重播清零：末尾再点播放 → atEnd 1→0，历史与检测表从头
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --replay 1500 --dump-state 2400

# FFT 可配：显式 131072 必须真的用 131072（v3.7 之前被 clamp 在 64k）
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --fft 131072 --dump-state 900
# 进度条跳转：3 s → 6,000,000 样本（2 MS/s），瀑布与检测表从 0 重新累积
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --seek 3 --dump-state 1600

# 瀑布满一屏清空：1 s 历史 → 翻页线 240（翻了 4 次页）；关掉则恒 0
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --wf-history 1 --wf-trim 1 --dump-state 4200
.\build\SpectraScope.exe testdata\iridium_demo.sigmf-meta --wf-history 1 --wf-trim 0 --dump-state 4200

# 预设往返：摆参数 → 存 → 改乱 → 套回 → 比对 → 还原
.\build\SpectraScope.exe --settings build\ctest_settings --preset-selftest

# 数据健康卡片：正常样本（绿）与故意削波样本（红）
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --shot-window build\v36_main.png --shot-after 3000
.\build\SpectraScope.exe build\clip_test.sigmf-meta --shot-window build\health_clip.png --shot-after 3000

# 批量扫描目录（后台排队 + 16 列汇总 CSV）
.\build\SpectraScope.exe --scan-dir-ui build\batch_in --scan-out build\batch_ui.csv

# 导入检查：文本报告（SigMF 走元数据、raw 明说"这是猜的"、图片按魔数拒绝且退出码 2）
.\build\SpectraScope.exe --inspect samples\iridium_small.sigmf-meta
.\build\SpectraScope.exe --inspect build\probe_raw.ci16
.\build\SpectraScope.exe --inspect docs\assets\cover.png        # 期望：这像是 PNG 图片，不像采样数据
# 对话框截图（控件自绘，不截屏）：时域 / I-Q 散点 / 浅色
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --inspect-shot build\v38_inspect.png
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --inspect-shot build\v38_inspect_scatter.png --inspect-scatter
.\build\SpectraScope.exe samples\iridium_small.sigmf-meta --inspect-shot build\v38_inspect_light.png --theme light

# 手填采样率/中心频率（MHz）：raw 没有元数据时唯一的标定入口，填了时长与频率轴立即按它算
.\build\SpectraScope.exe --inspect build\probe_raw.ci16 --inspect-rate 2.4 --inspect-center 433.92
.\build\SpectraScope.exe build\probe_raw.ci16 --inspect-shot build\v39_inspect_params.png --inspect-rate 2.4 --inspect-center 433.92
.\build\SpectraScope.exe build\probe_raw.ci16 --rate 2.4 --center 433.92     # 直接打开也认
```

M3 待办（文档 9.5 技术债里逐条）：B1–B8 基准自动化、许可证核对、WIN32 子系统 + 日志落盘（打包环节；注意 36 项 ctest 靠 stdout 判读，改子系统要先解决这条）。原列的"导入对话框"已在 v3.8 落地（`工程 → 检查文件参数…`，见文档 2.3.5/9.4），v3.9 又补了采样率/中心频率手填，v4.0 补了打开即暂停/绝对频率轴/点行打色块/区间测量/刷新率。

20 MS/s 现在的走法：hop 333333 超 FFT 上限，worker 内部先做 2× 半带多相抽取到 10 MS/s（15 抽头、非零系数只剩一半），hopEff 变 166666，FFT 取 196608（2048×96、只含 2/3 因子），每行覆盖 100%、可见带宽 ±5 MHz 并在文件卡黄字明示。实测 59.9 行/s、单行 8.48 ms、丢行 0（`build/app_20msps_win.png`）。顺带修了行节拍：Windows 的 `wait_until` 精度 1 ms 会把 16.67 ms 等成 17 ms（长跑锁死 58.8 行/s），worker 里 `timeBeginPeriod(1)` + 下一拍提前 0.4 ms 抵消。

`build\big10g.ci16`（10 GB，无同名边车）还占着盘：`--scan` 会明确拒绝它，要不要删需要拍板。

M0-5 的大文件压测 (`./build/bench_seek.exe <file>`) 已有 PASS/FAIL 输出，10 GB 用例可用 `python tools/gen_big_file.py` 重生。

## v2.8 顺手修掉的两个真错误

都是"看起来正常所以一直没人发现"的那类，靠黄金向量（手算得出期望值的正弦）才暴露：

1. **实信号单边谱少乘了 2**。文档 1.4 写的是「除 DC 与 Nyquist 外幅度乘 2」，代码没做，于是同一条正弦用复信号读 0 dBFS、用实 WAV 读 −6 dBFS。现在 `testGoldenVectors` 用满量程实正弦钉住 0.00 dBFS、用实 DC 钉住 −6.02 dBFS（DC 不乘 2）。
2. **实信号的列→bin 映射写错**。原来是每列 `2 × binsPerColumn` 个 bin，等于把 2×fftN 的宽度铺到 fftN/2 个 bin 上，后半段在环形绕圈——6 kHz 的正弦显示成 24 kHz。现在按 `(fftN/2) / columns` 分摊（2048 列时每列 8 bin），`build/app_wav.png` 里 6 kHz 的单音落在 t=0.25 的竖带上。

顺带验了高 DPI：`QT_SCALE_FACTOR=1.5` 下 2416×1460，文本清晰、三栏比例不变、无裁切（`build/app_dpi150.png`）。4K 仍无实机可测（本机 2560×1440，`SetWindowPos` 到 3840×2160 会被窗口管理器夹回屏幕）。

## 关键设计决策

- UI 用 Qt Widgets + QSS + 自绘控件；瀑布用 `QOpenGLWidget` 自绘，频谱用 `QPainter` 自绘（理由见文档 9.6），都不依赖 Qt Charts。
- FFT 默认 PocketFFT（BSD、header-only）；FFTW 仅在 GPL 兼容场景启用。
- 瀑布历史存 8 bit 归一化强度，GPU 用 1024×1 LUT 映射颜色；换色图/调 Gamma 不重算历史。
- 帧总线 latest-wins：显示可以丢帧，文件读取不丢样本；所有跨线程队列有界。
- 大文件用 mmap/分块读取，不整体载入内存；定长样本文件不需要后台索引。
- 实信号走单边谱路径（0…fs/2），不默认做解析化。
- 噪声底固定用分位数法，SNR 与 CNR 口径分开标注，低信噪比不给假数。
