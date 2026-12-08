// 最近 N 帧的滚动统计（dB 值）。平均在功率域做——与 TraceBank 的平均迹线同口径，
// 否则 −20 dB 与 −40 dB 两帧的"平均"会是 −30 dB（算术平均），实际功率均值是 −23 dB。
#pragma once

#include <cmath>
#include <deque>

namespace ss {

class FrameStats {
public:
    explicit FrameStats(int window = 60) : window_(window < 1 ? 1 : window) {}

    void push(double v) {
        q_.push_back(v);
        while (int(q_.size()) > window_) q_.pop_front();
    }
    void reset() { q_.clear(); }
    void setWindow(int w) {
        window_ = w < 1 ? 1 : w;
        while (int(q_.size()) > window_) q_.pop_front();
    }

    int window() const { return window_; }
    int count() const { return int(q_.size()); }
    bool empty() const { return q_.empty(); }
    double last() const { return q_.empty() ? 0.0 : q_.back(); }

    // 功率域平均：10log10( mean(10^(v/10)) )
    double mean() const {
        if (q_.empty()) return 0.0;
        double sum = 0.0;
        for (double v : q_) sum += std::pow(10.0, v / 10.0);
        return 10.0 * std::log10(sum / double(q_.size()));
    }
    double maxDb() const {
        if (q_.empty()) return 0.0;
        double m = q_.front();
        for (double v : q_) m = v > m ? v : m;
        return m;
    }
    double minDb() const {
        if (q_.empty()) return 0.0;
        double m = q_.front();
        for (double v : q_) m = v < m ? v : m;
        return m;
    }
    double spreadDb() const { return empty() ? 0.0 : maxDb() - minDb(); }

    // 占空比：这一串里有多少比例超过阈值（比如噪声底 + 8 dB）
    double percentAbove(double thresholdDb) const {
        if (q_.empty()) return 0.0;
        int hit = 0;
        for (double v : q_)
            if (v > thresholdDb) ++hit;
        return double(hit) / double(q_.size());
    }

private:
    std::deque<double> q_;
    int window_ = 60;
};

}  // namespace ss
