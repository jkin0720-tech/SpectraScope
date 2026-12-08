#include "dsp/TraceBank.hpp"

#include <algorithm>
#include <cmath>

namespace ss {

namespace {
constexpr float kFloorDb = -300.f;   // 与 SpectrumAnalyzer 的 log 下限对齐
constexpr float kFloorPow = 1e-30f;
}  // namespace

void TraceBank::reset(int columns) {
    columns_ = columns < 0 ? 0 : columns;
    started_ = false;
    maxDb_.assign(size_t(columns_), kFloorDb);
    minDb_.assign(size_t(columns_), 1e30f);
    avgPow_.assign(size_t(columns_), 0.f);
    avgDb_.assign(size_t(columns_), kFloorDb);
}

void TraceBank::clear() {
    started_ = false;
    std::fill(maxDb_.begin(), maxDb_.end(), kFloorDb);
    std::fill(minDb_.begin(), minDb_.end(), 1e30f);
    std::fill(avgPow_.begin(), avgPow_.end(), 0.f);
    std::fill(avgDb_.begin(), avgDb_.end(), kFloorDb);
}

void TraceBank::update(const float* db, int columns, float alpha) {
    if (!db || columns <= 0) return;
    if (columns_ != columns) reset(columns);

    const float a = std::clamp(alpha, 1e-4f, 1.f);
    const bool first = !started_;

    for (int c = 0; c < columns; ++c) {
        const float v = db[c];
        const size_t i = size_t(c);

        maxDb_[i] = std::max(maxDb_[i], v);
        minDb_[i] = std::min(minDb_[i], v);

        // dB → 线性功率（dB 的定义是 20log10(幅度)，功率是幅度平方）
        const float p = v < kFloorDb ? kFloorPow : std::pow(10.f, v * 0.1f);
        if (first)
            avgPow_[i] = p;
        else
            avgPow_[i] = avgPow_[i] * (1.f - a) + p * a;

        avgDb_[i] = avgPow_[i] <= kFloorPow ? kFloorDb : 10.f * std::log10(avgPow_[i]);
    }
    started_ = true;
}

}  // namespace ss
