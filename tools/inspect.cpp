// 文件检查器（CLI）：打开 WAV / SigMF / raw，打印元数据、样本统计与一段 ASCII 波形预览。
// 用途：① 用真实文件验证解析是否对；② 文档 2.3.1「参数试读预览」与 2.3.5「数据健康」的雏形。
//
// 用法：
//   inspect <file> [选项]
//     --format ci16|cf32|...   raw 文件必填
//     --rate <Hz> --center <Hz>
//     --offset <bytes> --stride <n> --channels <n> --channel <idx>
//     --big-endian  --planar
//     --samples <n>            预览/统计取多少个样本（默认 65536）
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/SampleFormat.hpp"
#include "io/FlatFileSource.hpp"

using namespace ss;

namespace {

void usage() {
    std::printf(
        "用法: inspect <file> [--format ci16] [--rate 10000000] [--center 2450000000]\n"
        "                    [--offset 0] [--stride 1] [--channels 1] [--channel 0]\n"
        "                    [--big-endian] [--planar] [--samples 65536]\n");
}

bool needsValue(const char* arg) { return arg && arg[0] != '-'; }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 64;
    }

    FlatFileSource src;
    std::string err;
    std::string path;
    SampleFormat fmt;
    bool fmtGiven = false;
    double rate = 0, center = 0;
    int64_t preview = 65536;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--format" && i + 1 < argc) {
            const auto t = SampleFormat::typeFromSigMf(argv[++i]);
            if (!t) {
                std::printf("错误: 不支持的 --format %s\n", argv[i]);
                return 64;
            }
            fmt.type = *t;
            fmtGiven = true;
        } else if (a == "--rate" && i + 1 < argc) {
            rate = std::atof(argv[++i]);
        } else if (a == "--center" && i + 1 < argc) {
            center = std::atof(argv[++i]);
        } else if (a == "--offset" && i + 1 < argc) {
            fmt.byteOffset = std::atoll(argv[++i]);
        } else if (a == "--stride" && i + 1 < argc) {
            fmt.stride = std::atoi(argv[++i]);
        } else if (a == "--channels" && i + 1 < argc) {
            fmt.channels = std::atoi(argv[++i]);
        } else if (a == "--channel" && i + 1 < argc) {
            fmt.channelIndex = std::atoi(argv[++i]);
        } else if (a == "--big-endian") {
            fmt.bigEndian = true;
        } else if (a == "--planar") {
            fmt.planar = true;
        } else if (a == "--samples" && i + 1 < argc) {
            preview = std::atoll(argv[++i]);
        } else if (needsValue(argv[i])) {
            path = argv[i];
        } else {
            std::printf("错误: 未知选项 %s\n", argv[i]);
            return 64;
        }
    }

    if (path.empty()) {
        usage();
        return 64;
    }
    if (!src.open(path, err)) {
        std::printf("打开失败: %s\n", err.c_str());
        return 1;
    }

    if (!src.isWav() && !src.isSigMf()) {
        if (!fmtGiven) {
            std::printf("raw 文件需要用 --format 指定样点类型（如 --format ci16）\n");
            return 64;
        }
        if (!src.setFormat(fmt, err) && src.sampleCount() == 0) {
            std::printf("参数不适用: %s\n", err.c_str());
            return 1;
        }
    }

    const SampleFormat& f = src.format();
    const char* kind = src.isSigMf() ? "SigMF" : (src.isWav() ? "WAV" : "raw");

    std::printf("file        : %s\n", path.c_str());
    std::printf("来源        : %s\n", kind);
    const std::string_view typeName = SampleFormat::typeToSigMf(f.type);
    std::printf("样点类型    : %s%s%s%s\n", typeName.empty() ? "ri24(WAV)" : std::string(typeName).c_str(),
                f.isComplex() ? "（复）" : "（实）", f.bigEndian ? " 大端" : " 小端",
                f.planar ? " planar" : "");
    const double sr = src.sampleRateHz() > 0 ? src.sampleRateHz() : rate;
    const double cf = src.centerHz() > 0 ? src.centerHz() : center;
    std::printf("采样率      : %.6g Hz%s\n", sr, src.sampleRateHz() > 0 ? "" : "（外部指定/未知）");
    std::printf("中心频率    : %.6g Hz%s\n", cf, src.centerHz() > 0 ? "" : "（外部指定/未知）");
    std::printf("数据区      : %lld 字节\n", static_cast<long long>(src.dataBytes()));
    std::printf("样本数      : %lld\n", static_cast<long long>(src.sampleCount()));
    if (sr > 0) {
        std::printf("时长        : %.3f s\n", double(src.sampleCount()) / sr);
    }
    if (src.isSigMf()) {
        const auto& m = src.sigMf();
        if (!m.hw.empty()) std::printf("硬件        : %s\n", m.hw.c_str());
        if (!m.datetime.empty()) std::printf("采集时间    : %s\n", m.datetime.c_str());
        if (m.hasGain) std::printf("增益        : %.1f dB\n", m.gainDb);
        if (!m.antenna.empty()) std::printf("天线        : %s\n", m.antenna.c_str());
    }
    if (!err.empty()) std::printf("提示        : %s\n", err.c_str());

    // --- 样本统计与预览 ---
    if (preview <= 0 || src.sampleCount() == 0) return 0;
    if (preview > src.sampleCount()) preview = src.sampleCount();

    const size_t perSample = f.isComplex() ? 2 : 1;
    std::vector<float> buf(size_t(preview) * perSample);
    const int64_t got = src.readSamples(0, preview, buf.data(), buf.size());
    if (got <= 0) {
        std::printf("读取失败: 无法解码样本\n");
        return 1;
    }

    double peak = 0, sumSq = 0, sumI = 0, sumQ = 0;
    int64_t clipped = 0;
    for (int64_t i = 0; i < got; ++i) {
        const double iv = buf[size_t(i) * perSample];
        const double qv = perSample == 2 ? buf[size_t(i) * perSample + 1] : 0.0;
        sumI += iv;
        sumQ += qv;
        const double mag = perSample == 2 ? std::sqrt(iv * iv + qv * qv) : std::fabs(iv);
        if (perSample == 2 ? mag > peak : std::fabs(iv) > peak) peak = perSample == 2 ? mag : std::fabs(iv);
        sumSq += iv * iv + qv * qv;
        if (std::fabs(iv) >= 0.999 || std::fabs(qv) >= 0.999) ++clipped;
    }
    const double rms = std::sqrt(sumSq / double(got * perSample));
    std::printf("预览样本    : %lld（前 %.3f s）\n", static_cast<long long>(got),
                sr > 0 ? double(got) / sr : 0.0);
    std::printf("峰值/RMS    : %.4f / %.4f（%.1f / %.1f dBFS）\n", peak, rms,
                20 * std::log10(peak + 1e-12), 20 * std::log10(rms + 1e-12));
    std::printf("直流偏移    : I %.5f  Q %.5f\n", sumI / double(got),
                perSample == 2 ? sumQ / double(got) : 0.0);
    std::printf("削波样本    : %lld（%.3f%%）%s\n", static_cast<long long>(clipped),
                100.0 * double(clipped) / double(got),
                clipped > 0 ? "  <-- 采集可能饱和，谱会失真" : "");

    // ASCII 波形（取包络，最多 64 列）
    const int cols = 64;
    std::printf("包络预览    :\n");
    for (int c = 0; c < cols; ++c) {
        const int64_t from = got * c / cols;
        const int64_t to = got * (c + 1) / cols;
        double m = 0;
        for (int64_t i = from; i < to; ++i) {
            const double iv = buf[size_t(i) * perSample];
            const double qv = perSample == 2 ? buf[size_t(i) * perSample + 1] : 0.0;
            const double a = perSample == 2 ? std::sqrt(iv * iv + qv * qv) : std::fabs(iv);
            if (a > m) m = a;
        }
        const int bars = int(std::lround(m * 40));
        std::printf("  |");
        for (int b = 0; b < 40; ++b) std::putchar(b < bars ? '#' : ' ');
        std::printf("\n");
    }
    return 0;
}
