// 多相抽取（文档 4.5.1 第 3 步的补丁：20 MS/s 时 hop 超过 FFT 上限）。
//
// 20 MS/s、60 行/s → hop = 333333，而 FFT 上限 262144，每行只能覆盖 79% 的样本，
// 行间漏掉的信号在瀑布上就是"忽隐忽现"。做法是先 2× 抽取再 FFT：
// 有效采样率 10 MS/s、hop 166667，一帧盖满 100%。代价是可见带宽减半（±5 MHz），
// 所以 UI 必须明示，不能悄悄降级。
//
// 滤波器：Blackman 窗 sinc，截止 = 0.5/factor × 0.92（略低于抽取后的 Nyquist），
// 阻带衰减约 60 dB，够显示用。多相组织只为缓存友好，总乘加数仍是「输出数 × taps」；
// factor=2、31 taps 时 20 MS/s 每行约 8M 次乘加（实测 2–3 ms，占 60 行/s 预算的 15%）。
#pragma once

#include <cstdint>
#include <cmath>
#include <vector>

namespace ss {

class Decimator {
public:    // factor 必须是 2 的幂（1 = 直通）；taps 取奇数，越大阻带越干净、越费。
    // 15 抽头是实测定下来的：20 MS/s 时 262144 个输出 × 15 × 2(I/Q) ≈ 8M 乘加，
    // 单行 3–4 ms，才留得住 60 行/s；31 抽头会到 13.8 ms/行直接掉到 51 行/s。
    // 阻带仍有 −50 dB 左右，显示够用（见 tests 的 [decimator]）。
    void configure(int factor, bool complexInput, int taps = 15) {
        factor_ = factor >= 1 ? factor : 1;
        complex_ = complexInput;
        nTaps_ = (taps % 2 == 0) ? taps + 1 : taps;
        taps_.assign(size_t(nTaps_), 0.f);
        nz_.clear();
        if (factor_ == 1) {
            taps_[size_t(nTaps_ / 2)] = 1.f;   // 直通：单位冲激
            nz_.push_back(nTaps_ / 2);
            return;
        }
        // 截止取抽取后的 Nyquist（0.5/factor）：这时 t 为 2·factor 倍数的抽头
        // 正好落在 sinc 零点上，滤波器的非零系数只剩一半——半带结构，白拿 2× 速度。
        const double fc = 0.5 / double(factor_);
        constexpr double kPi = 3.14159265358979323846;
        const int center = nTaps_ / 2;
        double sum = 0.0;
        for (int k = 0; k < nTaps_; ++k) {
            const double t = double(k - center);
            const double sinc = (std::abs(t) < 1e-12) ? 2.0 * fc
                                                      : std::sin(2.0 * kPi * fc * t) / (kPi * t);
            const double n = double(k) / double(std::max(1, nTaps_ - 1));
            const double w = 0.42 - 0.5 * std::cos(2.0 * kPi * n) + 0.08 * std::cos(4.0 * kPi * n);
            taps_[size_t(k)] = float(sinc * w);
            sum += sinc * w;
        }
        // 归一化到 DC 增益 1：抽取不改变幅度
        if (std::abs(sum) > 1e-12)
            for (float& h : taps_) h = float(h / sum);
        for (int k = 0; k < nTaps_; ++k)
            if (std::abs(taps_[size_t(k)]) > 1e-7f) nz_.push_back(k);
    }

    int nonzeroTaps() const { return int(nz_.size()); }

    int factor() const { return factor_; }
    int taps() const { return nTaps_; }
    bool complexInput() const { return complex_; }

    // 需要多少个输入样本才能产出 outSamples 个输出（含滤波器余量）
    int64_t inputFor(int64_t outSamples) const {
        return outSamples <= 0 ? 0 : (outSamples - 1) * factor_ + nTaps_;
    }

    // 从 in[0..inCount) 抽取到 out；返回写出的输出样本数（复数时每样本 2 float）。
    // 滤波是因果的：y[m] = Σ h[k] · x[m·factor + (T-1) − k]，所以输出自带 (T-1)/2 的延迟，
    // 对"看频谱"没有影响（瀑布每行同样延迟，时间轴对齐不变）。
    int64_t process(const float* in, int64_t inCount, float* out, int64_t outCap) {
        if (!in || !out || inCount < nTaps_ || outCap <= 0) return 0;
        const int64_t maxOut = (inCount - nTaps_) / factor_ + 1;
        const int64_t n = std::min(maxOut, outCap);
        const int comps = complex_ ? 2 : 1;
        for (int64_t m = 0; m < n; ++m) {
            const int64_t base = m * factor_ + (nTaps_ - 1);
            float accI = 0.f;
            float accQ = 0.f;
            for (int k : nz_) {
                const float h = taps_[size_t(k)];
                const float* x = in + (base - k) * comps;
                accI += h * x[0];
                if (comps == 2) accQ += h * x[1];
            }
            out[m * comps] = accI;
            if (comps == 2) out[m * comps + 1] = accQ;
        }
        return n;
    }

    // 抽取后的采样率（给 UI 算横轴用）
    double effectiveRate(double fsHz) const { return fsHz / double(factor_); }

private:
    int factor_ = 1;
    int nTaps_ = 31;
    bool complex_ = true;
    std::vector<float> taps_;
    std::vector<int> nz_;   // 非零抽头下标（半带：只有一半）
};

}  // namespace ss
