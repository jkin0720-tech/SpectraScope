// 文件"体检"：只看前几千个样本，把「这个文件的样点类型到底猜得对不对」说清楚。
//
// 为什么要单独一层：同一份判据要给三个地方用——文件卡的黄字提示、导入检查对话框的
// 彩色结论、命令行 `--inspect` 的文本报告。三处各写一遍必然会分叉（v3.5 的 CSV 列
// 序就吃过这个亏），所以这里只做"算"，不做"说"：`warnings` 里是可以直接贴到界面上
// 的中文句子，UI 只负责着色。
//
// 不依赖 Qt，也不打开窗口：命令行与 UI 走同一条路径，测试才好写。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/SampleFormat.hpp"

namespace ss {

struct ProbeStats {
    int64_t samples = 0;        // 参与统计的样本数（不是 float 数）
    double peak = 0.0;          // 线性峰值（0 dBFS = 1.0）
    double rms = 0.0;           // 全部分量的 RMS，与文件卡旧口径一致
    double dcI = 0.0;           // I（或实部）的均值
    double dcQ = 0.0;           // Q（或虚部）的均值，实信号为 0
    double clipPct = 0.0;       // |x| >= 0.9999 的样本占比（0–100）
    double iqImbalanceDb = 0.0; // 20log10(rmsI_ac / rmsQ_ac)，实信号为 0

    double peakDb() const;
    double rmsDb() const;
};

struct FileProbeResult {
    std::string path;
    SampleFormat fmt;
    // true = 类型来自 WAV/SigMF/边车（可信）；false = 调用方指定或"猜"的（要提示）
    bool formatFromMeta = false;
    int64_t sampleCount = 0;
    int64_t dataBytes = 0;
    double sampleRateHz = 1e6;
    double centerHz = 0.0;
    double durationSec = 0.0;

    // 前 1024 个样本，复信号按 I/Q 交错（2 float/样本），实信号 1 float/样本
    std::vector<float> iq;
    int64_t iqSamples = 0;

    ProbeStats stats;
    // 可直接显示的告警句（空 = 参数看起来正常）
    std::vector<std::string> warnings;
};

// 体检一个文件。typeSpecified=false 且文件没有元数据时按 ci16 猜（与 UI 打开路径一致）。
// statsSamples <= 0 取 8192；waveSamples <= 0 取 1024。
bool probeFile(const std::string& path, SampleType type, bool typeSpecified, FileProbeResult& out,
               std::string& err, int64_t statsSamples = 0, int64_t waveSamples = 0);

// 由 stats 生成 warnings（UI 与 CLI 共用，判据只有这一份）。
void appendProbeWarnings(FileProbeResult& r);

// 简短结论：一句话说明"参数看着对不对"。
std::string probeVerdict(const FileProbeResult& r);

}  // namespace ss
