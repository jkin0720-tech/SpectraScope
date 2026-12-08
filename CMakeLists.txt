cmake_minimum_required(VERSION 3.20)
project(SpectraScope LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(MSVC)
  add_compile_options(/W4 /utf-8)
else()
  add_compile_options(-Wall -Wextra)
endif()

# --- third party -------------------------------------------------------------
add_library(pocketfft STATIC third_party/pocketfft/pocketfft.c)
target_include_directories(pocketfft PUBLIC third_party/pocketfft)
if(NOT MSVC)
  target_compile_options(pocketfft PRIVATE -w)  # vendored C file, keep warnings out of our log
endif()

add_library(nlohmann_json INTERFACE)
target_include_directories(nlohmann_json INTERFACE third_party/nlohmann)

# --- core（无 UI / 无 Qt 依赖，可单测）--------------------------------------
add_library(spectrascope_core STATIC
  src/core/Log.cpp
  src/core/SampleFormat.cpp
  src/core/SampleDecoder.cpp
  src/core/RowPyramid.cpp
  src/core/FileProbe.cpp
  src/io/WavReader.cpp
  src/io/WavWriter.cpp
  src/io/SigMfMeta.cpp
  src/io/RawSidecar.cpp
  src/io/FlatFileSource.cpp
  src/io/AudioSource.cpp
)
target_include_directories(spectrascope_core PUBLIC src)
target_link_libraries(spectrascope_core PUBLIC nlohmann_json)
# 声卡源走 winmm（waveIn）：系统自带，不引入 QtMultimedia/ffmpeg
if(WIN32)
  target_link_libraries(spectrascope_core PUBLIC winmm)
endif()

# --- DSP（无 UI / 无 GL，可单测）--------------------------------------------
add_library(spectrascope_dsp STATIC
  src/dsp/SpectrumAnalyzer.cpp
  src/dsp/DspWorker.cpp
  src/dsp/TraceBank.cpp
  src/dsp/Detector.cpp
  src/dsp/FileScanner.cpp
  src/dsp/DataHealth.cpp
)
target_include_directories(spectrascope_dsp PUBLIC src)
target_link_libraries(spectrascope_dsp PUBLIC spectrascope_core pocketfft)
# DSP 线程用 std::thread：MinGW 下必须显式链接线程库
find_package(Threads REQUIRED)
target_link_libraries(spectrascope_dsp PUBLIC Threads::Threads)

# --- M0 spikes (no Qt dependency on purpose: DSP budget must be verifiable in CLI) ---
add_executable(fft_bench spike/fft_bench.cpp)
target_link_libraries(fft_bench PRIVATE pocketfft)

add_executable(decode_bench spike/decode_bench.cpp)
target_link_libraries(decode_bench PRIVATE spectrascope_core)

# --- CLI 检查器（无 Qt，可直接拿真实文件验证解析）--------------------------
add_executable(inspect tools/inspect.cpp)
target_link_libraries(inspect PRIVATE spectrascope_core)

# --- M0-5：大文件读取/seek 压测（无 Qt）------------------------------------
add_executable(bench_seek tools/bench_seek.cpp)
target_link_libraries(bench_seek PRIVATE spectrascope_core)

# --- M0-2 spike: Qt + OpenGL probe (optional; skipped if Qt6 is absent) -------
find_package(Qt6 QUIET COMPONENTS Widgets OpenGLWidgets)
if(Qt6_FOUND)
  qt_standard_project_setup(REQUIRES 6.5)

  # M1：瀑布渲染器（纹理环 + 行金字塔 + LUT + PBO）。spike 与正式 App 共用同一份实现。
  add_library(spectrascope_render STATIC
    src/render/WaterfallRenderer.cpp
    src/render/WaterfallRenderer.hpp
  )
  target_include_directories(spectrascope_render PUBLIC src)
  target_link_libraries(spectrascope_render PUBLIC spectrascope_core Qt6::OpenGLWidgets)

  # M1：界面层（频谱视图 + 瀑布视图 + 主窗口）
  add_library(spectrascope_ui STATIC
    src/ui/SpectrumView.cpp
    src/ui/SpectrumView.hpp
    src/ui/WaterfallView.cpp
    src/ui/WaterfallView.hpp
    src/ui/WaterfallApi.hpp
    src/ui/SoftwareWaterfallView.cpp
    src/ui/SoftwareWaterfallView.hpp
    src/ui/ScopeWindow.cpp
    src/ui/ScopeWindow.hpp
    src/ui/HealthHistogram.cpp
    src/ui/HealthHistogram.hpp
    src/ui/IqPreviewPlot.cpp
    src/ui/IqPreviewPlot.hpp
    src/ui/FileInspectDialog.cpp
    src/ui/FileInspectDialog.hpp
  )
  target_include_directories(spectrascope_ui PUBLIC src)
  target_link_libraries(spectrascope_ui PUBLIC spectrascope_render spectrascope_dsp
                                           spectrascope_theme
                                           Qt6::Widgets Qt6::OpenGLWidgets opengl32)

  # 正式可执行：打开文件就能连续滚动出图
  # 暂时保留控制台子系统：--selftest 的判定要能被 ctest 读到；打包发行版再改 WIN32
  # 并把日志落到文件（见文档 9.6 技术债）。
  add_executable(spectrascope src/app/main.cpp)
  # 交付物用产品名（大写 S）落地；target 名保持 spectrascope，ctest 仍按 target 引用
  set_target_properties(spectrascope PROPERTIES OUTPUT_NAME "SpectraScope")
  target_link_libraries(spectrascope PRIVATE spectrascope_ui)

  # 无 Qt 的批量扫描 CLI：给跑不了 Qt 6.8 的老系统（Server 2012 R2 等）。
  # 只链接 spectrascope_dsp（它和 core 都不依赖 Qt），静态链 MinGW 运行时，
  # 目标是"单个 exe 拷过去就能跑"。
  add_executable(spectrascope_scan src/app/scan_main.cpp)
  set_target_properties(spectrascope_scan PROPERTIES OUTPUT_NAME "SpectraScopeScan")
  target_link_libraries(spectrascope_scan PRIVATE spectrascope_dsp)
  if(MINGW)
    target_link_options(spectrascope_scan PRIVATE -static -static-libgcc -static-libstdc++)
    # 老系统的 API 基线：别让 std::filesystem/chrono 去静态导入 Win8+ 才有的函数
    target_compile_definitions(spectrascope_scan PRIVATE _WIN32_WINNT=0x0601 WINVER=0x0601)
  endif()

  add_executable(qt_smoke spike/qt_smoke.cpp)
  target_link_libraries(qt_smoke PRIVATE Qt6::Widgets Qt6::OpenGLWidgets)

  # M0-4：瀑布纹理环（现为 spectrascope_render 的验收壳）
  add_executable(waterfall_ring spike/waterfall_ring.cpp)
  target_link_libraries(waterfall_ring PRIVATE Qt6::Widgets Qt6::OpenGLWidgets pocketfft
                                             spectrascope_core spectrascope_render opengl32)

  # M0-7/M0-8：正常销毁路径 + framebuffer 回读探针
  add_executable(gl_exit_probe spike/gl_exit.cpp)
  target_link_libraries(gl_exit_probe PRIVATE Qt6::Widgets Qt6::OpenGLWidgets)

  message(STATUS "Qt6 found: ${Qt6_VERSION} -> qt_smoke + waterfall_ring + spectrascope_render enabled")
else()
  message(STATUS "Qt6 not found -> qt_smoke skipped (pass -DCMAKE_PREFIX_PATH=<Qt>/6.8.3/mingw_64)")
endif()

enable_testing()
add_test(NAME fft_bench_smoke COMMAND fft_bench 2)

# 无 Qt 的批量扫描 CLI：锁住"不依赖 Qt 也能出同样一份 CSV"这条路。
# 它有检出时必须退出 0；再比一次行数，防止哪天 scanner 退化成空表还绿。
add_test(NAME scan_cli
         COMMAND spectrascope_scan --scan-batch ${CMAKE_SOURCE_DIR}/testdata
                 --scan ${CMAKE_BINARY_DIR}/cli_ctest.csv --jobs 2
                 --log-dir ${CMAKE_BINARY_DIR}/logs_ctest)
set_tests_properties(scan_cli PROPERTIES TIMEOUT 120)

# M0-2：Qt/OpenGL 探针。窗口会在 600 ms 后自退，无显示器环境会被跳过。
if(Qt6_FOUND)
  add_test(NAME qt_opengl_probe COMMAND qt_smoke)
  set_tests_properties(qt_opengl_probe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

  # M0-7/M0-8：正常退出 + 回读。崩溃会表现为非 0 退出码，ctest 直接红。
  add_test(NAME gl_exit_clean_shutdown
           COMMAND gl_exit_probe --frames 20 --shot ${CMAKE_BINARY_DIR}/gl_exit_shot.png)
  set_tests_properties(gl_exit_clean_shutdown PROPERTIES TIMEOUT 40)

  # M1：正式程序端到端——打开文件、连续出图、截图、按结果退出。
  add_test(NAME app_selftest
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --selftest 3 --shot ${CMAKE_BINARY_DIR}/app_selftest.png)
  set_tests_properties(app_selftest PROPERTIES TIMEOUT 90)

  # CSV 导出：走 --export-csv（与菜单同一条写盘路径），退出码 3 表示一行都没写出来
  add_test(NAME csv_export
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --export-csv ${CMAKE_BINARY_DIR}/spectrum_ctest.csv)
  set_tests_properties(csv_export PROPERTIES TIMEOUT 60)

  # 检测：跑 8 s 攒命中后写检测 CSV，退出码 3 表示一条都没检出（阈值/合并逻辑坏了）
  add_test(NAME detect_export
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --export-detections ${CMAKE_BINARY_DIR}/detections_ctest.csv)
  set_tests_properties(detect_export PROPERTIES TIMEOUT 60)

  # 工程往返：先存一份，再按工程载入跑 1 s 自检（退出码 0 才算载入成功）
  add_test(NAME project_save
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --save-project ${CMAKE_BINARY_DIR}/project_ctest.json)
  set_tests_properties(project_save PROPERTIES TIMEOUT 60)
  add_test(NAME project_load
           COMMAND spectrascope --project ${CMAKE_BINARY_DIR}/project_ctest.json
                   --selftest 1 --shot ${CMAKE_BINARY_DIR}/project_load.png)
  set_tests_properties(project_load PROPERTIES DEPENDS project_save TIMEOUT 60)

  # 全文件扫描：不建窗，整份样本扫一遍，至少要扫出东西（退出码 3 = 零检出）
  add_test(NAME full_scan
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --scan ${CMAKE_BINARY_DIR}/scan_ctest.csv)
  set_tests_properties(full_scan PROPERTIES TIMEOUT 60)

  # 批量扫描：一个目录里三个样本，出"一份表覆盖多文件"的 CSV（退出码 0 = 至少一个文件有检出）
  add_test(NAME scan_batch
           COMMAND spectrascope --scan-batch ${CMAKE_SOURCE_DIR}/testdata
                   --scan ${CMAKE_BINARY_DIR}/scan_batch_ctest.csv)
  set_tests_properties(scan_batch PROPERTIES TIMEOUT 120)

  # 并发批量扫描：--jobs 4 走多线程路径，结果必须和串行一样（耗时列除外，已人工比对）
  add_test(NAME scan_jobs
           COMMAND spectrascope --scan-batch ${CMAKE_SOURCE_DIR}/testdata --jobs 4
                   --scan ${CMAKE_BINARY_DIR}/scan_jobs_ctest.csv)
  set_tests_properties(scan_jobs PROPERTIES TIMEOUT 120
      PASS_REGULAR_EXPRESSION "批量扫描: 3 个文件（2 个有检出）")

  # 片段导出 + 自己读回来：先抠 0.5 s，再当普通文件打开跑 1 s 自检
  add_test(NAME clip_export
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --export-clip ${CMAKE_BINARY_DIR}/clip_ctest.sigmf-meta --clip-seconds 0.5)
  set_tests_properties(clip_export PROPERTIES TIMEOUT 60)
  add_test(NAME clip_reopen
           COMMAND spectrascope ${CMAKE_BINARY_DIR}/clip_ctest.sigmf-meta
                   --selftest 1 --shot ${CMAKE_BINARY_DIR}/clip_reopen.png)
  set_tests_properties(clip_reopen PROPERTIES DEPENDS clip_export TIMEOUT 60)

  # raw 切片 + 同名 .json 边车：导出后应当能被自己当普通 raw 打开（不用 --format）
  add_test(NAME clip_raw
    COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
    --export-clip ${CMAKE_BINARY_DIR}/clip_raw_ctest.raw --clip-seconds 0.5)
  set_tests_properties(clip_raw PROPERTIES TIMEOUT 60)
  add_test(NAME clip_raw_reopen
    COMMAND spectrascope ${CMAKE_BINARY_DIR}/clip_raw_ctest.raw
    --selftest 1 --shot ${CMAKE_BINARY_DIR}/clip_raw_reopen.png)
  set_tests_properties(clip_raw_reopen PROPERTIES DEPENDS clip_raw TIMEOUT 60)

  # WAV 片段：复信号落成双声道 IQ（L=I R=Q），再看它能不能被自己的 WAV 读入路径认出来
  add_test(NAME clip_wav
    COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
    --export-clip ${CMAKE_BINARY_DIR}/clip_wav_ctest.wav --clip-seconds 0.5)
  set_tests_properties(clip_wav PROPERTIES TIMEOUT 60)
  add_test(NAME clip_wav_reopen
    COMMAND spectrascope ${CMAKE_BINARY_DIR}/clip_wav_ctest.wav
    --selftest 1 --shot ${CMAKE_BINARY_DIR}/clip_wav_reopen.png)
  set_tests_properties(clip_wav_reopen PROPERTIES DEPENDS clip_wav TIMEOUT 60)

  # 三栏布局：信号列表挪到中间后，三块可拖动、可右键隐藏，隐藏后空间要让位
  # （退出码 3 = 有断言失败，断言明细打在 stdout）
  add_test(NAME layout_panes
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --check-layout --shot ${CMAKE_BINARY_DIR}/layout_panes.png)
  set_tests_properties(layout_panes PROPERTIES TIMEOUT 60)

  # 预设往返：摆参数 → 存预设 → 改乱 → 套回来 → 比对（走菜单里那两条路径）。
  # --settings 把 QSettings 指到 build 下的 INI，别动用户真实配置。
  add_test(NAME preset_roundtrip
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_small.sigmf-meta
                   --preset-selftest --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(preset_roundtrip PROPERTIES TIMEOUT 60)

  # 批量扫描编排：与菜单"批量扫描目录"同一条后台队列，产出 16 列汇总 CSV
  add_test(NAME scan_dir_ui
           COMMAND spectrascope --scan-dir-ui ${CMAKE_SOURCE_DIR}/testdata
                   --scan-out ${CMAKE_BINARY_DIR}/scan_dir_ui.csv
                   --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(scan_dir_ui PROPERTIES TIMEOUT 120)

  # 检测表列宽/列序：往表头投真实鼠标事件，确认"下面的列表"真的能左右拖、能搬列序。
  # 只看 sectionResizeMode()==Interactive 是不够的（那是配置，不是行为）。
  add_test(NAME col_drag
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --col-drag 0 80 --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(col_drag PROPERTIES TIMEOUT 60)
  add_test(NAME col_move
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --col-move 7 --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(col_move PROPERTIES TIMEOUT 60)

  # 播放语义：文件只有 125 ms，播到 1.6 s 时必须是"停在末尾 + 已暂停"。
  # 这条挡的是"再点播放又瞬间停住"的回归（atEnd 没被 play() 识别）。
  add_test(NAME play_end
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta
                   --play-seconds 1.6 --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(play_end PROPERTIES TIMEOUT 60
          PASS_REGULAR_EXPRESSION "播完判定: atEnd=1 已暂停=1")

  # 重播：播完之后再点播放，必须回到头部继续播（atEnd 从 1 翻成 0），
  # 并且 emitted 从 0 重新数——历史没有清零的话这里会是 60 多行。
  add_test(NAME replay_reset
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta
                   --replay 1500 --dump-state 2400
                   --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(replay_reset PROPERTIES TIMEOUT 60
          PASS_REGULAR_EXPRESSION "重播前: atEnd=1")

    # 进度条跳转：--seek 3 必须落到 3 s（2 MS/s → 6,000,000 样本），且瀑布从 0 重新累积
  add_test(NAME seek_clear
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --seek 3 --dump-state 1600 --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(seek_clear PROPERTIES TIMEOUT 60
          PASS_REGULAR_EXPRESSION "6000000 样本")

# FFT 点数可配：2 MS/s 自动算出来是 65536，显式给 131072 必须真的用 131072
  # （v3.7 之前这个覆盖被 clamp 在 64k，下拉选了等于白点）。
  add_test(NAME fft_override
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta
                   --fft 131072 --dump-state 900 --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(fft_override PROPERTIES TIMEOUT 60
          PASS_REGULAR_EXPRESSION "fft=131072")

  # 瀑布满一屏清空：1 s 历史 = 60 行，播到 4 s 时至少翻过一次页（clearRow>0）。
  add_test(NAME wf_trim_on
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --wf-history 1 --wf-trim 1 --dump-state 4200
                   --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(wf_trim_on PROPERTIES TIMEOUT 90
          PASS_REGULAR_EXPRESSION "wfTrim=1 clearRow=[1-9]")

  # 同一段时间，关掉清空就必须一直堆（clearRow 恒 0）。
  add_test(NAME wf_trim_off
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --wf-history 1 --wf-trim 0 --dump-state 4200
                   --settings ${CMAKE_BINARY_DIR}/ctest_settings)
  set_tests_properties(wf_trim_off PROPERTIES TIMEOUT 90
          PASS_REGULAR_EXPRESSION "wfTrim=0 clearRow=0")

  # DSP 线程化：自检中途把 UI 线程堵 400 ms。FFT 若还在 UI 线程，行速率会掉到 40 行/s
  # 以下（判据是 ±3 行），线程化之后它仍应稳在 60 行/s 左右。
  add_test(NAME dsp_thread
           COMMAND spectrascope ${CMAKE_SOURCE_DIR}/testdata/iridium_demo.sigmf-meta
                   --selftest 3 --stall-ui 400 --shot ${CMAKE_BINARY_DIR}/dsp_thread.png)
  set_tests_properties(dsp_thread PROPERTIES TIMEOUT 90)

  # 监视目录：起窗盯着空目录，中途丢一个样本进去，看它是否自动打开
  # （脚本自己起进程、拷文件、读 stdout 里的「监视目录: 已自动打开」）  find_program(PWSH_EXE pwsh)
  if(PWSH_EXE)
    add_test(NAME watch_dir
             COMMAND ${PWSH_EXE} -NoProfile -File ${CMAKE_SOURCE_DIR}/tools/probe_watch.ps1
                     -Exe ${CMAKE_BINARY_DIR}/spectrascope.exe
                     -Sample ${CMAKE_SOURCE_DIR}/testdata/iridium_small.sigmf-meta)
    set_tests_properties(watch_dir PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} TIMEOUT 60)
  endif()
endif()

# 色板单独成一小库：测试也要能验"深浅两套真的不同"，别把它捆进整个 UI
add_library(spectrascope_theme STATIC
  src/ui/Theme.cpp
)
target_include_directories(spectrascope_theme PUBLIC src)
target_link_libraries(spectrascope_theme PUBLIC Qt6::Core Qt6::Gui)

# --- unit tests -------------------------------------------------------------
add_executable(spectrascope_tests tests/test_all.cpp)
target_link_libraries(spectrascope_tests PRIVATE spectrascope_core spectrascope_dsp spectrascope_theme)
# 导入检查：元数据路径给对参数、raw 路径老实说"这是猜的"、选错成图片要当场拦住
add_test(NAME inspect_cf32
    COMMAND spectrascope --inspect ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta)
set_tests_properties(inspect_cf32 PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "1626.270833 MHz")

add_test(NAME inspect_probe
    COMMAND ${PWSH_EXE} -NoProfile -File ${CMAKE_SOURCE_DIR}/tools/probe_inspect.ps1
    -Exe ${CMAKE_BINARY_DIR}/spectrascope.exe)
set_tests_properties(inspect_probe PROPERTIES TIMEOUT 90
    PASS_REGULAR_EXPRESSION "probe_inspect: PASS")

add_test(NAME inspect_shot
    COMMAND spectrascope ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta
    --inspect-shot ${CMAKE_BINARY_DIR}/inspect_shot.png --inspect-scatter
    --settings ${CMAKE_BINARY_DIR}/ctest_settings)
set_tests_properties(inspect_shot PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "inspect shot: .*\\(ok\\)")

# 手填采样率/中心频率（v3.9）：raw 没有元数据时唯一能标定的入口，填了就要按填的算
add_test(NAME inspect_params
    COMMAND spectrascope --inspect ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-data
    --inspect-rate 2.4 --inspect-center 433.92)
set_tests_properties(inspect_params PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "433.920000 MHz")

# 打开文件默认停在第一帧（v4.0）：--no-autoplay 时状态必须是"没在播"
add_test(NAME v40_paused
    COMMAND spectrascope ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta
    --no-autoplay --dump-state 1500 --settings ${CMAKE_BINARY_DIR}/ctest_settings)
set_tests_properties(v40_paused PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "state: playing=0")

# 没有 GPU 的机器走 QPainter 后端（v4.1）：--no-gpu 必须能自己跑完并给出同样的自检结论
add_test(NAME soft_render
    COMMAND spectrascope ${CMAKE_SOURCE_DIR}/samples/iridium_small.sigmf-meta
    --no-gpu --selftest 2 --settings ${CMAKE_BINARY_DIR}/ctest_settings_soft)
set_tests_properties(soft_render PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "判定 +: PASS")

add_test(NAME sample_matrix COMMAND spectrascope_tests)
