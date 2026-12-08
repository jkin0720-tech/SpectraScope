// 文件源：只做「打开 + 算术 seek + 读一块」，不载入整文件。
// 定长样本文件的偏移是算术可解的（文档 4.8.2）：
//   offset = dataStart + byteOffset + sampleIndex * stepBytes
#pragma once

#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "core/SampleFormat.hpp"
#include "io/RawSidecar.hpp"
#include "io/SampleReader.hpp"
#include "io/SigMfMeta.hpp"
#include "io/WavReader.hpp"

namespace ss {

class FlatFileSource : public SampleReader {
public:
    // 打开文件；自动识别 .wav / .sigmf-meta / .sigmf-data，其余按 raw 处理（需随后 setFormat）。
    bool open(const std::string& path, std::string& err);
    bool isWav() const { return wav_.ok; }
    const WavInfo& wav() const { return wav_; }
    bool isSigMf() const { return sigmf_.ok; }
    const SigMfMeta& sigMf() const { return sigmf_; }
    // raw + 同名边车：open() 时已按边车设好格式，速率/中心频率也来自边车
    bool hasSidecar() const { return sidecar_.ok; }
    const RawSidecar& sidecar() const { return sidecar_; }

    // 元数据可得时给出；raw 且未设格式时为 0。
    double sampleRateHz() const;
    double centerHz() const;

    // raw 文件必须显式给格式；校验 dataBytes 能被样本宽度整除。
    bool setFormat(const SampleFormat& fmt, std::string& err);

    // 用户手填的采样率/中心频率（raw 没有元数据时的唯一来源，也用于纠正写错的元数据）。
    // 优先级最高：设了就以它为准，下游（时间轴、RBW、导出头、CSV 注释）都跟着走。
    // hasCenter=false 表示中心频率未指定（保持元数据或 0）。
    void setRateHint(double rateHz, double centerHz, bool hasCenter);
    const SampleFormat& format() const { return fmt_; }

    int64_t dataStart() const { return dataStart_; }
    int64_t dataBytes() const { return dataBytes_; }
    int64_t sampleCount() const override { return sampleCount_; }
    const std::string& path() const { return path_; }
    // 真正被读的那个文件：SigMF 的 .sigmf-meta 会指向同名 .sigmf-data（片段导出按它拷字节）
    const std::string& dataFilePath() const { return dataPath_; }

    // 文档 4.8.2 的算术偏移；越界返回 -1。
    int64_t byteOffsetOfSample(int64_t index) const;

    // 从 firstSample 起读 n 个样本到 out（复信号 2 float/样本），返回实际样本数。
    // 加锁：DSP 线程读样本的同时，UI 线程可能正在导出片段/读文件卡统计，
    // 底层只有一个 ifstream 的读写位置，不加锁就会读到彼此半截的数据。
    int64_t readSamples(int64_t firstSample, int64_t n, float* out, size_t capFloats) override;

private:
    bool needBytesOf(int64_t n, int64_t& bytes) const;
    // 调用的前提是已经持有 ioMu_（公开入口 readSamples 负责加锁）
    int64_t readSamplesLocked(int64_t firstSample, int64_t n, float* out, size_t capFloats);

    mutable std::mutex ioMu_;   // 只有 readSamples 用得到，元数据是只读的

    std::string path_;
    std::string dataPath_;
    std::ifstream in_;
    WavInfo wav_;
    SigMfMeta sigmf_;
    RawSidecar sidecar_;
    SampleFormat fmt_;
    // 手填值：open() 时清空，避免上一个文件的标定串到下一个文件
    double rateHint_ = 0.0;
    double centerHint_ = 0.0;
    bool hasCenterHint_ = false;
    int64_t dataStart_ = 0;
    int64_t dataBytes_ = 0;
    int64_t sampleCount_ = 0;
    std::vector<uint8_t> scratch_;
};

}  // namespace ss
