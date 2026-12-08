#include "dsp/FileScanner.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ostream>

#include "core/FreqAxis.hpp"
#include "dsp/SpectrumAnalyzer.hpp"
#include "io/FlatFileSource.hpp"

namespace ss {

ScanReport FileScanner::scan(const std::string& path, const ScanParams& p,
                             const ProgressFn& progress) {
    ScanReport rep;
    const auto t0 = std::chrono::steady_clock::now();

    FlatFileSource src;
    std::string err;
    if (!src.open(path, err)) {
        rep.error = "打不开文件：" + err;
        return rep;
    }
    // raw 没有元数据时行距/频率都无从谈起，扫描前就拒绝，别扫出一张没法解释的表
    if (!src.isWav() && !src.isSigMf() && !src.hasSidecar()) {
        rep.error = "扫描只接受 wav / sigmf / 带边车的 raw";
        return rep;
    }
    const SampleFormat& fmt = src.format();
    const double fs = src.sampleRateHz() > 0 ? src.sampleRateHz() : 1.0e6;
    const int rowsPerSec = std::max(1, p.rowsPerSec);

    // 行距与 FFT 点数的取法跟播放链路一致：N 取不小于 hop 的最小 2 的幂，上限 fftMax
    const int64_t hop = std::max<int64_t>(1, std::llround(fs / rowsPerSec));
    int fftN = std::max(256, p.fftMin);
    while (fftN < hop && fftN < p.fftMax) fftN <<= 1;
    while (fftN > p.fftMax) fftN >>= 1;
    const int columns = std::max(64, p.columns);

    SpectrumAnalyzer an(fftN, columns, WindowType::BlackmanHarris);
    Detector det;
    DetectorConfig cfg;
    cfg.aboveNoiseDb = p.aboveNoiseDb;
    det.configure(cfg);

    const FreqAxis axis{src.centerHz(), fs, fmt.isComplex()};
    rep.loHz = axis.frequencyOfT(0.0);
    rep.hiHz = axis.frequencyOfT(1.0);
    rep.fftN = fftN;
    rep.centerHz = src.centerHz();
    rep.sampleRateHz = fs;
    rep.samples = src.sampleCount();

    const int64_t total = src.sampleCount();
    const int64_t fftSamples = int64_t(fftN) * (fmt.isComplex() ? 2 : 1);
    std::vector<float> buf(static_cast<size_t>(fftSamples));
    std::vector<uint8_t> row(static_cast<size_t>(columns));

    const int64_t rowsTotal = hop > 0 ? (total >= fftN ? (total - fftN) / hop + 1 : 0) : 0;
    // 进度节奏：小文件（几行）也得让 UI 有机会画进度条和取消，所以按总行数缩；
    // 大文件封顶 30 行一次（约 0.5 s），再密 UI 那边排队都来不及处理。
    const int64_t reportEvery = std::max<int64_t>(1, std::min<int64_t>(30, rowsTotal / 20));
    int64_t rowIdx = 0;
    int64_t lastReport = -reportEvery;
    for (int64_t pos = 0; pos + fftN <= total; pos += hop, ++rowIdx) {
        const int64_t got = src.readSamples(pos, fftN, buf.data(), buf.size());
        if (got < fftN) {
            rep.error = "读取中途结束（文件被截断？）";
            break;
        }
        if (an.process(buf.data(), got, fmt.isComplex(), row.data()))
            det.pushFrame(an.columnDb().data(), columns, rep.loHz, rep.hiHz, an.noiseFloorDb(),
                          rowIdx);
        // 每 reportEvery 行报一次进度
        if (progress && rowIdx - lastReport >= reportEvery) {
            lastReport = rowIdx;
            const double ms = double(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - t0)
                                         .count());
            if (!progress(rowIdx, rowsTotal, ms)) {
                rep.cancelled = true;
                ++rowIdx;   // 这一行已经算完了
                break;
            }
        }
    }

    rep.rows = rowIdx;
    rep.items = det.items();
    rep.elapsedMs = double(std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count());
    rep.ok = !rep.cancelled && rep.error.empty();
    return rep;
}

void writeBatchRows(std::ostream& os, const std::string& file, const ScanReport& rep,
                    double rowsPerSec) {
    const double rps = rowsPerSec > 0.0 ? rowsPerSec : 60.0;
    const auto oldPrecision = os.precision();   // 每个文件内部改了精度，出去要还原，
    // 否则下一行的 center_hz 会少两位小数（v3.5 的 batch_ui.csv 里抓到过）
    const auto head = [&](std::ostream& o) {
        o << file << ',' << rep.rows << ',' << rep.samples << ',' << rep.centerHz << ','
          << rep.sampleRateHz << ',' << rep.elapsedMs;
    };
    if (rep.items.empty()) {
        // 前 6 列有值，检测七列全空、frames 写 0：列数与表头严格对齐
        os.precision(oldPrecision);
        head(os);
        os << ",,,,,,0,,,\n";
        return;
    }
    for (const Detection& d : rep.items) {
        os.precision(oldPrecision);
        head(os);
        os.precision(3);
        os << ',' << d.peakHz << ',' << d.bandwidthHz() << ',' << d.peakDb << ',' << d.snrDb << ','
           << double(d.firstRow) / rps << ',' << double(d.lastRow) / rps << ',' << d.frames;
        os.precision(1);
        os << ',' << d.obwHz;
        os.precision(3);
        os << ',' << d.dutyCycle();
        os.precision(1);
        os << ',' << d.driftHz() << '\n';
    }
    os.precision(oldPrecision);
}

}  // namespace ss
