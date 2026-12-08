#include "dsp/DataHealth.hpp"

#include <algorithm>
#include <cmath>

namespace ss {
namespace {

// 削波判定线：0 dBFS 附近留 0.01% 余量，避免浮点归一化的 0.99999 也被算成削波
constexpr double kClipThreshold = 0.9999;
// 直流与 IQ 不平衡的门限（文档 2.11 的 V1 口径）
constexpr double kDcWarn = 0.01;        // ≈ -40 dBFS 的偏置
constexpr double kIqWarnDb = 0.5;       // 0.5 dB 幅度不平衡
constexpr double kQuietRms = 1e-6;

}  // namespace

void DataHealth::reset(bool complexInput) {
    complex_ = complexInput;
    frames_ = 0;
    clipped_ = 0;
    sumI_ = sumQ_ = sumSqI_ = sumSqQ_ = 0.0;
    peak_ = 0.0;
    std::fill(hist_, hist_ + kHealthBuckets, 0.0);
}

void DataHealth::feed(const float* samples, int64_t count) {
    if (!samples || count <= 0) return;
    if (complex_) {
        const int64_t n = count / 2;
        for (int64_t k = 0; k < n; ++k) {
            // 注意是 k*2：交错存的 I/Q，不是先 I 后 Q 两组
            const double i = double(samples[k * 2]);
            const double q = double(samples[k * 2 + 1]);
            sumI_ += i;
            sumQ_ += q;
            sumSqI_ += i * i;
            sumSqQ_ += q * q;
            const double mag = std::sqrt(i * i + q * q);
            peak_ = std::max(peak_, mag);
            if (mag >= kClipThreshold) ++clipped_;
            int b = int(mag * kHealthBuckets);
            if (b < 0) b = 0;
            if (b >= kHealthBuckets) b = kHealthBuckets - 1;
            hist_[b] += 1.0;
        }
        frames_ += n;
    } else {
        for (int64_t k = 0; k < count; ++k) {
            const double v = double(samples[k]);
            sumI_ += v;
            sumSqI_ += v * v;
            const double a = std::abs(v);
            peak_ = std::max(peak_, a);
            if (a >= kClipThreshold) ++clipped_;
            int b = int(a * kHealthBuckets);
            if (b < 0) b = 0;
            if (b >= kHealthBuckets) b = kHealthBuckets - 1;
            hist_[b] += 1.0;
        }
        frames_ += count;
    }
}

HealthSnapshot DataHealth::snapshot() const {
    HealthSnapshot s;
    s.samples = frames_;
    s.complex = complex_;
    if (frames_ <= 0) return s;

    const double n = double(frames_);
    s.peak = peak_;
    s.dcI = sumI_ / n;
    s.dcQ = complex_ ? sumQ_ / n : 0.0;
    // RMS 用总功率（含 DC），与"峰值 dBFS / RMS dBFS"这一对读数同口径
    const double totalPow = (sumSqI_ + (complex_ ? sumSqQ_ : 0.0)) / n;
    s.rms = std::sqrt(std::max(0.0, totalPow));
    s.clipFraction = double(clipped_) / n;

    if (complex_) {
        // IQ 幅度不平衡要去掉直流：只比交流功率，否则一个 DC 偏置就能伪造出"不平衡"
        const double varI = std::max(0.0, sumSqI_ / n - s.dcI * s.dcI);
        const double varQ = std::max(0.0, sumSqQ_ / n - s.dcQ * s.dcQ);
        const double rI = std::sqrt(varI), rQ = std::sqrt(varQ);
        if (rI > 1e-9 && rQ > 1e-9) {
            s.iqImbalanceDb = 20.0 * std::log10(rI / rQ);
            s.hasIqStats = true;
        }
    }

    double histSum = 0.0;
    for (int k = 0; k < kHealthBuckets; ++k) histSum += hist_[k];
    if (histSum > 0.0)
        for (int k = 0; k < kHealthBuckets; ++k) s.hist[k] = hist_[k] / histSum;

    s.clipping = s.clipFraction > 0.0005;             // 0.05% 起就提一句
    s.dcOffset = std::abs(s.dcI) > kDcWarn || std::abs(s.dcQ) > kDcWarn;
    s.iqImbalance = s.hasIqStats && std::abs(s.iqImbalanceDb) > kIqWarnDb;
    s.quietOrFlat = s.rms < kQuietRms;
    return s;
}

}  // namespace ss
