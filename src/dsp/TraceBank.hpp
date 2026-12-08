// 迹线保活：当前 / 最大保持 / 最小保持 / 平均（文档 2.4）。
//
// 语义要点（踩过就会错的地方）：
//   * 平均必须在**功率域**做。dB 是对数，直接对 dB 取算术平均会把弱信号抬高、
//     强信号压低，实测两条 -10/-20 dB 的交替帧，dB 平均给 -15，功率平均给 -12.6。
//     文档 8.3 明写「功率平均必须在功率域做」，这里就照这个口径。
//   * 最大/最小保持是单调变换，dB 域直接比就是对的，不必来回换域。
//   * 什么时候清空由调用方决定：seek / 暂停 / 循环要保留，换 FFT、窗、检波、
//     采样率、样点类型时清空（文档 2.4）。
#pragma once

#include <cstdint>
#include <vector>

namespace ss {

class TraceBank {
public:
    // 列数变化时重建；调用即等于清空
    void reset(int columns);

    // 送入一帧（dBFS）。alpha 是平均迹线的指数系数，≈ 1/N 帧
    void update(const float* db, int columns, float alpha = 0.125f);

    // 清空保持值，但保留列数（等价于「参数没变，只是重新开始保持」）
    void clear();

    int columns() const { return columns_; }
    bool started() const { return started_; }

    const std::vector<float>& maxDb() const { return maxDb_; }
    const std::vector<float>& minDb() const { return minDb_; }
    // 平均迹线，已从功率域换回 dB
    const std::vector<float>& avgDb() const { return avgDb_; }
    // 平均迹线的线性功率（单测与后续 SNR 计算用）
    const std::vector<float>& avgPower() const { return avgPow_; }

private:
    int columns_ = 0;
    bool started_ = false;
    std::vector<float> maxDb_;
    std::vector<float> minDb_;
    std::vector<float> avgPow_;
    std::vector<float> avgDb_;
};

}  // namespace ss
