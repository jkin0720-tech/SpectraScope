// 全文件扫描：把整份文件按播放行距逐行走一遍，全部帧喂给 Detector，最后给一张检测表。
//
// 刻意不碰 Qt：命令行 `--scan` 与 UI 的后台扫描共用这一份实现（文档 6.2 B7：
// 扫描进度可见、可取消，结果与单帧检测一致）。进度回调返回 false 即取消，
// 已扫出来的条目照样返回（标 cancelled），方便用户"扫到一半先看看"。
#pragma once

#include <cstdint>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#include "dsp/Detector.hpp"

namespace ss {

struct ScanParams {
    int rowsPerSec = 60;      // 与播放一致的行距；检测的"第几行"直接除它得秒
    int columns = 2048;
    int fftMin = 4096;        // 小文件别一上来就 32k 点
    int fftMax = 262144;      // 与 openFile 的自适应上限一致
    float aboveNoiseDb = 8.0f;
};

struct ScanReport {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::vector<Detection> items;
    int64_t rows = 0;         // 实际扫过的帧数
    int64_t samples = 0;      // 文件总样本数（不是扫过的）
    int fftN = 0;
    double centerHz = 0.0;
    double sampleRateHz = 0.0;
    double loHz = 0.0;
    double hiHz = 0.0;
    double elapsedMs = 0.0;
};

class FileScanner {
public:
    // row/rows/elapsedMs 每次回调给一次；返回 false = 取消
    using ProgressFn = std::function<bool(int64_t row, int64_t rows, double elapsedMs)>;

    static ScanReport scan(const std::string& path, const ScanParams& p, const ProgressFn& progress);
};

// 批量扫描 CSV 的列序写死在这一个地方：命令行 `--scan-batch` 与 UI 的"批量扫描目录"
// 都调它，免得两边各改一次、列数慢慢对不上（v3.5 就因为加了 obw/duty/drift 差点分叉）。
// 行格式：file,rows,samples,center_hz,sample_rate_hz,elapsed_ms,<检测表七列…>
inline constexpr const char* kBatchCsvHeader =
    "file,rows,samples,center_hz,sample_rate_hz,elapsed_ms,peak_hz,bandwidth_hz,"
    "peak_dbfs,snr_db,first_s,last_s,frames,obw_hz,duty,drift_hz\n";

// 一个文件写完：有检出按条写；一个都没检出也要留一行（"这文件没信号"也是结论）
void writeBatchRows(std::ostream& os, const std::string& file, const ScanReport& rep,
                    double rowsPerSec);

}  // namespace ss
