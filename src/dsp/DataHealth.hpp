// 数据健康检查（文档 2.11 V1：削波 / 直流 / IQ 不平衡 + 幅度直方图）。
//
// 为什么放在 DSP 层而不是 UI 里数一遍：这些指标要跟着**实际送进 FFT 的那批样本**走。
// 如果 UI 自己再读一次文件，抽取、跳转、声卡三种情况下看到的根本不是同一批数据，
// 卡片就会给出和瀑布对不上的结论。worker 每出一行顺手喂一次，代价是每样本 5 次乘加。
//
// 不含 Qt、不含显示逻辑：这里只给数，中文结论由界面拼。
#pragma once

#include <cstdint>
#include <cstring>

namespace ss {

enum class HealthLevel : uint8_t { Ok = 0, Warn = 1, Bad = 2 };

// 幅度直方图桶数：|x| ∈ [0,1] 线性分桶，最后一桶收所有 ≥1 的样本
constexpr int kHealthBuckets = 64;

struct HealthSnapshot {
    int64_t samples = 0;      // 累计看过多少个样点（复信号按帧算，一帧 = I+Q）
    bool complex = false;

    double peak = 0.0;        // 线性峰值 max|x|
    double rms = 0.0;         // 线性 RMS（含 DC）
    double dcI = 0.0;         // I 路均值
    double dcQ = 0.0;         // Q 路均值（实信号恒 0）
    double clipFraction = 0.0;   // |x| ≥ 0.9999 的样本占比
    double iqImbalanceDb = 0.0;  // 20log10(rmsI_ac/rmsQ_ac)，复信号才有意义
    bool hasIqStats = false;

    // 频次占比（0..1，64 桶加起来 ≈1）
    double hist[kHealthBuckets] = {};

    // 四个"要不要提一句"的开关，界面据此决定颜色与文案
    bool clipping = false;
    bool dcOffset = false;
    bool iqImbalance = false;
    bool quietOrFlat = false;   // 近乎全零：多半是样点类型猜错或文件是空的

    HealthLevel level() const {
        if (samples <= 0) return HealthLevel::Ok;
        if (clipping == false && dcOffset == false && iqImbalance == false && quietOrFlat == false)
            return HealthLevel::Ok;
        // Bad 只在"数据本身已经不可用"时给：削波 >1%、直流 >0.1、IQ 差 >2 dB
        if (clipFraction > 0.01) return HealthLevel::Bad;
        if (dcI > 0.1 || dcQ > 0.1 || dcI < -0.1 || dcQ < -0.1) return HealthLevel::Bad;
        if (hasIqStats && (iqImbalanceDb > 2.0 || iqImbalanceDb < -2.0)) return HealthLevel::Bad;
        return HealthLevel::Warn;
    }
};

// 滚动累积统计。reset() 之后从零开始，feed() 可被反复调用（每行一次）。
class DataHealth {
public:
    void reset(bool complexInput);
    // samples: 交错样本数（复信号 2 float/帧，实信号 1 float/样本）
    void feed(const float* samples, int64_t count);

    HealthSnapshot snapshot() const;
    int64_t frames() const { return frames_; }
    void clear() { reset(complex_); }

private:
    bool complex_ = true;
    int64_t frames_ = 0;
    int64_t clipped_ = 0;
    double sumI_ = 0.0, sumQ_ = 0.0;
    double sumSqI_ = 0.0, sumSqQ_ = 0.0;
    double peak_ = 0.0;
    double hist_[kHealthBuckets] = {};
};

}  // namespace ss
