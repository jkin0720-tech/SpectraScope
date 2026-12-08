// 视图的频率范围：用「归一化列坐标」表示，与具体列数无关，频谱和瀑布共用同一份。
//
// lo/hi ∈ [0,1]，0 = 最左列（复信号是 -fs/2），1 = 最右列（+fs/2）。
// 之所以不用 Hz 也不用列号：
//   * 用 Hz 要跟着 centerHz 一起算，实/复信号的映射还不一样；
//   * 用列号则两个视图的列数一旦不同就得换算。
// 归一化之后，着色器和 QPainter 都只是线性插值，没有第二套口径。
#pragma once

#include <algorithm>
#include <cmath>

namespace ss {

struct ViewRange {
    double lo = 0.0;
    double hi = 1.0;

    double span() const { return hi - lo; }
    bool full() const { return lo <= 1e-9 && hi >= 1.0 - 1e-9; }
    bool operator==(const ViewRange& o) const {
        return std::abs(lo - o.lo) < 1e-12 && std::abs(hi - o.hi) < 1e-12;
    }
};

// 最小跨度：文档 2.7 规定到 16 bin 就停，再小就是假精度。
// fftBins = 满带宽对应的 bin 数（复信号 fftN，实信号 fftN/2）。
inline double minSpanForBins(int fftBins, double minBins = 16.0) {
    if (fftBins <= 0) return 1.0;
    return std::clamp(minBins / double(fftBins), 1e-6, 1.0);
}

// 以 anchor（归一化列位置，看得见的那个点）为不动点缩放。
// factor > 1 = 放大（跨度变小）；anchor 处的数据在屏幕上不动。
inline ViewRange zoomed(const ViewRange& r, double anchor, double factor, double minSpan) {
    const double cur = std::max(1e-12, r.span());
    const double want = cur / std::max(1e-6, factor);
    const double span = std::clamp(want, std::max(1e-9, minSpan), 1.0);
    const double a = std::clamp(anchor, 0.0, 1.0);
    double lo = a - (a - r.lo) * (span / cur);
    lo = std::clamp(lo, 0.0, std::max(0.0, 1.0 - span));
    return ViewRange{lo, lo + span};
}

// 平移：dT > 0 表示往高频（右）移；跨度不变，撞到边界就停住。
inline ViewRange panned(const ViewRange& r, double dT) {
    const double span = std::clamp(r.span(), 1e-9, 1.0);
    const double lo = std::clamp(r.lo + dT, 0.0, std::max(0.0, 1.0 - span));
    return ViewRange{lo, lo + span};
}

}  // namespace ss
