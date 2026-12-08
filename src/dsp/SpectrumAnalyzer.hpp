// 一行瀑布是怎么出来的：一段 IQ → 加窗 → FFT → 按列取最大 → dB → 自动量程 → uint8。
//
// 刻意不碰 GL、不碰 Qt，这样「峰值落在哪一列」「满量程是不是 0 dBFS」这类
// 语义可以用普通单测钉死；渲染层只管把 uint8 行推给纹理。
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "dsp/FrameSnapshot.hpp"

namespace ss {

enum class WindowType : uint8_t { Rectangular, Hann, BlackmanHarris };

// 窗函数的一致增益（用于把 FFT 幅度换算回 dBFS）
double windowCoherentGain(WindowType t);

class SpectrumAnalyzer {
public:
    // fftN: 每行参与变换的样点数；columns: 一行输出多少列
    SpectrumAnalyzer(int fftN = 32768, int columns = 2048,
                     WindowType win = WindowType::BlackmanHarris);
    ~SpectrumAnalyzer();
    SpectrumAnalyzer(const SpectrumAnalyzer&) = delete;
    SpectrumAnalyzer& operator=(const SpectrumAnalyzer&) = delete;

    int fftN() const { return fftN_; }
    int columns() const { return columns_; }
    // 每列覆盖多少 bin；分辨率带宽 RBW = 采样率 / fftN
    int binsPerColumn() const { return binsPerCol_; }
    // 实信号单边谱只有 fftN/2 个 bin 可用，每列分到的是它的 columns 分之一
    int realBinsPerColumn() const { return std::max(1, (fftN_ / 2) / columns_); }

    // 复信号：iq 为 I/Q 交错（2 float/样本），列覆盖 -fs/2…+fs/2（DC 在正中）
    // 实信号：iq 为单路 float，列覆盖 0…fs/2（单边谱，文档 1.4 的约定）
    // 返回 false 表示可用样本不足 fftN。
    bool process(const float* iq, int64_t availableSamples, bool complexInput, uint8_t* outRow);

    const std::vector<float>& columnDb() const { return colDb_; }
    float dbMin() const { return dbMin_; }
    float dbMax() const { return dbMax_; }
    // 20% 分位噪声底（文档 2.6.1 的口径）
    float noiseFloorDb() const { return noiseDb_; }
    float framePeakDb() const;   // 本帧列峰值
    int peakColumn() const { return peakCol_; }
    // 3 dB 带宽（列数，含插值小数）：从峰值列向两侧找首个掉到 peak−3 dB 以下的列
    float bandwidth3dBBins() const;
    // 同一范围内的 CNR：信号列功率和扣掉噪声底占的那份，再比噪声
    float cnrDb() const;
    // 窗的等效噪声带宽（bin），CNR/PSD 口径用
    double noiseBandwidthBins() const;

    // ---- M2 测量（V1）----
    // 每列的积分功率（线性，0 dBFS 复正弦 ≈ 1.0）。已按 ENBW 归一，所以
    // 「功率和」对单音和噪声都成立：单音得到 A²，噪声得到它的总功率。
    const std::vector<double>& columnPower() const { return colPow_; }
    // 占用带宽：在给定列区间（默认整帧）内包含 99% 总功率的最短连续列区间（列数）。
    // 宽带噪声也会计入，所以低信噪比时它趋近区间宽度——这是定义本身的行为，不是故障。
    // 界面上应当传"当前可见列"，否则放大到某个信道后读数还按整条带算，没有意义。
    double obwBins(double fraction = 0.99, int c0 = -1, int c1 = -1) const;
    // 信道功率：列区间 [c0, c1] 内的积分功率（dBFS）。区间外夹回 [0, columns-1]
    double channelPowerDb(int c0, int c1) const;

    void resetAutoRange();

    // 把 DSP 线程算好的一帧装进本对象（UI 侧镜像）。只搬数据，不重算：
    // 之后 bandwidth3dBBins / cnrDb / obwBins / channelPowerDb 都按这份列数据算，
    // 与 DSP 线程里那份是同一份输入，所以读数与「在 UI 线程里直接 process」完全一致。
    void loadFrame(const FrameSnapshot& f);

private:
    void buildWindow();
    void updateAutoRange();

    int fftN_ = 0;
    int columns_ = 0;
    int binsPerCol_ = 1;
    WindowType type_ = WindowType::BlackmanHarris;
    double coherentGain_ = 1.0;

    void* plan_ = nullptr;          // cfft_plan，避免把 pocketfft.h 泄给调用方
    std::vector<double> fftBuf_;    // 2*fftN：每 bin 一个 complex<double>
    std::vector<double> window_;
    std::vector<float> colDb_;
    std::vector<double> colPow_;   // 每列积分功率（线性，按 ENBW 归一）
    double enbw_ = 1.0;
    std::vector<float> scratch_;

    bool autoRangeInit_ = false;
    float dbMin_ = -120.f;
    float dbMax_ = -20.f;
    float noiseDb_ = -100.f;
    float noiseSm_ = -100.f;
    float peakSm_ = -20.f;
    int peakCol_ = 0;
    int frames_ = 0;
};

}  // namespace ss
