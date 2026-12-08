// 解码吞吐基准：验证样点矩阵不只是正确，吞吐也要跟得上。
// 文档 6.2 B8 的前提是「其他格式的解码吞吐不低于 cf32 的 80%」。
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/SampleDecoder.hpp"

using namespace ss;

namespace {

double mbps(double bytes, double us) { return bytes / 1e6 / (us / 1e6); }

struct Outcome {
    const char* name;
    double msamples;  // 每秒百万样本
    double MBps;
};

template <class Fill>
Outcome run(SampleType type, int64_t samples, Fill fill) {
    SampleFormat f;
    f.type = type;
    const size_t srcBytes = size_t(requiredBytes(f, samples));
    std::vector<uint8_t> src(srcBytes);
    fill(src.data(), srcBytes);

    std::vector<float> out(size_t(samples) * (f.isComplex() ? 2 : 1));
    // 预热
    decodeToFloat(src.data(), src.size(), f, samples, out.data(), out.size());

    const int reps = 5;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < reps; ++i) {
        decodeToFloat(src.data(), src.size(), f, samples, out.data(), out.size());
    }
    const double us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() /
        reps;
    const double ms = double(samples) / 1e6 / (us / 1e6);
    return {nullptr, ms, mbps(double(srcBytes), us)};
}

}  // namespace

int main() {
    const int64_t samples = 4 * 1024 * 1024 / 8;  // 约 4 MB 源数据量级
    auto noise = [](uint8_t* p, size_t n) {
        uint32_t x = 123456789u;
        for (size_t i = 0; i < n; ++i) {
            x = x * 1664525u + 1013904223u;
            p[i] = uint8_t(x >> 24);
        }
    };

    struct Case {
        const char* name;
        SampleType type;
    };
    const Case cases[] = {
        {"ci16", SampleType::CI16}, {"cu8", SampleType::CU8},   {"cf32", SampleType::CF32},
        {"cf64", SampleType::CF64}, {"ci8", SampleType::CI8},   {"ci32", SampleType::CI32},
        {"ri16", SampleType::RI16}, {"ri24", SampleType::RI24},
    };

    const int64_t n = (samples / 8) * 8;
    double base = 0;
    printf("%-6s %10s %10s %8s\n", "type", "Msample/s", "MB/s", "vs cf32");
    for (const auto& c : cases) {
        const Outcome o = run(c.type, n, noise);
        if (std::strcmp(c.name, "cf32") == 0) base = o.msamples;
        printf("%-6s %10.1f %10.1f %7.0f%%\n", c.name, o.msamples, o.MBps,
               base > 0 ? o.msamples / base * 100.0 : 100.0);
    }
    printf("\n注：10 MS/s 回放需要 >=10 Msample/s；20 MS/s 需要 >=20。\n");
    return 0;
}
