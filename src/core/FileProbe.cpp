#include "core/FileProbe.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

#include "core/SampleDecoder.hpp"
#include "io/FlatFileSource.hpp"

namespace ss {
namespace {

double toDb(double x) { return 20.0 * std::log10(std::max(1e-12, x)); }

}  // namespace

double ProbeStats::peakDb() const { return toDb(peak); }
double ProbeStats::rmsDb() const { return toDb(rms); }

void appendProbeWarnings(FileProbeResult& r) {
    const ProbeStats& s = r.stats;
    r.warnings.clear();
    if (s.samples <= 0) {
        r.warnings.emplace_back("没读到样本：文件可能是空的，或样点类型与文件长度对不上");
        return;
    }

    if (s.clipPct > 1.0) {
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "削波 %lld 个样本（%.1f%%）：贴着满量程。增益过高，或样点类型被当成浮点读了整数",
                      (long long)std::llround(s.clipPct / 100.0 * double(s.samples)), s.clipPct);
        r.warnings.emplace_back(buf);
    }
    if (std::abs(s.dcI) > 0.01 || std::abs(s.dcQ) > 0.01) {
        char buf[256];
        std::snprintf(buf, sizeof buf, "直流偏置 I=%+.4f / Q=%+.4f（超过 ±0.01）：多半是字节序或对齐错了",
                      s.dcI, s.dcQ);
        r.warnings.emplace_back(buf);
    }
    if (r.fmt.isComplex() && std::abs(s.iqImbalanceDb) > 1.0) {
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "I/Q 幅度不平衡 %.1f dB（超过 1 dB）：可能把实信号当复信号读了，或两路增益不一致",
                      s.iqImbalanceDb);
        r.warnings.emplace_back(buf);
    }
    if (s.rms < 1e-4) {
        r.warnings.emplace_back("样本几乎全零（RMS 低于 −80 dBFS）：样点类型多半猜错了——" 
                                "当浮点读了整数，或偏移/步长指到了空段");
    } else if (r.fmt.isFloat() && s.rms > 0.5) {
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "按浮点读出的 RMS 高达 %.1f dBFS：真实数据可能不是浮点，试 ci16/cu8 对比一下",
                      s.rmsDb());
        r.warnings.emplace_back(buf);
    }
    if (!r.formatFromMeta) {
        r.warnings.emplace_back("类型是按 ci16 猜的（文件没有 WAV/SigMF/边车元数据）：请对照波形确认");
    }
}

std::string probeVerdict(const FileProbeResult& r) {
    char buf[256];
    if (r.stats.samples <= 0) return "没读到样本";
    if (r.warnings.empty()) {
        std::snprintf(buf, sizeof buf, "参数看起来正常：峰值 %.1f dBFS / RMS %.1f dBFS",
                      r.stats.peakDb(), r.stats.rmsDb());
        return buf;
    }
    std::snprintf(buf, sizeof buf, "有 %d 项可疑，重点看：%s", int(r.warnings.size()),
                  r.warnings.front().c_str());
    return buf;
}

bool probeFile(const std::string& path, SampleType type, bool typeSpecified, FileProbeResult& out,
               std::string& err, int64_t statsSamples, int64_t waveSamples) {
    out = FileProbeResult{};
    out.path = path;

    FlatFileSource src;
    if (!src.open(path, err)) return false;

    out.formatFromMeta = src.isWav() || src.isSigMf() || src.hasSidecar();
    if (out.formatFromMeta) {
        // WAV/SigMF/边车已经把格式设好了，不再覆盖
        out.fmt = src.format();
    } else {
        SampleFormat f;
        f.type = typeSpecified ? type : SampleType::CI16;
        if (!src.setFormat(f, err)) return false;
        out.fmt = src.format();
    }

    out.sampleCount = src.sampleCount();
    out.dataBytes = src.dataBytes();
    out.sampleRateHz = src.sampleRateHz() > 0 ? src.sampleRateHz() : 1e6;
    out.centerHz = src.centerHz();
    out.durationSec = out.sampleRateHz > 0 ? double(out.sampleCount) / out.sampleRateHz : 0.0;

    const int64_t nStats = statsSamples > 0 ? statsSamples : 8192;
    const int64_t nWave = waveSamples > 0 ? waveSamples : 1024;
    const int64_t want = std::min<int64_t>(std::max(nStats, nWave), out.sampleCount);
    if (want <= 0) {
        appendProbeWarnings(out);
        return true;
    }

    const int64_t bytes = requiredBytes(out.fmt, want);
    if (bytes <= 0 || bytes > (int64_t(1) << 26)) {
        err = "样本跨度异常（stride/planar 组合过大），无法试读";
        return false;
    }
    const int64_t off = src.byteOffsetOfSample(0);
    if (off < 0) {
        err = "起始偏移越界";
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(bytes));
    std::ifstream in(src.dataFilePath(), std::ios::binary);
    if (!in) {
        err = "打不开数据文件：" + src.dataFilePath();
        return false;
    }
    in.seekg(std::streamoff(off));
    in.read(reinterpret_cast<char*>(raw.data()), std::streamsize(bytes));
    const auto got = in.gcount();
    if (got <= 0) {
        err = "数据区读不到字节";
        return false;
    }

    // 魔数嗅探：选错文件（截图、PDF、Office 文档）时按采样读也能"成功"，
    // 但画出来是一堆无意义的削波噪声——直接说不像数据，别让人误判硬件。
    if (!out.formatFromMeta) {
        struct Sig { const char* bytes; size_t len; const char* what; };
        static const Sig kBad[] = {
            {"\x89PNG\r\n", 6, "PNG 图片"},
            {"\xFF\xD8\xFF", 3, "JPEG 图片"},
            {"GIF89a", 6, "GIF 图片"},
            {"PK\x03\x04", 4, "ZIP / Office 文档"},
            {"%PDF-", 5, "PDF 文档"},
        };
        for (const Sig& sg : kBad) {
            if (size_t(got) >= sg.len && std::memcmp(raw.data(), sg.bytes, sg.len) == 0) {
                err = std::string("这像是") + sg.what + "，不像采样数据；请确认选的是 .ci16/.cf32 之类的原始 IQ 文件";
                return false;
            }
        }
    }

    std::vector<float> f(static_cast<size_t>(want) * (out.fmt.isComplex() ? 2 : 1));
    const auto dr = decodeToFloat(raw.data(), size_t(got), out.fmt, want, f.data(), f.size());
    f.resize(static_cast<size_t>(std::max<int64_t>(dr.floats, 0)));
    if (dr.floats <= 0) {
        appendProbeWarnings(out);
        return true;
    }

    // 波形：取前 nWave 个样本
    const int64_t perSample = out.fmt.isComplex() ? 2 : 1;
    const int64_t waveFloats = std::min<int64_t>(nWave * perSample, dr.floats);
    out.iq.assign(f.begin(), f.begin() + waveFloats);
    out.iqSamples = waveFloats / perSample;

    ProbeStats& s = out.stats;
    s.samples = dr.floats / perSample;
    double sumSqAll = 0.0, sumI = 0.0, sumQ = 0.0;
    int64_t clipped = 0;
    for (int64_t k = 0; k < s.samples; ++k) {
        const double iv = double(f[size_t(k * perSample)]);
        const double qv = perSample == 2 ? double(f[size_t(k * 2 + 1)]) : 0.0;
        sumI += iv;
        sumQ += qv;
        sumSqAll += iv * iv + (perSample == 2 ? qv * qv : 0.0);
        const double mag = perSample == 2 ? std::hypot(iv, qv) : std::abs(iv);
        s.peak = std::max(s.peak, mag);
        if (mag >= 0.9999) ++clipped;
    }
    const double n = double(s.samples);
    s.rms = std::sqrt(sumSqAll / (n * double(perSample)));
    s.dcI = sumI / n;
    s.dcQ = perSample == 2 ? sumQ / n : 0.0;
    s.clipPct = 100.0 * double(clipped) / n;

    if (perSample == 2) {
        // 去均值后再比 I/Q 幅度，否则一个直流偏置就能伪造出"不平衡"
        double si = 0.0, sq = 0.0;
        for (int64_t k = 0; k < s.samples; ++k) {
            const double di = double(f[size_t(k * 2)]) - s.dcI;
            const double dq = double(f[size_t(k * 2 + 1)]) - s.dcQ;
            si += di * di;
            sq += dq * dq;
        }
        const double ri = std::sqrt(si / n);
        const double rq = std::sqrt(sq / n);
        if (ri > 1e-9 && rq > 1e-9) s.iqImbalanceDb = 20.0 * std::log10(ri / rq);
    }

    appendProbeWarnings(out);
    return true;
}

}  // namespace ss
