#include "dsp/SpectrumAnalyzer.hpp"

#include <algorithm>
#include <cmath>

extern "C" {
#include "pocketfft.h"
}

namespace ss {

namespace {
constexpr double kPi = 3.14159265358979323846;
}  // namespace

double windowCoherentGain(WindowType t) {
    switch (t) {
        case WindowType::Rectangular: return 1.0;
        case WindowType::Hann: return 0.5;
        case WindowType::BlackmanHarris:
            // 4 项 Blackman-Harris 的系数和
            return 0.35875;
    }
    return 1.0;
}

SpectrumAnalyzer::SpectrumAnalyzer(int fftN, int columns, WindowType win)
    : fftN_(fftN < 16 ? 16 : fftN),
      columns_(columns < 1 ? 1 : columns),
      type_(win),
      coherentGain_(windowCoherentGain(win)) {
    // 列宽取整：fftN 未必能被 columns 整除，多出来的 bin 归到最后一列
    binsPerCol_ = std::max(1, fftN_ / columns_);
    plan_ = make_cfft_plan(size_t(fftN_));
    fftBuf_.assign(size_t(2) * size_t(fftN_), 0.0);
    colDb_.assign(size_t(columns_), -200.f);
    colPow_.assign(size_t(columns_), 0.0);
    scratch_.assign(size_t(columns_), -200.f);
    buildWindow();
    enbw_ = noiseBandwidthBins();
}

SpectrumAnalyzer::~SpectrumAnalyzer() {
    if (plan_) destroy_cfft_plan(static_cast<cfft_plan>(plan_));
}

void SpectrumAnalyzer::buildWindow() {
    window_.assign(size_t(fftN_), 1.0);
    if (type_ == WindowType::Rectangular) return;
    const double denom = double(fftN_ - 1);
    for (int i = 0; i < fftN_; ++i) {
        const double t = 2.0 * kPi * double(i) / denom;
        if (type_ == WindowType::Hann) {
            window_[size_t(i)] = 0.5 - 0.5 * std::cos(t);
        } else {
            window_[size_t(i)] = 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2 * t) -
                                 0.01168 * std::cos(3 * t);
        }
    }
}

void SpectrumAnalyzer::resetAutoRange() {
    autoRangeInit_ = false;
    dbMin_ = -120.f;
    dbMax_ = -20.f;
}

bool SpectrumAnalyzer::process(const float* iq, int64_t availableSamples, bool complexInput,
                              uint8_t* outRow) {
    if (!iq || !outRow || availableSamples < fftN_) return false;

    const int comps = complexInput ? 2 : 1;
    for (int i = 0; i < fftN_; ++i) {
        const size_t s = size_t(i) * size_t(comps);
        const double w = window_[size_t(i)];
        fftBuf_[size_t(2) * size_t(i)] = double(iq[s]) * w;
        fftBuf_[size_t(2) * size_t(i) + 1] = complexInput ? double(iq[s + 1]) * w : 0.0;
    }
    cfft_forward(static_cast<cfft_plan>(plan_), fftBuf_.data(), 1.0);

    // 幅度归一化：除以 fftN 与窗的一致增益，正弦满量程读数 = 0 dBFS
    const double norm = 1.0 / (double(fftN_) * coherentGain_);

    // 列 → bin 的映射。
    // 复信号：列覆盖 -fs/2…+fs/2，列 c 的 bin 起点 = c*perCol - fftN/2
    // 实信号：单边谱 0…fs/2，只有 fftN/2 个 bin 可用，所以每列分到 (fftN/2)/columns 个 bin
    //        （早期写成 perCol*2，等于把 2×fftN 的宽度铺到 fftN/2 个 bin 上，后半段全在绕圈，
    //         已经用 golden vector 的 DC/单音落列钉死）
    const int realSpan = std::max(1, (fftN_ / 2) / columns_);
    const int span = complexInput ? binsPerCol_ : realSpan;
    const int64_t origin = complexInput ? -(fftN_ / 2) : 0;

    float peak = -400.f;
    int peakCol = 0;
    for (int c = 0; c < columns_; ++c) {
        const int64_t start = origin + int64_t(c) * span;
        const int64_t stop = (c == columns_ - 1) ? (complexInput ? fftN_ / 2 : fftN_ / 2)
                                                 : start + span;
        float best = -400.f;
        double pow = 0.0;
        for (int64_t k = start; k < stop; ++k) {
            int64_t idx = k;
            if (idx < 0) idx += fftN_;          // 环形：负频率折到高半区
            if (idx >= fftN_) idx -= fftN_;
            const double re = fftBuf_[size_t(2) * size_t(idx)];
            const double im = fftBuf_[size_t(2) * size_t(idx) + 1];
            // 实信号单边谱：除 DC 与 Nyquist 外幅度乘 2（文档 1.4 / 4.5.2），
            // 否则同一条正弦在实/复两种输入下差 6 dB
            const double side = complexInput ? 1.0 : ((k == 0 || k == fftN_ / 2) ? 1.0 : 2.0);
            const double mag = std::sqrt(re * re + im * im) * norm * side;
            const float db = float(20.0 * std::log10(mag + 1e-20));
            if (db > best) best = db;
            // 列积分功率：除以 ENBW 之后，"功率和"对单音（得 A²）与噪声（得总功率）都成立
            pow += mag * mag;
        }
        colDb_[size_t(c)] = best;
        colPow_[size_t(c)] = pow / (enbw_ > 0.0 ? enbw_ : 1.0);
        if (best > peak) {
            peak = best;
            peakCol = c;
        }
    }
    peakCol_ = peakCol;

    // 噪声底：20% 分位（与检测列表同口径）
    {
        scratch_ = colDb_;
        const size_t k = std::min(scratch_.size() - 1, size_t(0.20 * double(scratch_.size())));
        std::nth_element(scratch_.begin(), scratch_.begin() + long(k), scratch_.end());
        noiseDb_ = scratch_[k];
    }

    updateAutoRange();

    const float spanDb = std::max(1e-3f, dbMax_ - dbMin_);
    for (int c = 0; c < columns_; ++c) {
        const float t = (colDb_[size_t(c)] - dbMin_) / spanDb;
        outRow[c] = uint8_t(std::lround(255.f * std::clamp(t, 0.f, 1.f)));
    }

    ++frames_;
    return true;
}

void SpectrumAnalyzer::updateAutoRange() {
    // 早年用 1%/99% 分位直接当上下限，结果窗口只有十几 dB：2048 列里绝大多数是
    // 噪声，p99 也就比噪声高一点点，于是噪声自己被拉成整条彩虹，信号反而不突出。
    // 现在以噪声底为锚、按「峰值超出噪声多少」定窗口宽度，峰值恒定落在接近顶端。
    const float peak = framePeakDb();
    if (!autoRangeInit_) {
        noiseSm_ = noiseDb_;
        peakSm_ = peak;
        autoRangeInit_ = true;
    } else {
        noiseSm_ = noiseSm_ * 0.8f + noiseDb_ * 0.2f;
        peakSm_ = peakSm_ * 0.85f + peak * 0.15f;
    }
    const float span = std::clamp((peakSm_ - noiseSm_) * 1.4f, 12.f, 70.f);
    dbMin_ = noiseSm_ - 0.15f * span;
    dbMax_ = dbMin_ + span;
}

float SpectrumAnalyzer::framePeakDb() const {
    float m = -400.f;
    for (float v : colDb_) m = std::max(m, v);
    return m;
}

// 等效噪声带宽 ENBW（bin）= N·Σw² / (Σw)²。矩形窗 = 1，Blackman-Harris ≈ 2.004。
double SpectrumAnalyzer::noiseBandwidthBins() const {
    double sw = 0.0, sw2 = 0.0;
    for (double w : window_) {
        sw += w;
        sw2 += w * w;
    }
    if (!(sw > 0.0)) return 1.0;
    return double(fftN_) * sw2 / (sw * sw);
}

// 3 dB 带宽：以峰值列为起点向两边走，遇到第一个低于 peak−3 dB 的列就停下，
// 在相邻两列之间按 dB 线性插值得到亚列精度。峰值贴在带边时只算单侧，出来的
// 是"可见部分"而不是硬凑一个对称带宽。
float SpectrumAnalyzer::bandwidth3dBBins() const {
    if (colDb_.empty()) return 0.f;
    const int n = int(colDb_.size());
    const int pk = std::clamp(peakCol_, 0, n - 1);
    const float target = colDb_[size_t(pk)] - 3.0f;
    // 整帧都在 3 dB 内（例如满带噪声）时不报一个假带宽
    if (colDb_[size_t(pk)] <= -399.f) return 0.f;

    auto cross = [&](int from, int step) {
        // 返回跨过 target 的位置（列坐标），找不到就返回带宽边界
        double prevX = double(from);
        float prevV = colDb_[size_t(from)];
        int i = from + step;
        while (i >= 0 && i < n) {
            const float v = colDb_[size_t(i)];
            if (v <= target) {
                const double denom = double(prevV - v);
                const double f = denom > 1e-6 ? double(prevV - target) / denom : 0.0;
                return prevX + step * std::clamp(f, 0.0, 1.0);
            }
            prevX = double(i);
            prevV = v;
            i += step;
        }
        return prevX;
    };

    const double lo = cross(pk, -1);
    const double hi = cross(pk, +1);
    if (hi <= lo) return 0.f;
    return float(hi - lo);
}

// CNR：把 3 dB 带宽内的列功率（线性）加起来，扣掉"这些列本来就有的噪声"
// （列数 × 噪声底线性功率），再比噪声。口径与 4.5.2 一致，只是单位从 PSD×B
// 换成"每列一份"，两边同量纲，不用再乘 ENBW。
float SpectrumAnalyzer::cnrDb() const {
    if (colDb_.empty() || noiseDb_ <= -399.f) return -400.f;
    const int n = int(colDb_.size());
    const int pk = std::clamp(peakCol_, 0, n - 1);
    const float bw = bandwidth3dBBins();
    if (!(bw > 0.f)) return -400.f;
    int lo = int(std::floor(double(pk) - bw * 0.5));
    int hi = int(std::ceil(double(pk) + bw * 0.5));
    lo = std::clamp(lo, 0, n - 1);
    hi = std::clamp(hi, 0, n - 1);
    const int count = hi - lo + 1;
    if (count <= 0) return -400.f;

    const double noiseLin = std::pow(10.0, double(noiseDb_) / 10.0);
    double sum = 0.0;
    for (int i = lo; i <= hi; ++i) sum += std::pow(10.0, double(colDb_[size_t(i)]) / 10.0);
    const double sig = sum - noiseLin * double(count);
    if (!(sig > 0.0)) return -400.f;   // 低信噪比不给假数（4.5.2 的降级规则）
    return float(10.0 * std::log10(sig / (noiseLin * double(count))));
}

// 把 DSP 线程算好的一帧装进来（UI 侧镜像）。刻意不碰 plan_/window_/fftBuf_：
// 镜像不参与 process，只提供"同一份列数据"给测量函数，省掉一次 32k 点 FFT 之外
// 还要重建窗与计划的开销。
void SpectrumAnalyzer::loadFrame(const FrameSnapshot& f) {
    if (!f.valid || int(f.colDb.size()) != f.columns) return;
    fftN_ = f.fftN;
    columns_ = f.columns;
    binsPerCol_ = std::max(1, f.binsPerCol);
    colDb_ = f.colDb;
    colPow_ = f.colPow;
    dbMin_ = f.dbMin;
    dbMax_ = f.dbMax;
    noiseDb_ = f.noiseDb;
    noiseSm_ = f.noiseDb;
    peakSm_ = f.peakDb;
    peakCol_ = std::clamp(f.peakCol, 0, std::max(0, columns_ - 1));
    autoRangeInit_ = true;
    ++frames_;
}

// 占用带宽 OBW：找"包含 fraction 总功率的最短连续列区间"。
// 用双指针扫一遍（fraction 单调 → 起点右移时终点只会右移），O(n)，
// 不是"从峰值往两边加到 99%"——后者在双峰/宽带信号上会把两个峰之间的空档也算进去。
double SpectrumAnalyzer::obwBins(double fraction, int c0, int c1) const {
    if (colPow_.empty()) return 0.0;
    const int total = int(colPow_.size());
    int lo0 = c0 < 0 ? 0 : std::clamp(c0, 0, total - 1);
    int hi0 = c1 < 0 ? total - 1 : std::clamp(c1, 0, total - 1);
    if (hi0 < lo0) std::swap(lo0, hi0);
    const int n = hi0 - lo0 + 1;

    // 口径：给定列区间内、包含 99% 总功率的最短连续列区间。
    // 注意它把宽带噪声也算进"功率"——信噪比低时 OBW 会趋近区间宽度，
    // 这是这个定义本来的行为（不是 bug），文档 4.5.2 已写明。
    std::vector<double> p(colPow_.begin() + lo0, colPow_.begin() + hi0 + 1);
    double sumTotal = 0.0;
    for (double v : p) sumTotal += v;
    if (!(sumTotal > 0.0)) return 0.0;
    const double target = std::clamp(fraction, 0.01, 1.0) * sumTotal;

    double sum = 0.0;
    int bestLo = 0;
    int bestHi = n - 1;
    int lo = 0;
    for (int hi = 0; hi < n; ++hi) {
        sum += p[size_t(hi)];
        while (sum - p[size_t(lo)] >= target && lo < hi) {
            sum -= p[size_t(lo)];
            ++lo;
        }
        if (sum >= target && (hi - lo) < (bestHi - bestLo)) {
            bestLo = lo;
            bestHi = hi;
        }
    }
    // 列区间 → 列宽：两端各算半列，所以 N 列区间是 N 个列宽
    return double(bestHi - bestLo + 1);
}

// 信道功率：列区间内的积分功率（dBFS）。列数 × 每列功率，已按 ENBW 归一，
// 所以"整段选满"应当等于信号总功率（0 dBFS 复正弦 → 0.0 dB）。
double SpectrumAnalyzer::channelPowerDb(int c0, int c1) const {
    if (colPow_.empty()) return -400.0;
    const int n = int(colPow_.size());
    int lo = std::clamp(std::min(c0, c1), 0, n - 1);
    int hi = std::clamp(std::max(c0, c1), 0, n - 1);
    double sum = 0.0;
    for (int i = lo; i <= hi; ++i) sum += colPow_[size_t(i)];
    if (!(sum > 0.0)) return -400.0;
    return 10.0 * std::log10(sum);
}

}  // namespace ss
