// M0-5：大文件读取/seek 压测（文档 4.8 / 9.2 M0-5）。
//
// 只测三件对 MVP 有约束的事：
//   1. 打开（头 + 元数据解析）耗时，以及首帧所需的第一次读块耗时 → 首帧 < 3 s
//   2. 任意位置 seek：随机挑 N 个位置，各读一块 → seek < 1 s
//   3. 顺序吞吐：从头到尾读一遍 → 8× 变速回放的余量
//
// 用法：
//   bench_seek <file> --format ci16 --rate 10e6 [--block-mb 4] [--seeks 24] [--full]
//
// --full 走完整文件（默认只读前 2 GB，避免每次跑都压 10 GB）。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "core/SampleFormat.hpp"
#include "io/FlatFileSource.hpp"

using namespace ss;

namespace {

struct Sample {
    double p50 = 0, p99 = 0, max = 0, mean = 0;
};

Sample summarize(std::vector<double> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto at = [&](double q) { return v[std::min(v.size() - 1, size_t(q * (v.size() - 1) + 0.5))]; };
    return {at(0.50), at(0.99), v.back(), sum / double(v.size())};
}

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);

    std::string path;
    std::string formatName = "ci16";
    double rate = 10e6;
    double blockMb = 4.0;
    int seeks = 24;
    bool full = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--format" && i + 1 < argc) formatName = argv[++i];
        else if (a == "--rate" && i + 1 < argc) rate = std::atof(argv[++i]);
        else if (a == "--block-mb" && i + 1 < argc) blockMb = std::atof(argv[++i]);
        else if (a == "--seeks" && i + 1 < argc) seeks = std::atoi(argv[++i]);
        else if (a == "--full") full = true;
        else if (!a.empty() && a[0] != '-') path = a;
    }
    if (path.empty()) {
        std::printf("用法: bench_seek <file> [--format ci16] [--rate 10e6] [--block-mb 4] [--seeks 24] [--full]\n");
        return 64;
    }

    // ---- 1) 打开 ----
    FlatFileSource src;
    std::string err;
    const double tOpen0 = nowMs();
    if (!src.open(path, err)) {
        std::printf("打开失败: %s\n", err.c_str());
        return 1;
    }
    if (!src.isWav() && !src.isSigMf()) {
        SampleFormat f;
        const auto t = SampleFormat::typeFromSigMf(formatName);
        if (!t) {
            std::printf("未知样点类型: %s\n", formatName.c_str());
            return 64;
        }
        f.type = *t;
        if (!src.setFormat(f, err)) {
            std::printf("参数不适用: %s\n", err.c_str());
            return 1;
        }
    }
    const double openMs = nowMs() - tOpen0;

    const int64_t total = src.sampleCount();
    const double gb = double(src.dataBytes()) / 1073741824.0;
    std::printf("\n-- 文件 --\n");
    std::printf("路径            : %s\n", src.path().c_str());
    std::printf("大小            : %.2f GB（%lld 字节），dataStart=%lld\n", gb,
                (long long)src.dataBytes(), (long long)src.dataStart());
    const std::string typeName(SampleFormat::typeToSigMf(src.format().type));
    std::printf("样点            : %s，%lld 个（%.1f s @ %.0f Hz）\n", typeName.c_str(),
                (long long)total, double(total) / std::max(1.0, rate), rate);
    std::printf("打开+解析耗时   : %.1f ms\n", openMs);
    std::printf("缓存状态        : 读数可能命中页面缓存（文件若刚生成尤其明显）；\n");
    std::printf("                  冷缓存结论需重启后复测，本机只能给这一档数据\n");

    // ---- 2) 首帧：第一次读块（够 32768 点 FFT 的两帧重叠） ----
    const int64_t fftN = 32768;
    std::vector<float> buf(size_t(2) * size_t(fftN + 32768));
    const double t0 = nowMs();
    const int64_t got = src.readSamples(0, fftN + 32768, buf.data(), buf.size());
    const double firstMs = nowMs() - t0;
    std::printf("\n-- 首帧 --\n");
    std::printf("首块读取        : %.1f ms（%lld 样本，冷/热缓存未区分）\n", firstMs, (long long)got);
    std::printf("打开→可出图     : %.1f ms（预算 3000 ms）  %s\n", openMs + firstMs,
                (openMs + firstMs) < 3000.0 ? "PASS" : "FAIL");

    // ---- 3) 随机 seek ----
    const int64_t blockBytes = int64_t(blockMb * 1048576.0);
    const int bytesPerSample = int(std::max(1.0, double(src.format().sampleBytes())));
    const int64_t blockSamples = std::max<int64_t>(fftN, blockBytes / int64_t(bytesPerSample));
    std::vector<float> seekBuf(size_t(blockSamples) * 2);
    std::vector<double> seekMs;
    std::mt19937 rng(20261206);
    std::uniform_int_distribution<int64_t> dist(0, std::max<int64_t>(0, total - blockSamples - 1));

    std::printf("\n-- 随机 seek（每块 %.0f MB，%d 次）--\n", blockMb, seeks);
    for (int i = 0; i < seeks; ++i) {
        const int64_t at = dist(rng);
        const double ti = nowMs();
        const int64_t g = src.readSamples(at, blockSamples, seekBuf.data(), seekBuf.size());
        seekMs.push_back(nowMs() - ti);
        if (g <= 0) std::printf("  seek@%lld 读到 0 个样本\n", (long long)at);
    }
    const auto sk = summarize(seekMs);
    std::printf("seek 耗时       : P50 %.1f ms / P99 %.1f ms / max %.1f ms（预算 1000 ms）\n",
                sk.p50, sk.p99, sk.max);

    // ---- 4) 顺序吞吐 ----
    const int64_t cap = full ? total : std::min<int64_t>(total, int64_t(2.0 * 1e9 / bytesPerSample));
    const int64_t chunkSamples = std::max<int64_t>(fftN, int64_t(8.0 * 1048576.0 / bytesPerSample));
    std::vector<float> seqBuf(size_t(chunkSamples) * 2);
    std::printf("\n-- 顺序读（%s）--\n", full ? "全文" : "前 2 GB");
    const double ts = nowMs();
    int64_t pos = 0;
    int64_t readSamplesTotal = 0;
    while (pos < cap) {
        const int64_t n = std::min<int64_t>(chunkSamples, cap - pos);
        const int64_t g = src.readSamples(pos, n, seqBuf.data(), seqBuf.size());
        if (g <= 0) break;
        readSamplesTotal += g;
        pos += g;
    }
    const double seqMs = nowMs() - ts;
    const double mbPerSec = double(readSamplesTotal) * double(bytesPerSample) / 1048576.0 /
                            std::max(1e-9, seqMs / 1000.0);
    const double samplesPerSec = double(readSamplesTotal) / std::max(1e-9, seqMs / 1000.0);
    std::printf("顺序吞吐        : %.0f MB/s，%.1f Msample/s（%lld 样本 / %.0f ms）\n", mbPerSec,
                samplesPerSec / 1e6, (long long)readSamplesTotal, seqMs);
    // 8× 变速：8 倍采样率换算成字节率
    const double rateFor8x = samplesPerSec / 8.0;
    std::printf("8× 变速可支撑   : 最高 %.1f Msample/s 源（8× = %.0f MB/s）\n", rateFor8x / 1e6,
                8.0 * rateFor8x * double(bytesPerSample) / 1048576.0);

    const bool seekOk = sk.p99 < 1000.0;
    const bool firstOk = (openMs + firstMs) < 3000.0;
    std::printf("\n-- 判定 --\n");
    std::printf("首帧 < 3 s      : %s\n", firstOk ? "PASS" : "FAIL");
    std::printf("seek P99 < 1 s  : %s\n", seekOk ? "PASS" : "FAIL");
    std::printf("结论            : %s\n", (firstOk && seekOk) ? "M0-5 通过" : "M0-5 未达标");
    return (firstOk && seekOk) ? 0 : 3;
}
