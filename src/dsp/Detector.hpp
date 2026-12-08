// 信号检测：一帧频谱里「连续几列高于阈值」就是一个检出，再把它按频率跨帧合并。
//
// 刻意不碰 Qt / GL：阈值口径、连续列判定、跨帧合并、过期丢弃全部可在单测里钉死。
// 阈值一律取「噪声底 + N dB」，噪声底由 SpectrumAnalyzer 的分位数估计给，不在这里另算，
// 否则两处口径迟早会打架（文档 2.6.1）。
#pragma once

#include <cstdint>
#include <ostream>
#include <vector>

namespace ss {

struct Detection {
    double loHz = 0.0;        // 跨越阈值的连续列范围（首/末列中心，所以是"占了多少")
    double hiHz = 0.0;
    double peakHz = 0.0;      // 该范围内功率最大的列
    double firstPeakHz = 0.0; // 首次检出时的峰频——漂移的基准，合并时保持不变
    double obwHz = 0.0;       // 该段内 99% 功率所占的连续列宽度（本帧口径）
    float peakDb = -400.f;
    float thresholdDb = 0.f;  // 判定当时用的阈值
    float noiseDb = 0.f;
    float snrDb = 0.f;        // peakDb - noiseDb
    int columns = 0;          // 最后一次检出占了几列
    int64_t firstRow = 0;     // 首次出现的行号
    int64_t lastRow = 0;
    int frames = 0;           // 被命中的帧数（持续性的直接证据）

    double bandwidthHz() const { return hiHz > loHz ? hiHz - loHz : 0.0; }
    // 占空比 = 命中帧数 / 存活帧数（含中途的断点）。只命中过一帧时算 100%。
    double dutyCycle() const {
        const int64_t span = lastRow - firstRow + 1;
        if (span <= 0) return frames > 0 ? 1.0 : 0.0;
        const double v = double(frames) / double(span);
        return v > 1.0 ? 1.0 : v;
    }
    // 漂移：当前峰频相对首次检出的偏移（Hz）。合并时 peakHz 可能被更强的帧改写，
    // 所以它是"峰频整体漂了多远"，不是"某一帧的瞬时抖动"。
    double driftHz() const { return peakHz - firstPeakHz; }
};

struct DetectorConfig {
    float aboveNoiseDb = 8.0f;      // 阈值 = 噪声底 + 这个值
    int minColumns = 2;             // 连续这么多列才算，滤掉单列毛刺
    int maxItems = 64;              // 表上限，超了丢最弱的
    int gapRows = 6;               // 不粘频率时，允许断这么多行仍算同一条
    // 按频率粘住：同一频率后面再出现也并进同一条（铱星同一信道会反复突发，
    // 不粘的话 8 秒就能冒出几十行一模一样的频率）。关掉它就变成"一次突发一行"。
    bool stickyFrequencies = true;
    bool crossFrameMerge = true;
};

class Detector {
public:
    void configure(const DetectorConfig& c) { cfg_ = c; }
    const DetectorConfig& config() const { return cfg_; }

    // colsDb 是一整帧的列 dBFS；[loHz, hiHz] 是这些列覆盖的频率范围（等间隔列中心）。
    // noiseDb 是这一帧的噪声底估计。返回本帧独立检出的个数（未合并前）。
    int pushFrame(const float* colsDb, int columns, double loHz, double hiHz,
                  float noiseDb, int64_t row);

    void clear() { items_.clear(); }
    const std::vector<Detection>& items() const { return items_; }
    float lastThresholdDb() const { return lastThresholdDb_; }
    // 本帧的原始检出（每段一个），供频谱画频段括线；不跨帧合并
    const std::vector<Detection>& lastFrame() const { return lastFrame_; }
    int64_t frames() const { return frames_; }

private:
    void merge(Detection&& d);
    void consolidate();
    void expire();

    DetectorConfig cfg_;
    std::vector<Detection> items_;
    std::vector<Detection> lastFrame_;
    float lastThresholdDb_ = -400.f;
    int64_t frames_ = 0;
};

// 检测表 → CSV 数据行（不含元数据头）。UI 导出与全文件扫描共用同一份格式化，
// 免得两边列序/小数位慢慢长歪。
void writeDetectionRows(std::ostream& os, const std::vector<Detection>& items, int rowsPerSec);

}  // namespace ss