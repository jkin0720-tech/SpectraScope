// 标记模型（文档 2.6.1）：两个频率标记 M1/M2，外加它们的差值。
//
// 只存"归一化列位置 t"，不存 Hz：频率口径全在 core/FreqAxis，换文件/换缩放下标
// 只要重新算一遍就行，不会出现"标记存的是旧带宽的 Hz、新文件对不上"这种事。
// 纯 header、无 Qt 依赖，可单测。
#pragma once

#include <cmath>

namespace ss {

struct Marker {
    bool active = false;
    double t = 0.0;      // 归一化列位置 [0,1]
    // 频段标记的半宽（归一化，含两端总量，0 = 只有一条线）。
    // 存宽度而不是存 lo/hi：拖动时只改中心，宽度跟着走，语义稳定。
    double width = 0.0;
};

class MarkerModel {
public:
    static constexpr int kCount = 2;   // M1 / M2

    const Marker& at(int i) const { return m_[clampIdx(i)]; }
    bool active(int i) const { return m_[clampIdx(i)].active; }
    int activeCount() const { return (active(0) ? 1 : 0) + (active(1) ? 1 : 0); }

    void set(int i, double t) {
        const int k = clampIdx(i);
        m_[k].active = true;
        m_[k].t = std::clamp(t, 0.0, 1.0);
    }
    void clear(int i) { m_[clampIdx(i)] = Marker{}; }
    void clearAll() { m_[0] = m_[1] = Marker{}; }

    // 频段标记：宽度以中心对称，两侧都夹在 [0,1] 里
    void setWidth(int i, double w) { m_[clampIdx(i)].width = std::clamp(w, 0.0, 1.0); }
    bool hasWidth(int i) const { return m_[clampIdx(i)].width > 0.0; }
    double bandLo(int i) const {
        const Marker& k = m_[clampIdx(i)];
        return std::clamp(k.t - 0.5 * k.width, 0.0, 1.0);
    }
    double bandHi(int i) const {
        const Marker& k = m_[clampIdx(i)];
        return std::clamp(k.t + 0.5 * k.width, 0.0, 1.0);
    }

    // 下一个该放的标记位：M1 空就放 M1，否则 M2，两个都占着就覆盖 M2（M1 当基准不动）。
    // 这是文档 2.6.1 的"单击放 M1、再点放 M2"之后继续点击的自然行为。
    int nextSlot() const {
        if (!active(0)) return 0;
        return 1;
    }

    bool hasDelta() const { return active(0) && active(1); }
    // 归一化列差（正数 = M2 在 M1 右侧）
    double deltaT() const { return hasDelta() ? (m_[1].t - m_[0].t) : 0.0; }
    // 中间的归一化列位置，用来放 Δ 标签
    double midT() const { return hasDelta() ? 0.5 * (m_[0].t + m_[1].t) : 0.0; }

private:
    static int clampIdx(int i) { return (i <= 0) ? 0 : 1; }
    Marker m_[kCount];
};

}  // namespace ss
