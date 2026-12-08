#include "dsp/Detector.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <ostream>

namespace ss {

int Detector::pushFrame(const float* colsDb, int columns, double loHz, double hiHz,
                        float noiseDb, int64_t row) {
    lastFrame_.clear();
    ++frames_;
    if (colsDb == nullptr || columns <= 0) return 0;

    const float thr = noiseDb + cfg_.aboveNoiseDb;
    lastThresholdDb_ = thr;

    const double span = hiHz - loHz;
    auto hzOfCol = [&](int i) {
        if (columns <= 1) return loHz + span * 0.5;
        return loHz + span * (static_cast<double>(i) + 0.5) / static_cast<double>(columns);
    };

    // 一段 = 连续 >= 阈值的列；允许单列凹口（频谱抖动会让一个峰中间掉一格）
    int i = 0;
    while (i < columns) {
        if (!(colsDb[i] >= thr)) { ++i; continue; }
        const int start = i;
        int holes = 0;
        int lastHit = i;
        while (i < columns) {
            if (colsDb[i] >= thr) { lastHit = i; holes = 0; }
            else if (++holes > 1) break;   // 连续两列掉下去才断开
            ++i;
        }
        const int end = lastHit;
        const int width = end - start + 1;
        if (width < cfg_.minColumns) continue;

        Detection d;
        d.columns = width;
        d.loHz = hzOfCol(start);
        d.hiHz = hzOfCol(end);
        d.thresholdDb = thr;
        d.noiseDb = noiseDb;
        d.firstRow = row;
        d.lastRow = row;
        d.frames = 1;
        int peakCol = start;
        for (int k = start; k <= end; ++k) {
            if (colsDb[k] > colsDb[peakCol]) peakCol = k;
        }
        d.peakHz = hzOfCol(peakCol);
        d.firstPeakHz = d.peakHz;
        d.peakDb = colsDb[peakCol];
        // 99% 功率占用带宽：段内列先转线性功率，再从两端一列一列砍掉弱的那头，
        // 直到剩下 ≥99%。比"按 -3 dB 点算"稳，宽带/双峰段也不会给出荒谬的窄值。
        {
            const double colHz = columns > 1 ? span / double(columns) : 0.0;
            int a = start, b = end;
            auto powAt = [&](int k) {
                const double db = double(colsDb[k]);
                return db < -300.0 ? 0.0 : std::pow(10.0, db / 10.0);
            };
            double total = 0.0;
            for (int k = start; k <= end; ++k) total += powAt(k);
            double left = total;
            // 关键：先算"砍掉之后还剩多少"，仍 ≥99% 才敢砍；一刀下去就跌破 99%
            // 的那列本身占比 >1%，必须留着，否则 OBW 会偏窄。
            while (a < b) {
                if (powAt(a) < powAt(b)) {
                    if (left - powAt(a) < 0.99 * total) break;
                    left -= powAt(a), ++a;
                } else {
                    if (left - powAt(b) < 0.99 * total) break;
                    left -= powAt(b), --b;
                }
            }
            d.obwHz = colHz * double(b - a + 1);

            // 信噪比 = 带内信号总功率 / 同样列数上的噪声功率（积分 SNR）。
            // 不取「峰值 − 噪声底」：那是单个 bin 的峰均比，窄带信号虚高、宽带信号虚低，
            // 换个 FFT 点数结论就变，不能叫信号的信噪比。积分口径下 FFT 越细越接近真值
            // （每个 bin 里的噪声更少），而"选的列数"与带宽一一对应，所以也随带宽公平。
            double pSig = 0.0;
            for (int k = a; k <= b; ++k) pSig += powAt(k);
            const double pNoise = double(b - a + 1) * std::pow(10.0, double(noiseDb) / 10.0);
            d.snrDb = pNoise > 1e-30 && pSig > 0.0
                          ? float(10.0 * std::log10(pSig / pNoise))
                          : (d.peakDb - noiseDb);
        }
        lastFrame_.push_back(d);
    }

    if (cfg_.crossFrameMerge) {
        for (const Detection& d : lastFrame_) merge(Detection(d));
    } else {
        for (const Detection& d : lastFrame_) items_.push_back(d);
    }

    // 表上限：留最强的，而不是最新的。噪声毛刺会持续产生单帧检出，
    // 按时间淘汰的话 8 秒就能把真信号挤出表（实测 64 条里一半是 −47 dB 的毛刺）。
    if (static_cast<int>(items_.size()) > cfg_.maxItems) {
        std::sort(items_.begin(), items_.end(),
                  [](const Detection& a, const Detection& b) { return a.peakDb > b.peakDb; });
        items_.resize(static_cast<size_t>(cfg_.maxItems));
    }
    consolidate();
    expire();
    return static_cast<int>(lastFrame_.size());
}

// 同一频率上可能长出两条（中间断过几行，各自又被后续帧续上）。这里按
// "峰值频率相差不到半个带宽、且命中时间接近" 合并，避免表里出现两行一样的频率。
void Detector::consolidate() {
    bool merged = true;
    while (merged) {
        merged = false;
        for (size_t i = 0; i < items_.size() && !merged; ++i) {
            for (size_t j = i + 1; j < items_.size(); ++j) {
                Detection& a = items_[i];
                Detection& b = items_[j];
                const double tol = 0.5 * std::max({a.bandwidthHz(), b.bandwidthHz(), 1.0});
                const bool sameFreq = std::abs(a.peakHz - b.peakHz) <= tol;
                const bool near = cfg_.stickyFrequencies || std::abs(a.lastRow - b.lastRow) <= cfg_.gapRows;
                if (!sameFreq || !near) continue;
                // 时间上更早的那条是主体
                Detection& keep = a.firstRow <= b.firstRow ? a : b;
                Detection& drop = a.firstRow <= b.firstRow ? b : a;
                keep.loHz = std::min(keep.loHz, drop.loHz);
                keep.hiHz = std::max(keep.hiHz, drop.hiHz);
                if (drop.peakDb > keep.peakDb) {
                    keep.peakDb = drop.peakDb;
                    keep.peakHz = drop.peakHz;
                }
                keep.firstRow = std::min(keep.firstRow, drop.firstRow);
                keep.lastRow = std::max(keep.lastRow, drop.lastRow);
                keep.frames += drop.frames;
                // 合并后 peakDb 可能是更强那一帧的，但重算"峰值−噪声"会把积分 SNR 抹掉。
                // 合并语义是"同一个信号"，那就保留两者中更好的那个信噪比。
                keep.snrDb = std::max(keep.snrDb, drop.snrDb);
                items_.erase(items_.begin() + long(j));
                merged = true;
                break;
            }
        }
    }
}

void Detector::merge(Detection&& d) {
    // 频率有重叠、且上次命中离现在不超过 gapRows，就认为是同一个信号
    for (Detection& it : items_) {
        const bool overlap = d.loHz <= it.hiHz && d.hiHz >= it.loHz;
        const bool near = cfg_.stickyFrequencies || (d.firstRow - it.lastRow <= cfg_.gapRows);
        if (!overlap || !near) continue;
        it.loHz = std::min(it.loHz, d.loHz);
        it.hiHz = std::max(it.hiHz, d.hiHz);
        if (d.peakDb > it.peakDb) {
            it.peakDb = d.peakDb;
            it.peakHz = d.peakHz;
        }
        it.columns = std::max(it.columns, d.columns);
        it.lastRow = d.lastRow;
        it.frames += 1;
        it.thresholdDb = d.thresholdDb;
        it.noiseDb = d.noiseDb;
        // 同一条信号的新一次命中：信噪比取历次里最好的（与合并策略一致，不能退化成峰均比）
        it.snrDb = std::max(it.snrDb, d.snrDb);
        return;
    }
    items_.push_back(d);
}

void Detector::expire() {
    // 只做「太久没命中就不再更新」的语义：行还在表里，但 frames/lastRow 会露出来。
    // 真正的清空由调用方按需要做（clear()），免得用户还在看的时候整表突然消失。
}

void writeDetectionRows(std::ostream& os, const std::vector<Detection>& items, int rowsPerSec) {
    const double rps = std::max(1, rowsPerSec);
    os.setf(std::ios::fixed);
    for (const Detection& d : items) {
        os.precision(1);
        os << d.peakHz << ',' << d.bandwidthHz() << ',';
        os.precision(2);
        os << double(d.peakDb) << ',' << double(d.snrDb) << ',';
        os.precision(3);
        os << double(d.firstRow) / rps << ',' << double(d.lastRow) / rps << ',';
        os << d.frames << ',';
        os.precision(1);
        os << d.obwHz << ',';
        os.precision(3);
        os << d.dutyCycle() << ',';
        os.precision(1);
        os << d.driftHz() << '\n';
    }
}

}  // namespace ss