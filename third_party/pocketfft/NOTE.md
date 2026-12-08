# PocketFFT 说明（vendored）

## 当前纳管的版本

- 文件：`pocketfft.c` / `pocketfft.h` / `LICENSE.md`
- 来源：`https://codeload.github.com/mreineck/pocketfft/tar.gz/refs/heads/master`
- 内容特征：2019-05-10 的 **C 语言单文件版**（`make_cfft_plan` / `cfft_forward` 接口，双精度）
- 许可：3-clause BSD（见 `LICENSE.md`）

## 为什么先放这个版本

`raw.githubusercontent.com` 与 `git clone` 在本机被 TLS 拦截，只有 codeload 通道可用，而它返回的是该仓库的旧 C 快照，不是文档 4.1 选型里的 `pocketfft_hdronly.h`（C++ 头文件版，支持 float）。

用途定位：**只作为 M0 spike 的悲观基线**。它双精度、无 SIMD、算法实现较旧，比出货版慢，所以 `spike/fft_bench.cpp` 测出来的数偏保守——对预算验证是安全方向。

## 出货前必须替换

按文档 ADR-003，正式实现要用 `pocketfft_hdronly.h` + `float`：

1. 把 `pocketfft_hdronly.h` 放到本目录。
2. `CMakeLists.txt` 里的 `pocketfft` 静态库改为 `INTERFACE` 目标（header-only，无源码）。
3. `spike/fft_bench.cpp` 与正式 DSP 代码改用 `pocketfft::c2c<float>` / `r2c<float>`，并按 FFT 长度缓存 plan（header 版每帧建 plan 也可接受，但仍建议缓存）。
4. 重跑 `./build_and_test.sh --bench`，把新数字写回文档 6.1 的实测表。

替换后预期：单帧耗时下降 1.5–2.5 倍（float vs double + 新版算法），预算余量进一步扩大。

## 不要做的事

- 不要把这里当最终依赖提交；它和文档的选型决策冲突。
- 不要在未替换的情况下把 bench 数字写进对外承诺（当前文档已按"悲观基线"标注，可接受）。
