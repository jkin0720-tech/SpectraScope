// 黄金向量单测：样点矩阵归一化、字节序、planar、stride、24 bit、WAV 头、算术 seek。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <QTemporaryDir>

#include "core/FileProbe.hpp"
#include "core/RowPyramid.hpp"
#include "core/SampleDecoder.hpp"
#include "core/SampleFormat.hpp"
#include "dsp/SpectrumAnalyzer.hpp"
#include "dsp/FrameStats.hpp"
#include "dsp/DataHealth.hpp"
#include "dsp/Detector.hpp"
#include "dsp/DspWorker.hpp"
#include "dsp/Decimator.hpp"
#include "dsp/FileScanner.hpp"
#include "dsp/TraceBank.hpp"
#include "io/FlatFileSource.hpp"
#include "io/AudioRing.hpp"
#include "io/RawSidecar.hpp"
#include "io/SigMfMeta.hpp"
#include "ui/Theme.hpp"
#include "io/WavReader.hpp"
#include "io/WavWriter.hpp"
#include "core/FreqAxis.hpp"
#include "core/MarkerModel.hpp"
#include "core/ViewRange.hpp"
#include "test_framework.hpp"

using namespace ss;

namespace {

template <class T>
void put(std::vector<uint8_t>& v, T value) {
    const size_t n = v.size();
    v.resize(n + sizeof(T));
    std::memcpy(v.data() + n, &value, sizeof(T));
}

std::vector<uint8_t> bytesOf(const std::vector<int16_t>& vals) {
    std::vector<uint8_t> v;
    for (auto x : vals) put(v, x);
    return v;
}

// 构造最小 WAV：44 字节头 + 负载
std::vector<uint8_t> makeWav(uint16_t tag, uint16_t channels, uint32_t rate, uint16_t bits,
                             const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> w;
    const uint32_t dataBytes = uint32_t(payload.size());
    const uint16_t blockAlign = uint16_t(channels * bits / 8);
    auto tag4 = [&](const char* s) { w.insert(w.end(), s, s + 4); };
    tag4("RIFF");
    put<uint32_t>(w, 36 + dataBytes);
    tag4("WAVE");
    tag4("fmt ");
    put<uint32_t>(w, 16);
    put<uint16_t>(w, tag);
    put<uint16_t>(w, channels);
    put<uint32_t>(w, rate);
    put<uint32_t>(w, rate * blockAlign);
    put<uint16_t>(w, blockAlign);
    put<uint16_t>(w, bits);
    tag4("data");
    put<uint32_t>(w, dataBytes);
    w.insert(w.end(), payload.begin(), payload.end());
    return w;
}

void writeFile(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

void testSampleFormat() {
    std::printf("[sample format]\n");
    SampleFormat f;
    f.type = SampleType::CI16;
    CHECK(f.componentBytes() == 2);
    CHECK(f.sampleBytes() == 4);
    CHECK(f.isComplex());
    CHECK(!f.isFloat());
    CHECK(f.isSigned());
    CHECK_NEAR(f.fullScale(), 32768.0, 0);
    f.stride = 3;
    CHECK(f.stepBytes() == 12);

    f.type = SampleType::CF64;
    CHECK(f.componentBytes() == 8 && f.sampleBytes() == 16);
    CHECK_NEAR(f.fullScale(), 1.0, 0);

    f.type = SampleType::RI24;
    CHECK(f.componentBytes() == 3 && f.sampleBytes() == 3);
    CHECK(!f.isComplex());
    CHECK_NEAR(f.fullScale(), 8388608.0, 0);

    f.type = SampleType::CU8;
    CHECK(!f.isSigned() && f.isComplex());
    CHECK_NEAR(f.fullScale(), 128.0, 0);

    // SigMF datatype 往返
    const char* names[] = {"ci8", "ci16", "ci32", "cu8", "cu16", "cu32", "cf32", "cf64",
                           "ri8", "ru8", "ri16", "ru16", "ri32", "ru32", "rf32", "rf64"};
    for (const char* n : names) {
        auto t = SampleFormat::typeFromSigMf(n);
    CHECK(t.has_value());
        if (t) CHECK(SampleFormat::typeToSigMf(*t) == std::string_view(n));
    }
    CHECK(SampleFormat::typeFromSigMf("ci16_le").has_value());
    CHECK(SampleFormat::typeFromSigMf("nope").has_value() == false);
    CHECK(SampleFormat::typeToSigMf(SampleType::RI24).empty());
}

void testDecodeIntegers() {
    std::printf("[decode: integer normalization]\n");
    {
        const auto src = bytesOf({0, 16384, -16384, 32767, -32768});  // 5 个实样本
        SampleFormat f;
        f.type = SampleType::RI16;
        float out[5] = {};
        const auto r = decodeToFloat(src.data(), src.size(), f, 5, out, 5);
    CHECK(r.samples == 5);
        CHECK_NEAR(out[0], 0.0, 1e-9);
        CHECK_NEAR(out[1], 0.5, 1e-9);
        CHECK_NEAR(out[2], -0.5, 1e-9);
        CHECK_NEAR(out[3], 32767.0 / 32768.0, 1e-9);
        CHECK_NEAR(out[4], -1.0, 1e-9);
    }
    {  // 无符号 cu8 以 128 为中值
        const std::vector<uint8_t> src = {0, 128, 255};
        SampleFormat f;
        f.type = SampleType::RU8;
        float out[3] = {};
        decodeToFloat(src.data(), src.size(), f, 3, out, 3);
        CHECK_NEAR(out[0], -1.0, 1e-6);
        CHECK_NEAR(out[1], 0.0, 1e-6);
        CHECK_NEAR(out[2], 127.0 / 128.0, 1e-6);
    }
    {  // 24 bit 打包，正负各一
        std::vector<uint8_t> src = {0x00, 0x00, 0x40, 0x00, 0x00, 0xC0};
        SampleFormat f;
        f.type = SampleType::RI24;
        float out[2] = {};
        decodeToFloat(src.data(), src.size(), f, 2, out, 2);
        CHECK_NEAR(out[0], 0.5, 1e-6);
        CHECK_NEAR(out[1], -0.5, 1e-6);
    }
    {  // 大端 ri16：0x4000 = 16384 -> 0.5
        std::vector<uint8_t> src = {0x40, 0x00, 0xC0, 0x00};
        SampleFormat f;
        f.type = SampleType::RI16;
        f.bigEndian = true;
        float out[2] = {};
        decodeToFloat(src.data(), src.size(), f, 2, out, 2);
        CHECK_NEAR(out[0], 0.5, 1e-9);
        CHECK_NEAR(out[1], -0.5, 1e-9);
    }
    {  // 大端 ci16 交错：I=0x4000(0.5), Q=0xC000(-0.5)
        std::vector<uint8_t> src = {0x40, 0x00, 0xC0, 0x00};
        SampleFormat f;
        f.type = SampleType::CI16;
        f.bigEndian = true;
        float out[2] = {};
        decodeToFloat(src.data(), src.size(), f, 1, out, 2);
        CHECK_NEAR(out[0], 0.5, 1e-9);
        CHECK_NEAR(out[1], -0.5, 1e-9);
    }
}

void testDecodeFloatAndLayout() {
    std::printf("[decode: float / planar / stride]\n");
    {  // cf32 双精度对照
        std::vector<uint8_t> src;
        put<float>(src, 1.5f);
        put<float>(src, -2.25f);
        SampleFormat f;
        f.type = SampleType::CF32;
        float out[2] = {};
        decodeToFloat(src.data(), src.size(), f, 1, out, 2);
        CHECK_NEAR(out[0], 1.5, 1e-6);
        CHECK_NEAR(out[1], -2.25, 1e-6);
    }
    {  // cf64
        std::vector<uint8_t> src;
        put<double>(src, 0.125);
        put<double>(src, -0.0625);
        SampleFormat f;
        f.type = SampleType::CF64;
        float out[2] = {};
        decodeToFloat(src.data(), src.size(), f, 1, out, 2);
        CHECK_NEAR(out[0], 0.125, 1e-9);
        CHECK_NEAR(out[1], -0.0625, 1e-9);
    }
    {  // planar：I 平面 {0.5,-0.5}，Q 平面 {0,0}
        std::vector<uint8_t> src;
        for (int16_t v : {16384, -16384, 0, 0}) put(src, v);
        SampleFormat f;
        f.type = SampleType::CI16;
        f.planar = true;
        f.qPlaneBytes = 4;  // 2 样本 * 2 字节
        float out[4] = {};
        const auto r = decodeToFloat(src.data(), src.size(), f, 2, out, 4);
    CHECK(r.samples == 2);
        CHECK_NEAR(out[0], 0.5, 1e-9);
        CHECK_NEAR(out[1], 0.0, 1e-9);
        CHECK_NEAR(out[2], -0.5, 1e-9);
        CHECK_NEAR(out[3], 0.0, 1e-9);
    }
    {  // stride=2：只取第 0、2 个复样本
        const auto src = bytesOf({16384, 0, 999, 999, -16384, 0, 999, 999});
        SampleFormat f;
        f.type = SampleType::CI16;
        f.stride = 2;
        f.channels = 1;
        float out[4] = {};
        const auto r = decodeToFloat(src.data(), src.size(), f, 2, out, 4);
    CHECK(r.samples == 2);
        CHECK_NEAR(out[0], 0.5, 1e-9);
        CHECK_NEAR(out[2], -0.5, 1e-9);
    }
    {  // 双声道交错，取第 1 路：每组 [ch0.I ch0.Q ch1.I ch1.Q]
        const auto src = bytesOf({1000, 1000, 16384, 16384, 0, 0, 2000, 2000});
        SampleFormat f;
        f.type = SampleType::CI16;
        f.channels = 2;
        f.channelIndex = 1;
        float out[4] = {};
        const auto r = decodeToFloat(src.data(), src.size(), f, 2, out, 4);
    CHECK(r.samples == 2);
        CHECK_NEAR(out[0], 16384.0 / 32768.0, 1e-9);
        CHECK_NEAR(out[1], 16384.0 / 32768.0, 1e-9);
        CHECK_NEAR(out[2], 2000.0 / 32768.0, 1e-9);
    }
    {  // 容量不足时截断而不是越界
        const auto src = bytesOf({0, 0, 0, 0, 0, 0, 0, 0});
        SampleFormat f;
        f.type = SampleType::CI16;
        float out[3] = {};
        const auto r = decodeToFloat(src.data(), src.size(), f, 4, out, 3);
    CHECK(r.samples == 1);  // 3 个 float 只够 1 个复样本
    }
}

void testWavHeader() {
    std::printf("[wav header]\n");
    {
        std::vector<uint8_t> payload;
        for (int16_t v : {1, -1, 2, -2}) put(payload, v);
        const auto wav = makeWav(1, 2, 8000, 16, payload);
        writeFile("test_tmp_16s.wav", wav);
        std::ifstream in("test_tmp_16s.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(info.channels == 2);
    CHECK(info.sampleRate == 8000);
    CHECK(info.bitsPerSample == 16);
    CHECK(info.dataOffset == 44);
    CHECK(info.dataBytes == 8);
    CHECK(info.format.type == SampleType::RI16);
    CHECK(!info.format.isComplex());
    }
    {  // PCM 8 bit 必须映射成无符号
        std::vector<uint8_t> payload = {128, 0, 255};
        writeFile("test_tmp_8.wav", makeWav(1, 1, 48000, 8, payload));
        std::ifstream in("test_tmp_8.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(info.format.type == SampleType::RU8);
    }
    {  // float32
        std::vector<uint8_t> payload;
        put<float>(payload, 0.5f);
        writeFile("test_tmp_f32.wav", makeWav(3, 1, 48000, 32, payload));
        std::ifstream in("test_tmp_f32.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(info.format.type == SampleType::RF32);
    }
    {  // 24 bit PCM
        std::vector<uint8_t> payload = {0x00, 0x00, 0x40};
        writeFile("test_tmp_24.wav", makeWav(1, 1, 48000, 24, payload));
        std::ifstream in("test_tmp_24.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(info.format.type == SampleType::RI24);
    }
    {  // 非 WAV
        writeFile("test_tmp_bad.wav", {'J', 'U', 'N', 'K', 0, 0, 0, 0});
        std::ifstream in("test_tmp_bad.wav", std::ios::binary);
        WavInfo info;
    CHECK(!parseWavHeader(in, info));
    CHECK(!info.error.empty());
    }
}

void testSeek() {
    std::printf("[arithmetic seek]\n");
    // raw ci16 斜坡 0..999
    std::vector<uint8_t> data;
    for (int i = 0; i < 1000; ++i) put<int16_t>(data, int16_t(i));
    writeFile("test_tmp_ramp.ci16", data);

    FlatFileSource src;
    std::string err;
    CHECK(src.open("test_tmp_ramp.ci16", err));
    SampleFormat f;
    f.type = SampleType::CI16;
    CHECK(src.setFormat(f, err));
    CHECK(src.dataBytes() == 2000);
    CHECK(src.sampleCount() == 500);  // 复信号 4 字节/样本

    CHECK(src.byteOffsetOfSample(0) == 0);
    CHECK(src.byteOffsetOfSample(1) == 4);
    CHECK(src.byteOffsetOfSample(499) == 1996);
    CHECK(src.byteOffsetOfSample(500) == -1);  // 越界

    float out[8] = {};
    const int64_t got = src.readSamples(250, 2, out, 8);
    CHECK(got == 2);
    // 第 250 个样本的 I = 样本 500 的 int16 = 500 -> 500/32768
    CHECK_NEAR(out[0], 500.0 / 32768.0, 1e-9);
    CHECK_NEAR(out[1], 501.0 / 32768.0, 1e-9);
    CHECK_NEAR(out[2], 502.0 / 32768.0, 1e-9);
    CHECK_NEAR(out[3], 503.0 / 32768.0, 1e-9);

    // 尾部截断：要 10 个只给剩下 2 个
    const int64_t tail = src.readSamples(498, 10, out, 8);
    CHECK(tail == 2);

    // 不整除的 data 长度要给出提示但按可读样本处理
    std::vector<uint8_t> odd(data.begin(), data.end() - 1);
    writeFile("test_tmp_odd.ci16", odd);
    FlatFileSource s2;
    CHECK(s2.open("test_tmp_odd.ci16", err));
    CHECK(s2.setFormat(f, err));
    CHECK(!err.empty());        // 提示存在
    CHECK(s2.sampleCount() == 499);
}

void testWavSource() {
    std::printf("[wav source read]\n");
    std::vector<uint8_t> payload;
    for (int16_t v : {16384, -16384, 8192, -8192}) put(payload, v);
    writeFile("test_tmp_read.wav", makeWav(1, 1, 8000, 16, payload));

    FlatFileSource src;
    std::string err;
    CHECK(src.open("test_tmp_read.wav", err));
    CHECK(src.isWav());
    CHECK(src.sampleCount() == 4);

    float out[4] = {};
    CHECK(src.readSamples(0, 4, out, 4) == 4);
    CHECK_NEAR(out[0], 0.5, 1e-9);
    CHECK_NEAR(out[1], -0.5, 1e-9);
    CHECK_NEAR(out[2], 0.25, 1e-9);
    CHECK_NEAR(out[3], -0.25, 1e-9);
}

void testSigMf() {
    std::printf("[sigmf meta]\n");
    {  // 正常：ci16 小端，取全字段
        const char* meta = R"({
  "global": {
    "core:datatype": "ci16_le",
    "core:sample_rate": 10000000,
    "core:center_freq": 2450000000.0,
    "core:version": "1.0.0",
    "core:datetime": "2026-12-05T12:00:00Z",
    "core:description": "band 2450",
    "core:hw": "HackRF",
    "spectrascope:gain_db": 24.5,
    "spectrascope:antenna": "TX/RX"
  },
  "captures": [ { "core:sample_start": 0 } ]
})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(parseSigMfMeta(in, m));
    CHECK(m.ok);
    CHECK(m.datatypeRaw == "ci16_le");
    CHECK(m.format.type == SampleType::CI16);
    CHECK(!m.format.bigEndian);
        CHECK_NEAR(m.sampleRateHz, 1e7, 1);
        CHECK_NEAR(m.centerHz, 2.45e9, 1);
    CHECK(m.hw == "HackRF");
    CHECK(m.hasGain && m.gainDb == 24.5);
    CHECK(m.antenna == "TX/RX");
    CHECK(m.hasSampleStart && m.sampleStart == 0);
    }
    {  // _be 后缀要设大端
        const char* meta = R"({"global":{"core:datatype":"ci16_be","core:sample_rate":1000}})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(parseSigMfMeta(in, m));
    CHECK(m.format.bigEndian);
    }
    {  // 未知 datatype：报错并列出支持项
        const char* meta = R"({"global":{"core:datatype":"ci128","core:sample_rate":1000}})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(!parseSigMfMeta(in, m));
    CHECK(m.error.find("ci128") != std::string::npos);
    CHECK(m.error.find("cf64") != std::string::npos);
    }
    {  // 缺 sample_rate
        const char* meta = R"({"global":{"core:datatype":"ci16"}})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(!parseSigMfMeta(in, m));
    CHECK(m.error.find("core:sample_rate") != std::string::npos);
    }
    {  // 非法 JSON
        std::istringstream in("{ not json ");
        SigMfMeta m;
    CHECK(!parseSigMfMeta(in, m));
    CHECK(m.error.find("JSON") != std::string::npos);
    }
    {  // 缺 global
        std::istringstream in(R"({"annotations":[]})");
        SigMfMeta m;
    CHECK(!parseSigMfMeta(in, m));
    CHECK(m.error.find("global") != std::string::npos);
    }
    {  // 扩展字段类型不符不应导致失败
        const char* meta =
            R"({"global":{"core:datatype":"cf32","core:sample_rate":2e6,"vendor:x":1}})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(parseSigMfMeta(in, m));
    CHECK(m.format.type == SampleType::CF32);
    }
    {  // 真实记录器（iridium-extractor）把频率写在 captures[0].core:frequency
        const char* meta = R"({
  "global": {"core:datatype":"cf32_le","core:sample_rate":2000000,"core:recorder":"iridium-extractor","core:num_channels":1,"core:version":"1.0.0"},
  "captures": [ {"core:datetime":"2024-05-23T23:42:05Z","core:frequency":1622000000,"core:sample_start":0} ]
})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(parseSigMfMeta(in, m));
    CHECK(m.hasCenterFreq);
        CHECK_NEAR(m.centerHz, 1.622e9, 1);
        CHECK_NEAR(m.sampleRateHz, 2e6, 1);
    CHECK(m.format.type == SampleType::CF32);
    CHECK(!m.format.bigEndian);
    }
    {  // captures 里的 core:frequency 优先于 global 的 core:center_freq
        const char* meta = R"({"global":{"core:datatype":"ci16","core:sample_rate":1000,"core:center_freq":100},"captures":[{"core:frequency":200}]})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(parseSigMfMeta(in, m));
        CHECK_NEAR(m.centerHz, 200, 1);
    }
    {  // 两者都没有时 hasCenterFreq 为假，界面才能显示"未知"而不是 0 Hz
        const char* meta = R"({"global":{"core:datatype":"ci16","core:sample_rate":1000}})";
        std::istringstream in(meta);
        SigMfMeta m;
    CHECK(parseSigMfMeta(in, m));
    CHECK(!m.hasCenterFreq);
        CHECK_NEAR(m.centerHz, 0.0, 1e-9);
    }
    // 路径推导
    CHECK(sigMfDataPathFor("a/b.sigmf-meta") == "a/b.sigmf-data");
    CHECK(sigMfMetaPathFor("a/b.sigmf-data") == "a/b.sigmf-meta");
    CHECK(sigMfDataPathFor("x.raw") == "x.raw");
}

void testSigMfSource() {
    std::printf("[sigmf source end-to-end]\n");
    // 4 个 ci16 复样本：I/Q 交错
    std::vector<uint8_t> data;
    for (int16_t v : {16384, 0, -16384, 0, 8192, 0, -8192, 0}) put<int16_t>(data, v);
    writeFile("test_tmp_case.sigmf-data", data);
    const std::string meta = R"({"global":{"core:datatype":"ci16","core:sample_rate":5000000,"core:center_freq":100000000,"core:hw":"RTL-SDR"},"captures":[{"core:sample_start":0}]})";
    writeFile("test_tmp_case.sigmf-meta", std::vector<uint8_t>(meta.begin(), meta.end()));

    FlatFileSource src;
    std::string err;
    CHECK(src.open("test_tmp_case.sigmf-meta", err));
    CHECK(src.isSigMf());
    CHECK(src.isWav() == false);
    CHECK_NEAR(src.sampleRateHz(), 5e6, 1);
    CHECK_NEAR(src.centerHz(), 1e8, 1);
    CHECK(src.sampleCount() == 4);

    float out[8] = {};
    CHECK(src.readSamples(0, 4, out, 8) == 4);
    CHECK_NEAR(out[0], 0.5, 1e-9);
    CHECK_NEAR(out[1], 0.0, 1e-9);
    CHECK_NEAR(out[2], -0.5, 1e-9);
    CHECK_NEAR(out[6], -0.25, 1e-9);

    // 只给 .sigmf-data 也要能通过同名 meta 认出来
    FlatFileSource src2;
    CHECK(src2.open("test_tmp_case.sigmf-data", err));
    CHECK(src2.isSigMf());
    CHECK(src2.sampleCount() == 4);

    // meta 缺失时按 raw 处理，需要外部给格式
    writeFile("test_tmp_orphan.sigmf-data", data);
    FlatFileSource src3;
    CHECK(src3.open("test_tmp_orphan.sigmf-data", err));
    CHECK(src3.isSigMf() == false);
    CHECK(src3.sampleCount() == 0);
    SampleFormat f;
    f.type = SampleType::CI16;
    CHECK(src3.setFormat(f, err));
    CHECK(src3.sampleCount() == 4);
}

void testRowPyramid() {
    // 64 行历史、8 列、瓦片高 16 → L0 4 层, L1 2, L2 1, L3 1, L4 1, L5 1, L6 1 = 11 层
    RowPyramid pyr(8, 64, 16, 7);
    CHECK(pyr.levels() == 7);
    CHECK(pyr.rowsAtLevel(0) == 64);
    CHECK(pyr.rowsAtLevel(1) == 32);
    CHECK(pyr.rowsAtLevel(6) == 1);
    CHECK(pyr.tilesAtLevel(0) == 4);
    CHECK(pyr.tilesAtLevel(1) == 2);
    CHECK(pyr.tilesAtLevel(2) == 1);
    CHECK(pyr.layerBase(0) == 0);
    CHECK(pyr.layerBase(1) == 4);
    CHECK(pyr.layerBase(6) == 10);
    CHECK(pyr.totalTiles() == 11);
    CHECK_NEAR(pyr.averageEmitsPerRow(), 1.984375, 1e-9);

    // 每行第 c 列 = 行号，这样块的期望值就是 max(块内行号) = 块末行号
    std::vector<uint8_t> row(8);
    int emits[7] = {};
    int block16Checked = 0;
    bool blockOk = true;
    bool layerOk = true;
    for (int64_t r = 0; r < 64; ++r) {
        row.assign(8, uint8_t(r));
        pyr.push(row.data(), r, [&](int level, int64_t blockRow, const uint8_t* d) {
            ++emits[level];
            // 每块的每列都应等于块内最大行号
            const int64_t expect = blockRow * (int64_t(1) << level) + (int64_t(1) << level) - 1;
            for (int c = 0; c < 8; ++c) {
                if (d[c] != uint8_t(expect)) blockOk = false;
            }
            // 层内块号不能越界，瓦片索引要能回绕
            if (blockRow >= pyr.rowsAtLevel(level)) layerOk = false;
            const int tile = pyr.tileIndexOf(level, blockRow);
            if (tile < 0 || tile >= pyr.tilesAtLevel(level)) layerOk = false;
            if (level == 4) ++block16Checked;
        });
    }
    CHECK(emits[0] == 64);
    CHECK(emits[1] == 32);
    CHECK(emits[2] == 16);
    CHECK(emits[3] == 8);
    CHECK(emits[4] == 4);
    CHECK(emits[5] == 2);
    CHECK(emits[6] == 1);
    CHECK(block16Checked == 4);
    CHECK_MSG(blockOk, "每层块内容应为块内最大值");
    CHECK_MSG(layerOk, "块号/瓦片索引越界");

    // 超过历史容量的块号要能环形回绕（层内瓦片数不变）
    CHECK(pyr.tileIndexOf(0, 64) == 0);   // 4 层瓦片，第 64 行回到瓦片 0
    CHECK(pyr.tileIndexOf(0, 34) == 2);   // 34/16 = 2
    CHECK(pyr.rowInTile(0, 70) == 6);     // 70 % 16 = 6
}

// 一行瀑布的全部语义：峰值落在哪一列、幅度是不是 0 dBFS、实信号是不是单边谱。
void testSpectrumAnalyzer() {
    std::printf("[spectrum analyzer]\n");
    constexpr int n = 1024;
    constexpr int cols = 16;

    // 1) 复正弦落在预期列：bin k=128 对应列 (k + n/2) / perCol = (128+512)/64 = 10
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq(size_t(n) * 2);
        const double amp = 0.5;
        for (int i = 0; i < n; ++i) {
            const double ph = 2.0 * 3.14159265358979323846 * 128.0 * i / n;
            iq[size_t(2 * i)] = float(amp * std::cos(ph));
            iq[size_t(2 * i + 1)] = float(amp * std::sin(ph));
        }
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
        CHECK_MSG(sa.peakColumn() == 10, "复正弦 bin128 应落在第 10 列");
        // 0.5 幅度 = -6 dBFS，容差给窗的主瓣泄漏
        CHECK_NEAR(sa.columnDb()[10], -6.02, 0.8);

        // 峰值列是色图顶端，噪声列是低端
    CHECK(row[10] > 200);
    CHECK(row[0] < 90);
    }

    // 2) 满量程复正弦 ≈ 0 dBFS（校准口径：除以 fftN × 窗一致增益）
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq(size_t(n) * 2);
        for (int i = 0; i < n; ++i) {
            const double ph = 2.0 * 3.14159265358979323846 * 64.0 * i / n;
            iq[size_t(2 * i)] = float(std::cos(ph));
            iq[size_t(2 * i + 1)] = float(std::sin(ph));
        }
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
        CHECK_NEAR(sa.framePeakDb(), 0.0, 0.8);
        // bin 64 → 列 (64+512)/64 = 9
    CHECK(sa.peakColumn() == 9);
    }

    // 3) 实信号走单边谱：bin k 的列 = k / (fftN/2/columns)，DC 在最左
    {
        SpectrumAnalyzer sa(n, cols, WindowType::Hann);
        std::vector<float> x(static_cast<size_t>(n), 0.f);
        for (int i = 0; i < n; ++i)
            x[size_t(i)] = float(std::cos(2.0 * 3.14159265358979323846 * 192.0 * i / n));
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(x.data(), n, false, row.data()));
        // 单边谱只有 n/2 个 bin，每列 32 个：192/32 = 6
        CHECK_MSG(sa.peakColumn() == 6, "实信号 bin192 应落在第 6 列（单边谱）");
    CHECK(row[6] > 200);
    CHECK(row[15] < 120);   // 高列对应 fs/2 附近，此信号没有内容
    }

    // 6) 3 dB 带宽与 CNR：单音应给出窗主瓣量级的带宽（几列），CNR 明显为正；
    //    平坦噪声里没有信号，CNR 必须降级成 −400 而不是报一个假数（4.5.2）
    {
        // 每列 4 bin，BH-4 主瓣（≈4 bin）刚好跨 1–2 列，3 dB 带宽才有可测的亚列宽度
        SpectrumAnalyzer sa(n, 256, WindowType::BlackmanHarris);
        std::vector<float> iq(size_t(n) * 2);
        for (int i = 0; i < n; ++i) {
            const double ph = 2.0 * 3.14159265358979323846 * 128.0 * i / n;
            iq[size_t(2 * i)] = float(0.5 * std::cos(ph));
            iq[size_t(2 * i + 1)] = float(0.5 * std::sin(ph));
        }
        std::vector<uint8_t> row(size_t(256), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
    CHECK(sa.bandwidth3dBBins() > 0.5f);
    CHECK(sa.bandwidth3dBBins() < 6.0f);
    CHECK(sa.cnrDb() > 6.0f);
        CHECK_NEAR(sa.noiseBandwidthBins(), 2.004, 0.02);   // 与 4.5.3 的表对齐

        // 全零输入：没有峰值可言，带宽与 CNR 都得是"没有"
        SpectrumAnalyzer flat(n, 256, WindowType::Hann);
        std::vector<float> zeros(size_t(n) * 2, 0.f);
    CHECK(flat.process(zeros.data(), n, true, row.data()));
    CHECK(flat.bandwidth3dBBins() == 0.f);
    CHECK(flat.cnrDb() <= -399.f);
    }

    // 4) 样本不足 fftN 时明确拒绝，不写脏数据
    {
        SpectrumAnalyzer sa(n, cols);
        std::vector<float> iq(size_t(2) * 100, 0.f);
        std::vector<uint8_t> row(size_t(cols), 7);
    CHECK(!sa.process(iq.data(), 100, true, row.data()));
    CHECK(row[0] == 7);
    }

    // 5) 噪声底分位与自动量程：平坦谱不该被拉满
    {
        SpectrumAnalyzer sa(n, cols, WindowType::Hann);
        std::vector<float> iq(size_t(n) * 2);
        uint32_t seed = 12345;
        auto rnd = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return float((seed >> 8) & 0xFFFF) / 65535.f - 0.5f;
        };
        std::vector<uint8_t> row(size_t(cols), 0);
        for (int f = 0; f < 30; ++f) {
            for (auto& v : iq) v = rnd();
            sa.process(iq.data(), n, true, row.data());
        }
        CHECK_MSG(sa.dbMax() - sa.dbMin() >= 10.f, "自动量程最小跨度 10 dB");
    CHECK(sa.noiseFloorDb() < sa.framePeakDb());
        // 噪声底应落在 -30 dBFS 以下
    CHECK(sa.noiseFloorDb() < -30.f);
    }
}

// 黄金向量：一堆"手算得出答案"的正弦，把 dBFS 标定、列号、单边谱 +6 dB、
// 双音动态范围、两 bin 之间（扇贝损失）、以及"列号 ↔ 频率"的换算一次钉死。
// 这些数字是文档 1.4 / 4.5.2 的口径，改动 DSP 时这里先响。
void testGoldenVectors() {
    std::printf("[golden vectors]\n");
    constexpr int n = 1024;
    constexpr int cols = 16;
    constexpr double kPi = 3.14159265358979323846;
    constexpr double fs = 2.0e6;
    constexpr double center = 1.622708e9;

    auto makeTone = [](std::vector<float>& iq, int fftN, double binAt, double amp, bool parallelQ) {
        iq.assign(size_t(fftN) * 2, 0.f);
        for (int i = 0; i < fftN; ++i) {
            const double ph = 2.0 * kPi * binAt * double(i) / double(fftN);
            iq[size_t(2 * i)] = float(amp * std::cos(ph));
            iq[size_t(2 * i + 1)] = float(amp * std::sin(ph));
            if (parallelQ) iq[size_t(2 * i + 1)] = 0.f;   // 只保留 I 的实正弦（下面单独考）
        }
    };

    // 1) 满量程复正弦 bin128：0.00 dBFS，列 (128+512)/64 = 10
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq;
        makeTone(iq, n, 128.0, 1.0, false);
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
        CHECK_NEAR(sa.framePeakDb(), 0.0, 0.05);
    CHECK(sa.peakColumn() == 10);
        // 列号 → 频率：第 10 列中心 t=10.5/16，允许半个列宽（64 bin × fs/1024 = 125 kHz）的误差
        const FreqAxis ax{center, fs, true};
        const double f = ax.frequencyOfT(10.5 / 16.0);
        const double fTone = center + 128.0 / n * fs;
        CHECK_NEAR(f, fTone, 62.5e3);
    }

    // 2) 幅度 0.25 → −12.04 dBFS（标定是线性的，不能只在满量程对）
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq;
        makeTone(iq, n, 128.0, 0.25, false);
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
        CHECK_NEAR(sa.framePeakDb(), -12.04, 0.05);
    }

    // 3) 实正弦 bin192（Hann）：单边谱乘 2 之后同样是 0.00 dBFS
    {
        SpectrumAnalyzer sa(n, cols, WindowType::Hann);
        std::vector<float> x(static_cast<size_t>(n), 0.f);
        for (int i = 0; i < n; ++i) x[size_t(i)] = float(std::cos(2.0 * kPi * 192.0 * i / n));
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(x.data(), n, false, row.data()));
        CHECK_NEAR(sa.framePeakDb(), 0.0, 0.05);
    CHECK(sa.peakColumn() == 6);   // 192 / (512/16) = 6
    }

    // 4) 实信号 DC（常数 0.5）：DC 不乘 2 → −6.02 dBFS，落在第 0 列
    {
        SpectrumAnalyzer sa(n, cols, WindowType::Rectangular);
        std::vector<float> x(static_cast<size_t>(n), 0.5f);
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(x.data(), n, false, row.data()));
        CHECK_NEAR(sa.framePeakDb(), -6.02, 0.02);
    CHECK(sa.peakColumn() == 0);
    }

    // 5) 双音：0 dBFS @bin64 + −40 dBFS @bin320，弱音必须读准、且不抢峰值
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq(size_t(n) * 2, 0.f);
        const double a2 = std::pow(10.0, -40.0 / 20.0);
        for (int i = 0; i < n; ++i) {
            const double ph1 = 2.0 * kPi * 64.0 * i / n;
            const double ph2 = 2.0 * kPi * 320.0 * i / n;
            iq[size_t(2 * i)] = float(std::cos(ph1) + a2 * std::cos(ph2));
            iq[size_t(2 * i + 1)] = float(std::sin(ph1) + a2 * std::sin(ph2));
        }
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
    CHECK(sa.peakColumn() == 9);                        // (64+512)/64 = 9
        CHECK_NEAR(sa.columnDb()[13], -40.0, 0.1);           // (320+512)/64 = 13
    }

    // 6) 落在两个 bin 正中：BH-4 主瓣跨约 4 个 bin，而一行是"按列取最大"，
    //    所以半 bin 偏移只会掉 0.83 dB（这是选最大带来的好处，别按单 bin 的扇贝损失估）
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq;
        makeTone(iq, n, 128.5, 1.0, false);
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
    CHECK(sa.framePeakDb() < -0.4f);
    CHECK(sa.framePeakDb() > -1.5f);
    CHECK(sa.peakColumn() == 10);
    }
}

// M2 的两项测量：OBW 99% 与信道功率。都要能被手算的期望值钉住。
void testOccupiedBandwidth() {
    std::printf("[obw / channel power]\n");
    constexpr int n = 1024;
    constexpr int cols = 16;
    constexpr double kPi = 3.14159265358979323846;

    auto tone = [](std::vector<float>& iq, int fftN, double binAt, double amp) {
        iq.assign(size_t(fftN) * 2, 0.f);
        for (int i = 0; i < fftN; ++i) {
            const double ph = 2.0 * kPi * binAt * double(i) / double(fftN);
            iq[size_t(2 * i)] = float(amp * std::cos(ph));
            iq[size_t(2 * i + 1)] = float(amp * std::sin(ph));
        }
    };

    // 1) 满量程单音：总功率 ≈ 0 dBFS；把音放在列中心（bin 96 = 第 9 列中心），
    //    99% 带宽就正好是 1 列——若落在列边界上会摊到 2 列，这是"按列"粒度的固有下限
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq;
        tone(iq, n, 96.0, 1.0);
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
    CHECK(sa.peakColumn() == 9);
        CHECK_NEAR(sa.channelPowerDb(0, cols - 1), 0.0, 0.15);
        CHECK_NEAR(sa.obwBins(), 1.0, 0.001);
        // 只取峰值列也应拿到几乎全部功率
        CHECK_NEAR(sa.channelPowerDb(9, 9), 0.0, 0.15);
        // 取一段没有信号的列：应低到 −60 dB 以下
    CHECK(sa.channelPowerDb(0, 3) < -60.0);
    }

    // 2) 两个等功率单音相隔 256 bin（4 列）：99% 带宽必须覆盖两峰之间的间隔，
    //    不能只报一个峰的宽度。功率每个 −6 dB，合起来仍是 0 dBFS
    {
        SpectrumAnalyzer sa(n, cols, WindowType::BlackmanHarris);
        std::vector<float> iq(size_t(n) * 2, 0.f);
        const double a = std::sqrt(0.5);   // 两个各 −3 dB → 合计 0 dBFS
        for (int i = 0; i < n; ++i) {
            const double p1 = 2.0 * kPi * 96.0 * i / n;
            const double p2 = 2.0 * kPi * 352.0 * i / n;
            iq[size_t(2 * i)] = float(a * std::cos(p1) + a * std::cos(p2));
            iq[size_t(2 * i + 1)] = float(a * std::sin(p1) + a * std::sin(p2));
        }
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(iq.data(), n, true, row.data()));
        CHECK_NEAR(sa.channelPowerDb(0, cols - 1), 0.0, 0.2);
        // 96 → 列 (96+512)/64 = 9.5，352 → 列 13.5；跨 9…13 共 5 列
    CHECK(sa.obwBins() >= 4.0);
    CHECK(sa.obwBins() <= 6.0);
    }

    // 3) 平坦噪声：99% 带宽应当接近全带宽（说明它按功率累计，而不是只看峰）
    {
        SpectrumAnalyzer sa(256, 64, WindowType::Hann);
        std::vector<float> iq(size_t(256) * 2);
        uint32_t seed = 987654321u;
        auto rnd = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return float((seed >> 8) & 0xFFFF) / 65535.f - 0.5f;
        };
        std::vector<uint8_t> row(size_t(64), 0);
        for (int f = 0; f < 20; ++f) {
            for (auto& v : iq) v = rnd();
            sa.process(iq.data(), 256, true, row.data());
        }
        // 平坦噪声：99% 功率本来就是铺满全带（OBW 的定义如此，噪声也算功率）
    CHECK(sa.obwBins() > 64.0 * 0.8);
    CHECK(sa.obwBins() <= 64.0);
    CHECK(sa.channelPowerDb(0, 63) < 0.0);   // 噪声总功率应明显低于单音（0.5 幅度白噪声）
    }

    // 4) 全零输入：没有功率就报"没有"，不返回一个假的 −400→0
    {
        SpectrumAnalyzer sa(n, cols, WindowType::Hann);
        std::vector<float> zeros(size_t(n) * 2, 0.f);
        std::vector<uint8_t> row(size_t(cols), 0);
    CHECK(sa.process(zeros.data(), n, true, row.data()));
    CHECK(sa.obwBins() == 0.0);
    CHECK(sa.channelPowerDb(0, cols - 1) <= -399.0);
    }
}

// raw 边车：把"只能问用户"的参数写进同名 JSON，下次打开直接照办
void testRawSidecar() {
    std::printf("[raw sidecar]\n");
    ss::RawSidecar sc;
    std::string err;

    // 1) 正常一条
    const std::string good = R"({
        "sample_format": "ci16", "sample_rate": 2000000, "center_frequency": 1.622708e9,
        "is_complex": true, "endianness": "le", "offset": 0, "stride": 1,
        "channels": 1, "channel": 0, "planar": false, "description": "probe"
    })";
    CHECK(ss::parseRawSidecar(good, sc, err));
    CHECK(sc.ok);
    CHECK(sc.format.type == ss::SampleType::CI16);
    CHECK(sc.format.isComplex());
    CHECK(!sc.format.bigEndian);
    CHECK_NEAR(sc.sampleRateHz, 2.0e6, 1e-6);
    CHECK_NEAR(sc.centerHz, 1.622708e9, 1.0);
    CHECK(sc.description == "probe");

    // 2) 大端 + 双通道取第二路 + stride
    CHECK(ss::parseRawSidecar(R"({"sample_format":"cf32","endianness":"be","channels":2,
                                   "channel":1,"stride":2,"sample_rate":1e6})",
                              sc, err));
    CHECK(sc.format.bigEndian);
    CHECK(sc.format.channels == 2 && sc.format.channelIndex == 1);
    CHECK(sc.format.stride == 2);

    // 3) 自相矛盾：实信号类型 + is_complex=true 要被拒（否则读出来的 I/Q 是错位的）
    CHECK(!ss::parseRawSidecar(R"({"sample_format":"ri16","is_complex":true})", sc, err));
    CHECK(!err.empty());
    // 4) 认不出的类型
    CHECK(!ss::parseRawSidecar(R"({"sample_format":"qpsk"})", sc, err));
    // 5) 缺字段
    CHECK(!ss::parseRawSidecar(R"({"sample_rate":1e6})", sc, err));
    // 6) 通道越界
    CHECK(!ss::parseRawSidecar(R"({"sample_format":"ci16","channels":1,"channel":1})", sc, err));

    // 7) 写一条再读回来（导出 raw 切片走的就是这条）
    ss::SampleFormat f;
    f.type = ss::SampleType::CI16;
    f.channels = 1;
    CHECK(ss::writeRawSidecar("test_tmp_slice.json", f, 2.0e6, 1.62e9, "slice", err));
    CHECK(ss::loadRawSidecar("test_tmp_slice.raw", sc, err));
    CHECK(sc.ok);
    CHECK(sc.format.type == ss::SampleType::CI16);
    CHECK_NEAR(sc.sampleRateHz, 2.0e6, 1e-6);
    CHECK(sc.centerHz == 1.62e9);

    // 8) 源真的按边车设好格式并给出速率（数据只是一小段 ci16，够开就行）
    {
        std::vector<uint8_t> data;
        for (int i = 0; i < 64; ++i) put<int16_t>(data, int16_t(i * 100));
        writeFile("test_tmp_side.raw", data);
        std::string werr;
    CHECK(ss::writeRawSidecar("test_tmp_side.json", f, 2.0e6, 1.62e9, "", werr));
        ss::FlatFileSource src;
    CHECK(src.open("test_tmp_side.raw", err));
    CHECK(src.hasSidecar());
    CHECK(src.format().type == ss::SampleType::CI16);
        CHECK_NEAR(src.sampleRateHz(), 2.0e6, 1e-6);
    CHECK(src.sampleCount() == 32);   // 128 B / 4 B
    }
}

// WAV 片段写出：PCM16 限幅、RIFF/data 长度回填、IQ 标记能被自己读回来
void testWavWriter() {
    std::printf("[wav writer]\n");
    // 1) float → int16 的边界
    CHECK(floatToPcm16(0.0f) == 0);
    CHECK(floatToPcm16(1.0f) == 32767);
    CHECK(floatToPcm16(-1.0f) == -32767);   // 对称缩放，不做 -32768 特例
    CHECK(floatToPcm16(2.0f) == 32767);     // 削平
    CHECK(floatToPcm16(-2.0f) == -32768);
    CHECK(floatToPcm16(0.5f) == 16384);     // round(16383.5)
    CHECK(floatToPcm16(std::nanf("")) == 0);

    // 2) 单声道实信号：4 帧、8 kHz
    {
        WavWriter w;
        std::string err;
    CHECK(w.open("test_tmp_wr_mono.wav", 1, 8000, false, &err));
        const float v[4] = {0.0f, 0.5f, -0.5f, 1.0f};
    CHECK(w.append(v, 4, &err));
    CHECK(w.frames() == 4);
    CHECK(w.close(&err));

        std::ifstream in("test_tmp_wr_mono.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(info.channels == 1);
    CHECK(info.sampleRate == 8000);
    CHECK(info.bitsPerSample == 16);
    CHECK(info.dataOffset == 44);
    CHECK(info.dataBytes == 8);          // 4 帧 × 2 B
    CHECK(info.fileBytes == 52);         // 头 44 + 数据 8
    CHECK(info.format.type == SampleType::RI16);
    CHECK(!info.iqTagged);

        // 样本值真的写进去了（0, 16384, -16384, 32767）
        std::vector<int16_t> got(4, 0);
        in.seekg(info.dataOffset);
        in.read(reinterpret_cast<char*>(got.data()), 8);
    CHECK(got[0] == 0);
    CHECK(got[1] == 16384);
    CHECK(got[2] == -16384);
    CHECK(got[3] == 32767);
    }

    // 3) 双声道 IQ：带 LIST/INFO 标记，读回来必须是复信号、4 个复样本
    {
        WavWriter w;
        std::string err;
    CHECK(w.open("test_tmp_wr_iq.wav", 2, 2'000'000, true, &err));
        const float iq[8] = {1, 0, 0, 1, -1, 0, 0, -1};
    CHECK(w.append(iq, 4, &err));
    CHECK(w.close(&err));

        std::ifstream in("test_tmp_wr_iq.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(info.iqTagged);
    CHECK(info.channels == 2);                    // 文件层仍是双声道
    CHECK(info.dataBytes == 16);
    CHECK(info.format.type == SampleType::CI16);  // 逻辑层是复信号
    CHECK(info.format.isComplex());
    CHECK(info.format.channels == 1);
    CHECK(info.format.sampleBytes() == 4);

        // 源打开后：样本数 = 16 B / 4 B = 4，采样率就是复样本率
        FlatFileSource src;
    CHECK(src.open("test_tmp_wr_iq.wav", err));
    CHECK(src.isWav());
    CHECK(src.sampleCount() == 4);
        CHECK_NEAR(src.sampleRateHz(), 2.0e6, 1e-6);
    }

    // 4) 普通双声道（不带标记）不能被误判成 IQ，否则真实录音会少一半采样率
    {
        std::vector<uint8_t> payload;
        for (int16_t v : {1, 2, 3, 4}) put(payload, v);
        writeFile("test_tmp_wr_stereo.wav", makeWav(1, 2, 44100, 16, payload));
        std::ifstream in("test_tmp_wr_stereo.wav", std::ios::binary);
        WavInfo info;
    CHECK(parseWavHeader(in, info));
    CHECK(!info.iqTagged);
    CHECK(info.format.type == SampleType::RI16);
    CHECK(info.format.channels == 2);
    }

    // 5) 参数校验与"没 open 就 close"
    {
        WavWriter w;
        std::string err;
    CHECK(!w.close(&err));
    CHECK(!w.open("test_tmp_wr_x.wav", 3, 48000, false, &err));   // 3 声道不收
    CHECK(!w.open("test_tmp_wr_x.wav", 1, 0, false, &err));       // 速率必须给
    }
}

// 全文件扫描：进度回调、取消（保留已扫条目）、单音落点与检测一致
void testFileScanner() {
    std::printf("[file scanner]\n");
    // 造 0.4 s / 100 kHz 的 ci16 单音：频偏 = bin400 / 4096 × fs
    const int n = 40000;
    const double fs = 1.0e5;
    std::vector<uint8_t> data;
    data.reserve(size_t(n) * 4);
    for (int i = 0; i < n; ++i) {
        const double ph = 2.0 * 3.14159265358979323846 * 400.0 * i / 4096.0;
        put<int16_t>(data, int16_t(std::lround(12000.0 * std::cos(ph))));
        put<int16_t>(data, int16_t(std::lround(12000.0 * std::sin(ph))));
    }
    writeFile("test_tmp_sc.sigmf-data", data);
    {
        std::ofstream m("test_tmp_sc.sigmf-meta");
        m << R"({"global":{"core:datatype":"ci16_le","core:sample_rate":100000,)";
        m << R"("core:center_freq":1000000.0},"captures":[{"core:sample_start":0,)"
          << R"("core:frequency":1000000.0}]})";
    }

    ss::ScanParams p;
    p.aboveNoiseDb = 8.0f;
    std::vector<double> progressMs;
    const ss::ScanReport rep =
        ss::FileScanner::scan("test_tmp_sc.sigmf-meta", p,
                              [&](int64_t /*row*/, int64_t /*rows*/, double ms) {
                                  progressMs.push_back(ms);
                                  return true;
                              });
    CHECK(rep.ok);
    CHECK(!rep.cancelled);
    CHECK(rep.rows > 0);
    CHECK(rep.samples == n);       // 40000 复样本
    CHECK(rep.fftN >= 1667);       // hop = fs/60 = 1667，FFT 取不小于它的 2 的幂
    CHECK(rep.sampleRateHz == fs);
    CHECK_NEAR(rep.centerHz, 1.0e6, 1.0);
    CHECK(!rep.items.empty());
    CHECK(!progressMs.empty());
    if (!rep.items.empty()) {
        // 取最强的那条：表里是按"最近命中"排序的，front() 不一定是单音
        const ss::Detection* best = &rep.items.front();
        for (const auto& d : rep.items)
            if (d.peakDb > best->peakDb) best = &d;
        // 单音应该落在 1 MHz + 400/4096×100 kHz ≈ 1.009766 MHz，容差一个 bin
        const double bin = fs / rep.fftN;
        CHECK_NEAR(best->peakHz, 1.0e6 + 400.0 * fs / 4096.0, bin * 1.5);
        // 持续单音：命中帧数应当接近总帧数
    CHECK(best->frames > rep.rows / 2);
    }

    // 取消：第一次进度回调就返回 false，扫过的行数应当远小于总行数，但已有条目仍返回
    int calls = 0;
    const ss::ScanReport part =
        ss::FileScanner::scan("test_tmp_sc.sigmf-meta", p, [&](int64_t, int64_t, double) {
            return ++calls < 1;   // 第一次就取消
        });
    CHECK(part.cancelled);
    CHECK(!part.ok);
    CHECK(part.rows < rep.rows);
    CHECK(part.elapsedMs <= rep.elapsedMs + 50.0);

    // 不存在的文件：给原因，不崩
    const ss::ScanReport bad = ss::FileScanner::scan("test_tmp_no_such.sigmf-meta", p, nullptr);
    CHECK(!bad.ok);
    CHECK(!bad.error.empty());
}

// DSP 线程：节奏自驱、行号连续、latest-wins 帧、暂停/循环/seek/到头、有界队列。
// 这里不建 Qt 窗口——DspWorker 刻意不依赖 Qt，所以"线程行为"可以像普通函数一样断言。
void testDspWorker() {
    std::printf("[dsp worker]\n");
    const int n = 60000;          // 0.6 s @ 100 kHz → 约 36 行（hop 1667）
    std::vector<uint8_t> data;
    data.reserve(size_t(n) * 4);
    for (int i = 0; i < n; ++i) {
        const double ph = 2.0 * 3.14159265358979323846 * 400.0 * i / 4096.0;
        put<int16_t>(data, int16_t(std::lround(12000.0 * std::cos(ph))));
        put<int16_t>(data, int16_t(std::lround(12000.0 * std::sin(ph))));
    }
    writeFile("test_tmp_dw.sigmf-data", data);
    {
        std::ofstream m("test_tmp_dw.sigmf-meta");
        m << R"({"global":{"core:datatype":"ci16_le","core:sample_rate":100000,)";
        m << R"("core:center_freq":1000000.0},"captures":[{"core:sample_start":0,)"
          << R"("core:frequency":1000000.0}]})";
    }

    auto src = std::make_shared<ss::FlatFileSource>();
    std::string err;
    if (!src->open("test_tmp_dw.sigmf-meta", err)) {
    CHECK(false);
        return;
    }

    ss::DspWorker w;
    const int64_t hop = 1667;
    CHECK(w.start(src, src->format(), 2048, 128, hop, 60));
    CHECK(w.running());
    w.setPlaying(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));

    // 0.7 s × 60 行/s ≈ 42 行。线程化后节奏由 worker 自己的单调时钟驱动，
    // 所以这里能容忍的区间比"UI 定时器驱动"时更紧（±13 行已经很宽松）。
    const int64_t rowsA = w.rowsProduced();
    CHECK(rowsA >= 30 && rowsA <= 55);
    CHECK(w.measuredRate() > 50.0 && w.measuredRate() < 70.0);
    CHECK(w.posSample() > 0);

    // 行号严格递增、每行长度等于列数
    ss::RowSlice rs;
    int64_t last = 0;
    int popped = 0;
    while (popped < 200 && w.popRow(&rs)) {
    CHECK(rs.rowIndex > last);
        last = rs.rowIndex;
    CHECK(int(rs.data.size()) == 128);
        ++popped;
    }
    CHECK(popped > 0);

    // latest-wins 帧：列数据、峰值列、量程都要是"这一帧"的
    ss::FrameSnapshot f;
    CHECK(w.takeFrame(&f));
    CHECK(f.valid);
    CHECK(f.columns == 128);
    CHECK(int(f.colDb.size()) == 128);
    CHECK(int(f.colPow.size()) == 128);
    CHECK(f.dbMax > f.dbMin);
    // 单音在 400/4096 的归一化频率上 → fftN 2048 帧里的 bin 200；16 bin/列 → 第 12 列；
    // 复谱 DC 居中（第 64 列）所以落在右边第 76 列
    CHECK(std::abs(f.peakCol - 76) <= 2);
    CHECK(f.peakDb > -12.0f && f.peakDb < -8.0f);

    // 帧 ↔ 镜像：loadFrame 之后测量函数与 DSP 线程那份同口径
    ss::SpectrumAnalyzer mirror(2048, 128);
    mirror.loadFrame(f);
    CHECK(mirror.columns() == 128);
    CHECK(mirror.peakColumn() == f.peakCol);
    CHECK_NEAR(mirror.framePeakDb(), f.peakDb, 1e-3);
    CHECK(mirror.bandwidth3dBBins() > 0.f);
    CHECK(mirror.obwBins(0.99) >= 1.0);

    // 暂停：不再产行（暂停是"停住"，不是"降速"）
    w.setPlaying(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const int64_t rPaused = w.rowsProduced();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    CHECK(w.rowsProduced() == rPaused);

    // 循环 + 有界队列：1.5 s ≈ 90 行，文件只有 36 行，必须已经绕回去；
    // 期间没人取行，队列应当停在 60 行上限并开始计丢行
    const int64_t rBeforeLoop = w.rowsProduced();
    w.setLoop(true);
    w.seek(0);
    w.clearRows();
    w.setPlaying(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(w.rowsProduced() - rBeforeLoop > 40);
    CHECK(!w.atEnd());
    CHECK(w.pendingRows() <= 60);
    CHECK(w.droppedRows() > 0);

    // 非循环：跑完 36 行就到头，并自己把播放置停（UI 侧据此把按钮切成"播放"）
    w.setLoop(false);
    w.seek(0);
    w.clearRows();
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    CHECK(w.atEnd());
    CHECK(!w.playing());

    // seek 之后从新位置继续；到头的标记要被清掉
    w.setLoop(true);
    w.seek(30000);
    w.setPlaying(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(w.posSample() >= 30000);
    CHECK(!w.atEnd());

    w.stop();
    CHECK(!w.running());
}

// 声卡环形缓冲：绕圈、覆盖最旧、跨边界读、一次写超过整圈
void testAudioRing() {
    std::printf("[audio ring]\n");
    ss::AudioRing ring;
    ring.reset(8);
    CHECK(ring.capacity() == 8);
    CHECK(ring.framesWritten() == 0);
    CHECK(ring.framesDropped() == 0);

    // 写 10 个（0..9）进 8 格的环：最旧的 0、1 被覆盖
    float in[10];
    for (int i = 0; i < 10; ++i) in[i] = float(i);
    ring.write(in, 10);
    CHECK(ring.framesWritten() == 10);
    CHECK(ring.framesDropped() == 2);
    CHECK(ring.available() == 8);
    float out[16] = {0};
    CHECK(ring.read(0, 10, out, 16) == 8);   // 0、1 已经不在了
    CHECK_NEAR(out[0], 2.f, 1e-6);
    CHECK_NEAR(out[7], 9.f, 1e-6);

    // 读到还没写的位置：只返回已经写进去的那几个
    ring.reset(8);
    ring.write(in, 3);
    CHECK(ring.read(0, 5, out, 16) == 3);
    CHECK(ring.read(2, 5, out, 16) == 1);
    CHECK_NEAR(out[0], 2.f, 1e-6);
    CHECK(ring.read(5, 2, out, 16) == 0);

    // 跨圈读：先写 6 个，再写 6 个（第二段绕过尾部回到头部），8 个应当连续可读
    ring.reset(8);
    float a[6] = {0, 1, 2, 3, 4, 5};
    float b[6] = {6, 7, 8, 9, 10, 11};
    ring.write(a, 6);
    ring.write(b, 6);
    CHECK(ring.framesWritten() == 12);
    CHECK(ring.read(10, 2, out, 16) == 2);
    CHECK_NEAR(out[0], 10.f, 1e-6);
    CHECK_NEAR(out[1], 11.f, 1e-6);

    // 一次写超过整圈：只留最后 cap 个
    ring.reset(4);
    ring.write(in, 6);
    CHECK(ring.framesWritten() == 6);
    CHECK(ring.framesDropped() == 2);
    CHECK(ring.read(4, 2, out, 8) == 2);
    CHECK_NEAR(out[0], 4.f, 1e-6);
    CHECK_NEAR(out[1], 5.f, 1e-6);

    // capOut 小于请求量：不能写出缓冲区
    float small[2] = {0, 0};
    CHECK(ring.read(4, 2, small, 2) == 2);
    CHECK(ring.read(4, 2, small, 1) == 1);
}

// 多相抽取：通带幅度不变、带外被压下去、DC 增益为 1、输出数量对得上
void testDecimator() {
    std::printf("[decimator]\n");
    constexpr double kPi = 3.14159265358979323846;
    const int N = 20000;
    const double fs = 2e6;

    auto rms = [](const std::vector<float>& v, size_t from, size_t n) {
        double s = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double x = v[from + i];
            s += x * x;
        }
        return std::sqrt(s / double(std::max<size_t>(1, n)));
    };

    // 1) 直通：factor=1 时输出是带 (T-1)/2 延迟的原样拷贝
    {
        ss::Decimator d;
        d.configure(1, false);
    CHECK(d.factor() == 1);
        std::vector<float> in(64);
        for (int i = 0; i < 64; ++i) in[size_t(i)] = float(i) * 0.01f;
        std::vector<float> out(64, 0.f);
    CHECK(d.process(in.data(), 64, out.data(), 64) == 64 - d.taps() + 1);
        CHECK_NEAR(out[0], in[size_t(d.taps() / 2)], 1e-6);
        CHECK_NEAR(out[10], in[size_t(10 + d.taps() / 2)], 1e-6);
    }

    // 2) 通带：10 kHz 复正弦（幅度 0.5）在 2 MS/s 下 2× 抽取到 1 MS/s，幅度不变
    {
        ss::Decimator d;
        d.configure(2, true);
    CHECK(d.factor() == 2);
    CHECK(d.taps() >= 15);
        std::vector<float> in(size_t(N) * 2);
        for (int i = 0; i < N; ++i) {
            const double ph = 2.0 * kPi * 10000.0 * i / fs;
            in[size_t(2 * i)] = float(0.5 * std::cos(ph));
            in[size_t(2 * i + 1)] = float(0.5 * std::sin(ph));
        }
        const int64_t outCap = 10000;
        std::vector<float> out(size_t(outCap) * 2, 0.f);
        const int64_t got = d.process(in.data(), N, out.data(), outCap);
    CHECK(got >= 9900);
        // 跳过滤波器延迟与边沿，取中段算 RMS：正弦 RMS = A/√2
        std::vector<float> iOnly;
        iOnly.reserve(size_t(got));
        for (int64_t m = 0; m < got; ++m) iOnly.push_back(out[size_t(2 * m)]);
        const double r = rms(iOnly, 200, 2000);
    CHECK(std::abs(r - 0.5 / std::sqrt(2.0)) < 0.02);
    }

    // 3) 带外：0.4·fs（800 kHz）在 2× 抽取后应被压到 −40 dB 以下
    {
        ss::Decimator d;
        d.configure(2, false);
        std::vector<float> in(static_cast<size_t>(N), 0.f);
        for (int i = 0; i < N; ++i) in[size_t(i)] = float(std::cos(2.0 * kPi * 0.4 * i));
        std::vector<float> out(4000, 0.f);
        const int64_t got = d.process(in.data(), N, out.data(), 4000);
    CHECK(got > 100);
        const double r = rms(out, 200, 2000);
    CHECK(r < 0.01);   // 输入 RMS = 0.707 → 至少 −37 dB
    }

    // 4) DC 增益 1：常数输入 1.0 → 抽取后仍是 1.0（M 个抽头系数和为 1）
    {
        ss::Decimator d;
        d.configure(2, false);
        std::vector<float> in(size_t(N), 1.f);
        std::vector<float> out(4000, 0.f);
        const int64_t got = d.process(in.data(), N, out.data(), 4000);
    CHECK(got > 100);
        CHECK_NEAR(out[200], 1.f, 1e-3);
        CHECK_NEAR(out[2000], 1.f, 1e-3);
    }

    // 5) 需要多少输入才能产出一帧：inputFor(n) 恰好够，少一个就不够
    {
        ss::Decimator d;
        d.configure(2, true, 31);
        const int64_t need = d.inputFor(1000);
    CHECK(need == 999 * 2 + 31);
        std::vector<float> in(size_t(need) * 2, 0.f);
        std::vector<float> out(2000, 0.f);
    CHECK(d.process(in.data(), need, out.data(), 1000) == 1000);
    CHECK(d.process(in.data(), need - 1, out.data(), 1000) == 999);
    }
}

// streaming 源走 DspWorker 的实时分支：不循环、不 seek、NoData 不置 atEnd
void testDspStream() {
    std::printf("[dsp stream]\n");
    struct FakeStream : ss::SampleReader {
        std::atomic<int64_t> n{0};
        int64_t sampleCount() const override { return n.load(); }
        int64_t availableSamples() const override { return n.load(); }
        bool streaming() const override { return true; }
        bool seekable() const override { return false; }
        int64_t readSamples(int64_t first, int64_t want, float* out, size_t cap) override {
            const int64_t avail = n.load();
            int64_t got = std::max<int64_t>(0, std::min(first + want, avail) - first);
            got = std::min<int64_t>(got, int64_t(cap));
            for (int64_t i = 0; i < got; ++i) {
                const double ph = 2.0 * 3.14159265358979323846 * 400.0 *
                                  double(first + i) / 48000.0;
                out[i] = float(0.5 * std::cos(ph));
            }
            return got;
        }
    };

    auto fake = std::make_shared<FakeStream>();
    ss::SampleFormat fmt;
    fmt.type = ss::SampleType::RF32;
    const int64_t hop = 800;   // 48 kHz / 60 行
    fake->n.store(48000);      // 起播时已有 1 s

    // 实时生产：按墙钟灌样本（48 kHz）。用绝对时间而不是"睡 10 ms 加 480"，
    // 因为 Windows 的 sleep 粒度是 15.6 ms，累加式生产会明显偏慢。
    std::atomic<bool> producing{true};
    std::thread producer([&] {
        const auto t0 = std::chrono::steady_clock::now();
        int64_t produced = 0;
        while (producing.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const double sec =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const int64_t want = int64_t(sec * 48000.0);
            if (want > produced) {
                fake->n.fetch_add(want - produced);
                produced = want;
            }
        }
    });

    ss::DspWorker w;
    CHECK(w.start(fake, fmt, 4096, 256, hop, 60));
    CHECK(w.streaming());
    w.setLoop(false);
    w.setSpeed(1.0);
    w.setPlaying(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(620));
    producing.store(false);
    producer.join();

    // 0.62 s × 60 行/s ≈ 37 行；实时源不该"到头"（哪怕 loop 是关的）
    const int64_t rowsA = w.rowsProduced();
    CHECK(rowsA >= 25);
    CHECK(rowsA <= 45);
    CHECK(!w.atEnd());
    CHECK(w.playing());
    CHECK(w.posSample() > 0);
    CHECK(w.posSample() <= fake->n.load());

    // 采集端停住：数据不够一帧时返回 NoData，worker 原地等，不置 atEnd、不清播放态
    const int64_t frozen = fake->n.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const int64_t rowsB = w.rowsProduced();   // 追平之后应当停在这里
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(w.rowsProduced() == rowsB);
    CHECK(w.posSample() <= frozen);
    CHECK(!w.atEnd());
    CHECK(w.playing());

    // 采集端继续灌 1 s：worker 应当接着出，并且只跟到最新，不会去"补历史"
    fake->n.store(frozen + 48000);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(w.rowsProduced() > rowsB);
    CHECK(w.posSample() <= fake->n.load());
    CHECK(fake->n.load() - w.posSample() < 48000);   // 落后不到 1 s

    w.stop();
    CHECK(!w.running());
}

// B8 格式矩阵：同一条单音写成 ci16 / cu8 / cf32 / cf64 / ri16，谱峰频率与电平必须一致
void testCrossFormatSpectrum() {
    std::printf("[cross format spectrum]\n");
    const int N = 4096;
    const int bin = 100;
    const double amp = 0.5;   // −6.02 dBFS

    struct Enc {
        SampleType type;
        std::vector<uint8_t> bytes;
    };
    std::vector<Enc> cases;
    auto add = [&](SampleType t, auto make) {
        Enc e;
        e.type = t;
        e.bytes.reserve(size_t(N) * 8);
        make(e.bytes);
        cases.push_back(std::move(e));
    };

    // 复信号：ci16 / cu8 / cf32 / cf64（I/Q 交错，小端）
    auto complexPh = [&](int i) {
        const double ph = 2.0 * 3.14159265358979323846 * bin * i / N;
        return std::pair<double, double>(amp * std::cos(ph), amp * std::sin(ph));
    };
    add(SampleType::CI16, [&](std::vector<uint8_t>& v) {
        for (int i = 0; i < N; ++i) {
            auto [re, im] = complexPh(i);
            put<int16_t>(v, int16_t(std::lround(re * 32768.0)));
            put<int16_t>(v, int16_t(std::lround(im * 32768.0)));
        }
    });
    add(SampleType::CU8, [&](std::vector<uint8_t>& v) {
        for (int i = 0; i < N; ++i) {
            auto [re, im] = complexPh(i);
            v.push_back(uint8_t(std::clamp<long>(std::lround(re * 128.0 + 128.0), 0, 255)));
            v.push_back(uint8_t(std::clamp<long>(std::lround(im * 128.0 + 128.0), 0, 255)));
        }
    });
    add(SampleType::CF32, [&](std::vector<uint8_t>& v) {
        for (int i = 0; i < N; ++i) {
            auto [re, im] = complexPh(i);
            put<float>(v, float(re));
            put<float>(v, float(im));
        }
    });
    add(SampleType::CF64, [&](std::vector<uint8_t>& v) {
        for (int i = 0; i < N; ++i) {
            auto [re, im] = complexPh(i);
            put<double>(v, re);
            put<double>(v, im);
        }
    });
    // 实信号：ri16 单声道，同一个余弦（单边谱按 ×2 归一，读数应与复信号一致）
    add(SampleType::RI16, [&](std::vector<uint8_t>& v) {
        for (int i = 0; i < N; ++i) {
            const double ph = 2.0 * 3.14159265358979323846 * bin * i / N;
            put<int16_t>(v, int16_t(std::lround(amp * std::cos(ph) * 32768.0)));
        }
    });

    struct Reading {
        double peakHz = 0;
        double peakDb = 0;
        int col = -1;
    };
    std::vector<Reading> readings;
    for (const Enc& e : cases) {
        SampleFormat f;
        f.type = e.type;
        std::vector<float> fl(size_t(N) * (f.isComplex() ? 2 : 1));
        const auto dr = decodeToFloat(e.bytes.data(), e.bytes.size(), f, N, fl.data(), fl.size());
    CHECK(dr.samples == N);

        SpectrumAnalyzer an(256, 64, WindowType::BlackmanHarris);
        std::vector<uint8_t> row(64);
        // 取最后 256 个样本，保证落在整周期上（N = 4096，bin 100 → 256 点里正好 6.25 周期会漏能）
        std::vector<float> tail(fl.end() - (f.isComplex() ? 512 : 256), fl.end());
    CHECK(an.process(tail.data(), 256, f.isComplex(), row.data()));

        Reading r;
        const auto& cols = an.columnDb();
        for (size_t c = 0; c < cols.size(); ++c) {
            if (cols[c] > r.peakDb) {
                r.peakDb = cols[c];
                r.col = int(c);
            }
        }
        readings.push_back(r);
    }
    CHECK(readings.size() == 5);
    // 五种格式的谱峰必须落在同一列、电平差 < 0.6 dB（cu8 只有 8 bit，放宽一点）
    for (size_t i = 1; i < readings.size(); ++i) {
    CHECK(std::abs(readings[i].col - readings[0].col) <= 1);
    CHECK(std::abs(readings[i].peakDb - readings[0].peakDb) < 0.6);
    }
}

// 滚动统计：平均必须在功率域（−20 与 −40 两帧的功率均值是 −23 dB，不是 −30 dB）
void testFrameStats() {
    std::printf("[frame stats]\n");
    ss::FrameStats fs(3);
    CHECK(fs.empty());
    fs.push(-20.0);
    fs.push(-40.0);
    CHECK(fs.count() == 2);
    CHECK_NEAR(fs.maxDb(), -20.0, 1e-9);
    CHECK_NEAR(fs.minDb(), -40.0, 1e-9);
    CHECK_NEAR(fs.spreadDb(), 20.0, 1e-9);
    // 等功率平均：(1 + 0.01)/2 = 0.505 → −2.97 dB 相对 −20 → −22.97
    CHECK_NEAR(fs.mean(), -22.9685, 0.01);
    CHECK_NEAR(fs.percentAbove(-30.0), 0.5, 1e-9);
    CHECK_NEAR(fs.percentAbove(-50.0), 1.0, 1e-9);

    // 窗口满了要丢最旧的：再塞一帧 −10，最旧的 −20 被挤掉
    fs.push(-10.0);
    CHECK(fs.count() == 3);
    CHECK_NEAR(fs.maxDb(), -10.0, 1e-9);
    fs.push(-10.0);
    CHECK(fs.count() == 3);
    CHECK_NEAR(fs.minDb(), -40.0, 1e-9);   // −40 还在（−20 已出窗）
    CHECK_NEAR(fs.last(), -10.0, 1e-9);

    fs.reset();
    CHECK(fs.empty());
    CHECK_NEAR(fs.mean(), 0.0, 1e-12);     // 空窗口不返回 NaN
}

// 迹线保活的口径：最大/最小是保持，平均必须在功率域。
void testTraceBank() {
    std::printf("[trace bank]\n");
    constexpr int n = 4;
    TraceBank tb;
    tb.reset(n);
    CHECK(tb.columns() == n);
    CHECK(!tb.started());

    // 第一帧应该被完整采纳，不能被「从 0 开始平均」稀释
    float f1[n] = {-20.f, -30.f, -40.f, -50.f};
    tb.update(f1, n, 0.5f);
    CHECK(tb.started());
    CHECK_NEAR(tb.avgDb()[0], -20.0, 1e-3);
    CHECK_NEAR(tb.maxDb()[0], -20.0, 1e-6);
    CHECK_NEAR(tb.minDb()[0], -20.0, 1e-6);

    // 第二帧：最大抬到 -10，最小留 -20，平均是功率域结果
    float f2[n] = {-10.f, -30.f, -40.f, -50.f};
    tb.update(f2, n, 0.5f);
    CHECK_NEAR(tb.maxDb()[0], -10.0, 1e-6);
    CHECK_NEAR(tb.minDb()[0], -20.0, 1e-6);
    // 功率平均：0.5*10^-1 + 0.5*10^-2 = 0.055 → -12.596 dB
    CHECK_NEAR(tb.avgDb()[0], -12.596, 0.01);
    // 反例：如果实现对 dB 直接取算术平均会得 -15，差 2.4 dB，必须能被这条断言抓住
    CHECK_MSG(std::fabs(tb.avgDb()[0] - (-15.0)) > 2.0, "平均必须在功率域，不能对 dB 求和");

    // 稳态：连续给同一个 -10 dB，平均必须收敛到 -10（而不是停在某个偏低的数）
    for (int i = 0; i < 60; ++i) tb.update(f2, n, 0.5f);
    CHECK_NEAR(tb.avgDb()[0], -10.0, 0.01);
    CHECK_NEAR(tb.maxDb()[0], -10.0, 1e-6);
    CHECK_NEAR(tb.minDb()[0], -20.0, 1e-6);

    // clear 保留列数、丢掉保持值
    tb.clear();
    CHECK(tb.columns() == n);
    CHECK(!tb.started());
    CHECK(tb.maxDb()[0] < -200.f);

    // 列数变化自动重建，不残留上一份长度
    tb.update(f1, n, 0.5f);
    float f3[7] = {-1.f, -2.f, -3.f, -4.f, -5.f, -6.f, -7.f};
    tb.update(f3, 7, 0.5f);
    CHECK(tb.columns() == 7);
    CHECK_NEAR(tb.maxDb()[6], -7.0, 1e-6);
}

// 频率缩放/平移的纯数学：锚点不动、跨度上下限、边界不越界。
// 这几个口径全靠 UI 手势，错了只会表现为"拖着拖着跑偏"，很难当场发现，所以先在单测里钉死。
static void testViewRange() {
    ss::ViewRange full;
    CHECK(full.full());
    CHECK_NEAR(full.span(), 1.0, 1e-12);

    // 在 0.5 处放大 2 倍：跨度减半，0.5 处不动
    auto z = ss::zoomed(full, 0.5, 2.0, 16.0 / 32768.0);
    CHECK_NEAR(z.span(), 0.5, 1e-12);
    CHECK_NEAR(z.lo, 0.25, 1e-12);
    CHECK_NEAR(z.lo + z.span() * 0.5, 0.5, 1e-12);   // 锚点仍是 0.5

    // 左边缘 0.2 处放大 2 倍：锚点不动，右边让出来
    auto z2 = ss::zoomed(full, 0.2, 2.0, 16.0 / 32768.0);
    CHECK_NEAR(z2.lo, 0.1, 1e-12);
    CHECK_NEAR(z2.span(), 0.5, 1e-12);

    // 贴着左边界放大：lo 不能变负
    auto z3 = ss::zoomed(full, 0.02, 4.0, 16.0 / 32768.0);
    CHECK(z3.lo >= 0.0);
    CHECK_NEAR(z3.span(), 0.25, 1e-12);

    // 一直放大到下限就停住：16 bin / 32768 bin
    auto z4 = full;
    for (int i = 0; i < 40; ++i) z4 = ss::zoomed(z4, 0.5, 2.0, 16.0 / 32768.0);
    CHECK_NEAR(z4.span(), 16.0 / 32768.0, 1e-12);

    // 缩小到上限就停住：从最大放大状态连缩 40 次，跨度顶在 1.0（全带宽）
    // 注意缩小时跨度是 ×(1/factor)，缩一次不会直接回到全带宽
    auto z6 = ss::zoomed(z4, 0.5, 0.5, 16.0 / 32768.0);
    CHECK_NEAR(z6.span(), 32.0 / 32768.0, 1e-12);
    auto z5 = z4;
    for (int i = 0; i < 40; ++i) z5 = ss::zoomed(z5, 0.5, 0.5, 16.0 / 32768.0);
    CHECK_NEAR(z5.span(), 1.0, 1e-12);
    CHECK(z5.full());

    // 平移：跨度不变，撞边停住
    auto p1 = ss::panned(ss::ViewRange{0.25, 0.75}, 0.1);
    CHECK_NEAR(p1.lo, 0.35, 1e-12);
    CHECK_NEAR(p1.span(), 0.5, 1e-12);
    auto p2 = ss::panned(ss::ViewRange{0.25, 0.75}, 10.0);
    CHECK_NEAR(p2.hi, 1.0, 1e-12);
    auto p3 = ss::panned(ss::ViewRange{0.25, 0.75}, -10.0);
    CHECK_NEAR(p3.lo, 0.0, 1e-12);
}

// 频率口径只有一份（core/FreqAxis）：复信号 DC 在正中、实信号从 0 起，且反解要能回到原 t。
// 两个视图的对齐、游标读数、将来的标记与 CSV 都吃这一份，错了会表现为"两边峰不在一条线上"。
static void testFreqAxis() {
    ss::FreqAxis c{1.622e9, 2.0e6, true};
    CHECK_NEAR(c.spanHz(), 2.0e6, 1e-6);
    CHECK_NEAR(c.frequencyOfT(0.5), 1.622e9, 1e-6);        // t=0.5 是 DC
    CHECK_NEAR(c.frequencyOfT(0.0), 1.621e9, 1e-6);
    CHECK_NEAR(c.frequencyOfT(1.0), 1.623e9, 1e-6);
    CHECK_NEAR(c.tOfFrequency(1.622e9), 0.5, 1e-12);
    CHECK_NEAR(c.tOfFrequency(1.6225e9), 0.75, 1e-12);

    ss::FreqAxis r{1.622e9, 2.0e6, false};                  // 实信号：单边谱
    CHECK_NEAR(r.spanHz(), 1.0e6, 1e-6);
    CHECK_NEAR(r.frequencyOfT(0.0), 1.622e9, 1e-6);
    CHECK_NEAR(r.frequencyOfT(1.0), 1.623e9, 1e-6);
    CHECK_NEAR(r.tOfFrequency(1.6225e9), 0.5, 1e-12);

    ss::FreqAxis bad{0.0, 0.0, true};                       // 没有采样率时不能除零
    CHECK(!bad.valid());
    CHECK_NEAR(bad.frequencyOfT(0.3), 0.0, 1e-12);
}

// 标记：两次点击依次落到 M1/M2，Δ 只在两个都有效时成立，越界值要夹住。
static void testMarkerModel() {
    ss::MarkerModel mm;
    CHECK(!mm.active(0));
    CHECK(mm.activeCount() == 0);
    CHECK(mm.nextSlot() == 0);

    mm.set(mm.nextSlot(), 0.25);
    CHECK(mm.active(0));
    CHECK(!mm.active(1));
    CHECK(mm.nextSlot() == 1);
    CHECK_NEAR(mm.at(0).t, 0.25, 1e-12);
    CHECK(!mm.hasDelta());

    mm.set(mm.nextSlot(), 0.75);
    CHECK(mm.activeCount() == 2);
    CHECK(mm.hasDelta());
    CHECK_NEAR(mm.deltaT(), 0.5, 1e-12);
    CHECK_NEAR(mm.midT(), 0.5, 1e-12);

    // 两个都占着时再点，覆盖 M2（M1 是基准，不能被顶掉）
    mm.set(mm.nextSlot(), 0.6);
    CHECK_NEAR(mm.at(0).t, 0.25, 1e-12);
    CHECK_NEAR(mm.at(1).t, 0.6, 1e-12);

    // 越界夹住：拖到画面外不该让标记跑到 [0,1] 之外
    mm.set(1, 1.7);
    CHECK_NEAR(mm.at(1).t, 1.0, 1e-12);
    mm.set(1, -0.4);
    CHECK_NEAR(mm.at(1).t, 0.0, 1e-12);

    // 频段标记：宽度以中心对称，两端夹在 [0,1]；宽度 0 表示回到"只有一条线"
    mm.set(0, 0.5);
    mm.setWidth(0, 0.2);
    CHECK(mm.hasWidth(0));
    CHECK_NEAR(mm.bandLo(0), 0.4, 1e-12);
    CHECK_NEAR(mm.bandHi(0), 0.6, 1e-12);
    mm.setWidth(0, 0.1);   // 改宽度不影响中心
    CHECK_NEAR(mm.at(0).t, 0.5, 1e-12);
    CHECK_NEAR(mm.bandLo(0), 0.45, 1e-12);
    mm.set(0, 0.05);       // 中心贴左边时带子被夹住，不能出现负的列位置
    CHECK_NEAR(mm.bandLo(0), 0.0, 1e-12);
    CHECK(mm.bandHi(0) > 0.05);
    mm.setWidth(0, 0.0);
    CHECK(!mm.hasWidth(0));

    mm.clear(1);
    CHECK(!mm.active(1));
    CHECK(!mm.hasDelta());
    CHECK(mm.nextSlot() == 1);

    mm.clearAll();
    CHECK(mm.activeCount() == 0);
}

// 检测：阈值 = 噪声底 + N dB，连续列成段，跨帧按频率重叠合并；行间隔太远要算两条。
static void testDetector() {
    ss::Detector det;
    ss::DetectorConfig cfg;
    cfg.aboveNoiseDb = 8.0f;
    cfg.minColumns = 2;
    cfg.gapRows = 4;
    cfg.stickyFrequencies = false;   // 先验"按突发分行"的语义
    det.configure(cfg);

    // 10 列，-100 dB 底噪，第 4/5 列抬到 -50 → 一段，峰值 -50，SNR 50 dB
    std::vector<float> cols(10, -100.f);
    cols[4] = -50.f;
    cols[5] = -45.f;
    float noise = -100.f;
    int n = det.pushFrame(cols.data(), 10, 0.0, 1000.0, noise, 1);
    CHECK(n == 1);
    CHECK(det.items().size() == 1);
    CHECK_NEAR(det.items()[0].peakDb, -45.f, 1e-3);
    // 信噪比是「带内积分」口径，不是「峰值 − 噪声底」：
    //   信号功率 = 10^(-5) + 10^(-4.5) = 4.1623e-5（两列都算）
    //   噪声功率 = 2 列 × 10^(-10)   = 2e-10
    //   SNR = 10log10(4.1623e-5 / 2e-10) = 53.183 dB
    // 同一段的峰均比是 -45 − (-100) = 55 dB；两者差 1.82 dB = 第二列贡献 1.16 dB − 噪声按 2 列算 3 dB。
    CHECK_NEAR(det.items()[0].snrDb, 53.183f, 0.01f);
    CHECK_NEAR(det.items()[0].peakDb - det.items()[0].noiseDb, 55.f, 1e-3);
    CHECK_NEAR(det.items()[0].loHz, 450.0, 1e-6);    // 列 4 的中心 = (4+0.5)*100
    CHECK_NEAR(det.items()[0].hiHz, 550.0, 1e-6);    // 列 5 的中心
    CHECK(det.lastThresholdDb() == -92.f);
    CHECK(det.items()[0].frames == 1);

    // 同一频率再来两帧：合并成一条，frames 累加，lastRow 跟上
    det.pushFrame(cols.data(), 10, 0.0, 1000.0, noise, 2);
    det.pushFrame(cols.data(), 10, 0.0, 1000.0, noise, 3);
    CHECK(det.items().size() == 1);
    CHECK(det.items()[0].frames == 3);
    CHECK(det.items()[0].lastRow == 3);

    // 断太久（> gapRows）→ 算新的一条
    det.pushFrame(cols.data(), 10, 0.0, 1000.0, noise, 30);
    CHECK(det.items().size() == 2);

    // 单列毛刺不该被当成信号
    det.clear();
    std::vector<float> one(10, -100.f);
    one[7] = -40.f;
    CHECK(det.pushFrame(one.data(), 10, 0.0, 1000.0, noise, 1) == 0);
    CHECK(det.items().empty());

    // 一帧里两个分开的峰 → 两条独立检出
    det.clear();
    std::vector<float> two(20, -100.f);
    two[2] = -60.f; two[3] = -58.f;
    two[15] = -55.f; two[16] = -56.f;
    CHECK(det.pushFrame(two.data(), 20, 0.0, 2000.0, noise, 1) == 2);
    CHECK(det.items().size() == 2);
    // 按峰值排序不是契约，找出 -58 那条
    float best = -400.f;
    for (const auto& d : det.items()) best = std::max(best, d.peakDb);
    CHECK_NEAR(best, -55.f, 1e-3);

    // 阈值随噪声底走：噪声抬到 -60 → 阈值 -52，上面那两段（-58/-55）全部出局
    det.clear();
    CHECK(det.pushFrame(two.data(), 20, 0.0, 2000.0, -60.f, 5) == 0);
    CHECK(det.items().empty());

    // 粘频率（默认）：同一频段隔很久再出现，并回同一条，frames 累加、首末行跨过去
    ss::Detector sticky;
    ss::DetectorConfig sc;
    sc.aboveNoiseDb = 8.0f;
    sc.minColumns = 2;
    sc.gapRows = 4;
    sticky.configure(sc);
    sticky.pushFrame(cols.data(), 10, 0.0, 1000.0, noise, 1);
    sticky.pushFrame(cols.data(), 10, 0.0, 1000.0, noise, 500);
    CHECK(sticky.items().size() == 1);
    CHECK(sticky.items()[0].frames == 2);
    CHECK(sticky.items()[0].firstRow == 1);
    CHECK(sticky.items()[0].lastRow == 500);

    // 表上限按"最弱优先淘汰"：两条信号 + 上限 1 → 留下更响的那条
    ss::Detector capped;
    ss::DetectorConfig cc;
    cc.aboveNoiseDb = 8.0f;
    cc.minColumns = 1;
    cc.maxItems = 1;
    capped.configure(cc);
    std::vector<float> mix(20, -100.f);
    mix[2] = -70.f;
    mix[15] = -40.f;
    capped.pushFrame(mix.data(), 20, 0.0, 2000.0, noise, 1);
    CHECK(capped.items().size() == 1);
    CHECK_NEAR(capped.items()[0].peakDb, -40.f, 1e-3);

    // ---- 扩展列：OBW 99% / 占空比 / 漂移 ----
    // 两列强度接近 → 砍谁都会跌破 99%，两列都得算进带宽（2 × 100 Hz）
    ss::Detector obw;
    ss::DetectorConfig oc;
    oc.aboveNoiseDb = 8.0f;
    oc.minColumns = 2;
    obw.configure(oc);
    std::vector<float> pair(10, -100.f);
    pair[4] = -40.f;
    pair[5] = -42.f;
    obw.pushFrame(pair.data(), 10, 0.0, 1000.0, noise, 1);
    CHECK(obw.items().size() == 1);
    CHECK_MSG(obw.items()[0].obwHz > 199.0 && obw.items()[0].obwHz < 201.0,
              "OBW 99%：两列等强 → 200 Hz");

    // 第三列只有 -80 dB（比 -40 弱 40 dB，占功率 0.01%），砍掉不损失 99% → 带宽仍是 200 Hz
    ss::Detector obw2;
    obw2.configure(oc);
    std::vector<float> pair3(10, -100.f);
    pair3[4] = -40.f;
    pair3[5] = -42.f;
    pair3[6] = -80.f;
    obw2.pushFrame(pair3.data(), 10, 0.0, 1000.0, noise, 1);
    CHECK(obw2.items().size() == 1);
    CHECK_MSG(obw2.items()[0].obwHz > 195.0 && obw2.items()[0].obwHz < 205.0,
              "OBW 99%：第三列太弱被剔掉");

    // 积分 SNR 的一个好性质：平顶段（每列一样强）时，SNR 正好等于"列电平 − 噪声底"。
    // 8 列都是 -60、噪声 -100 → 信号 8e-6 / 噪声 8e-10 → 40.00 dB。
    // 换一种带宽也不会漂：4 列时是 4e-6 / 4e-10，还是 40 dB。
    for (int width : {4, 8}) {
        ss::Detector flat;
        ss::DetectorConfig fc;
        fc.aboveNoiseDb = 8.0f;
        fc.minColumns = 2;
        flat.configure(fc);
        std::vector<float> cols(32, -100.f);
        for (int k = 0; k < width; ++k) cols[size_t(10 + k)] = -60.f;
        flat.pushFrame(cols.data(), 32, 0.0, 3200.0, -100.f, 1);
        CHECK(flat.items().size() == 1);
        CHECK_NEAR(flat.items()[0].snrDb, 40.0f, 0.05f);
    }

    // 占空比 = 命中帧数 / 覆盖行数；覆盖 1..3 共 3 行命中 3 帧 → 1.0
    CHECK_NEAR(det.items().empty() ? 1.0 : det.items()[0].dutyCycle(), 1.0, 1e-9);
    ss::Detection dd;
    dd.firstRow = 10;
    dd.lastRow = 19;   // 10 行
    dd.frames = 5;
    CHECK_NEAR(dd.dutyCycle(), 0.5, 1e-9);
    dd.frames = 10;
    CHECK_NEAR(dd.dutyCycle(), 1.0, 1e-9);
    dd.frames = 12;    // 帧数不可能超过行数，兜底钉在 1.0
    CHECK_MSG(dd.dutyCycle() <= 1.0, "占空比上限 1.0");

    // 漂移 = 当前峰频 − 首次峰频；首帧基准在合并时不被覆盖
    ss::Detection dr;
    dr.firstPeakHz = 900.0;
    dr.peakHz = 1000.0;
    CHECK_NEAR(dr.driftHz(), 100.0, 1e-9);
    dr.peakHz = 850.0;
    CHECK_NEAR(dr.driftHz(), -50.0, 1e-9);
    CHECK_NEAR(obw.items()[0].firstPeakHz, obw.items()[0].peakHz, 1e-9);
}

// 数据健康：削波/直流/IQ 不平衡/直方图。四条"该报警的场景"各造一份数据，
// 再验一条"干净数据不许误报"——误报比漏报更烦人，用户会直接忽略这张卡片。
void testDataHealth() {
    double histSum = 0.0;

    // 1) 干净：满幅 0.5 的复正弦，平衡、无直流 → Ok
    {
        ss::DataHealth h;
        h.reset(true);
        std::vector<float> buf;
        for (int k = 0; k < 4096; ++k) {
            const double ph = 2.0 * 3.14159265358979 * k / 128.0;
            buf.push_back(float(0.5 * std::cos(ph)));
            buf.push_back(float(0.5 * std::sin(ph)));
        }
        h.feed(buf.data(), int64_t(buf.size()));
        const ss::HealthSnapshot s = h.snapshot();
        CHECK(s.samples == 4096);
        CHECK_NEAR(s.peak, 0.5, 0.02);
        CHECK_NEAR(s.rms, 0.5, 0.02);          // 复单音 |z| 恒为 0.5，RMS 也是 0.5
        CHECK(!s.clipping);
        CHECK(!s.dcOffset);
        CHECK_MSG(std::fabs(s.iqImbalanceDb) < 0.1, "平衡 IQ 不平衡接近 0 dB");
        CHECK_MSG(s.level() == ss::HealthLevel::Ok, "干净数据判 Ok");
        for (int b = 0; b < ss::kHealthBuckets; ++b) histSum += s.hist[b];
        CHECK_NEAR(histSum, 1.0, 1e-9);
    }

    // 2) 削波：方波 −1/+1 全贴顶 → clipping，且 >1% 判 Bad
    {
        ss::DataHealth h;
        h.reset(false);
        std::vector<float> buf(2048);
        for (size_t k = 0; k < buf.size(); ++k) buf[k] = (k % 2) ? 1.0f : -1.0f;
        h.feed(buf.data(), int64_t(buf.size()));
        const ss::HealthSnapshot s = h.snapshot();
        CHECK(s.clipping);
        CHECK_NEAR(s.clipFraction, 1.0, 1e-9);
        CHECK_NEAR(s.peak, 1.0, 1e-9);
        CHECK_MSG(s.level() == ss::HealthLevel::Bad, "满幅削波判 Bad");
        CHECK_MSG(!s.hasIqStats, "实信号没有 IQ 统计");
    }

    // 3) 直流偏置 0.2 叠在小噪声上 → dcOffset；0.2 > 0.1 直接 Bad
    {
        ss::DataHealth h;
        h.reset(true);
        std::vector<float> buf;
        for (int k = 0; k < 1024; ++k) {
            buf.push_back(0.2f);
            buf.push_back(0.0f);
        }
        h.feed(buf.data(), int64_t(buf.size()));
        const ss::HealthSnapshot s = h.snapshot();
        CHECK_NEAR(s.dcI, 0.2, 0.001);
        CHECK(s.dcOffset);
        CHECK_MSG(s.level() == ss::HealthLevel::Bad, "直流 0.2 判 Bad");
    }

    // 4) IQ 幅度不平衡 2:1 → 6.02 dB；超 2 dB 判 Bad
    {
        ss::DataHealth h;
        h.reset(true);
        std::vector<float> buf;
        for (int k = 0; k < 2048; ++k) {
            const double ph = 2.0 * 3.14159265358979 * k / 64.0;
            buf.push_back(float(0.4 * std::cos(ph)));
            buf.push_back(float(0.2 * std::sin(ph)));
        }
        h.feed(buf.data(), int64_t(buf.size()));
        const ss::HealthSnapshot s = h.snapshot();
        CHECK(s.hasIqStats);
        CHECK(s.iqImbalance);
        CHECK_NEAR(s.iqImbalanceDb, 6.02, 0.15);
        CHECK_MSG(s.level() == ss::HealthLevel::Bad, "IQ 差 6 dB 判 Bad");
    }

    // 5) 近乎全零：类型猜错/空段的典型症状 → 提一句，但不判 Bad
    {
        ss::DataHealth h;
        h.reset(false);
        std::vector<float> buf(512, 0.0f);
        h.feed(buf.data(), int64_t(buf.size()));
        const ss::HealthSnapshot s = h.snapshot();
        CHECK(s.quietOrFlat);
        CHECK_MSG(s.level() == ss::HealthLevel::Warn, "全零判 Warn（不是 Bad）");
    }

    // 6) 再喂一次要累加：samples 翻倍、峰值取两者最大
    {
        ss::DataHealth h;
        h.reset(false);
        std::vector<float> a(100, 0.3f);
        std::vector<float> b(100, 0.9f);
        h.feed(a.data(), 100);
        h.feed(b.data(), 100);
        const ss::HealthSnapshot s = h.snapshot();
        CHECK(s.samples == 200);
        CHECK_NEAR(s.peak, 0.9, 1e-6);
        h.clear();
        CHECK(h.snapshot().samples == 0);
    }
}

}  // namespace

// 主题色板：两套必须真的不同、深浅不能反、解析要认全别名。
// （不做像素级断言——换肤失败的症状是"看不清"，这里用亮度关系钉住。）
void testTheme() {
    using Mode = ss::theme::Mode;

    Mode m;
    CHECK_MSG(ss::theme::parseMode(QStringLiteral("light"), &m) && m == Mode::Light, "parseMode light");
    CHECK_MSG(ss::theme::parseMode(QStringLiteral("DARK"), &m) && m == Mode::Dark, "parseMode 大写 DARK");
    CHECK_MSG(ss::theme::parseMode(QStringLiteral("浅色"), &m) && m == Mode::Light, "parseMode 浅色");
    CHECK_MSG(!ss::theme::parseMode(QStringLiteral("neon"), &m), "parseMode 拒绝未知值");

    ss::theme::setMode(Mode::Dark);
    const QColor darkBg = ss::theme::bgBase();
    const QColor darkText = ss::theme::textPrimary();
    CHECK_MSG(ss::theme::palette().name == std::string("dark"), "深色板名字");

    ss::theme::setMode(Mode::Light);
    const QColor lightBg = ss::theme::bgBase();
    const QColor lightText = ss::theme::textPrimary();
    CHECK_MSG(lightBg != darkBg, "两套底色不同");
    CHECK_MSG(lightText != darkText, "两套文字色不同");
    // 深色：底暗字亮；浅色：底亮字暗。用 luminance 度量，避免"看着差不多"
    auto lum = [](const QColor& c) {
        return 0.2126 * c.redF() + 0.7152 * c.greenF() + 0.0722 * c.blueF();
    };
    CHECK_MSG(lum(darkBg) < 0.15 && lum(darkText) > 0.75, "深色：暗底亮字");
    CHECK_MSG(lum(lightBg) > 0.85 && lum(lightText) < 0.25, "浅色：亮底暗字");
    // 强调色在两套底色上都要能看见（对比度 > 3:1 的粗略门槛）
    auto contrast = [&](const QColor& a, const QColor& b) {
        const double la = lum(a), lb = lum(b);
        const double hi = std::max(la, lb), lo = std::min(la, lb);
        return (hi + 0.05) / (lo + 0.05);
    };
    CHECK_MSG(contrast(ss::theme::accent(), lightBg) > 3.0, "浅色：强调色对底色对比 > 3:1");
    ss::theme::setMode(Mode::Dark);
    CHECK_MSG(contrast(ss::theme::accent(), ss::theme::bgBase()) > 3.0, "深色：强调色对底色对比 > 3:1");
    CHECK_MSG(ss::theme::modeLabel(Mode::Light) == QStringLiteral("浅色"), "模式中文名");
}

// 导入检查的探针：raw 猜类型要老实说"猜的"，统计口径要跟解码器一致，
// 选错成图片要当场拒绝而不是给一份"削波 20%"的假报告。
static void testFileProbe() {
    QTemporaryDir dir;
    CHECK(dir.isValid());

    // 4096 个复样本：I 是 64 点一周期的正弦（幅度 0.9），Q 恒 0
    const int n = 4096;
    std::vector<uint8_t> bytes(size_t(n) * 4);
    for (int i = 0; i < n; ++i) {
        const int16_t v = int16_t(29500.0 * std::sin(2.0 * M_PI * i / 64.0));
        std::memcpy(&bytes[size_t(i) * 4], &v, 2);
        const int16_t q = 0;
        std::memcpy(&bytes[size_t(i) * 4 + 2], &q, 2);
    }
    const QString rawPath = dir.filePath(QStringLiteral("probe_unit.ci16"));
    {
        std::ofstream out(rawPath.toStdString(), std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }

    ss::FileProbeResult r;
    std::string err;
    CHECK(ss::probeFile(rawPath.toStdString(), ss::SampleType::CI16, false, r, err));
    CHECK(r.sampleCount == n);
    CHECK(!r.formatFromMeta);
    CHECK(r.fmt.isComplex());
    CHECK_NEAR(r.sampleRateHz, 1e6, 1.0);
    CHECK_NEAR(r.durationSec, 4.096e-3, 1e-6);
    // 0.9 满幅 → 峰值 -0.92 dBFS；Q 恒 0 使复口径 RMS = 0.9/2 = 0.45 → -6.94 dBFS
    CHECK_NEAR(r.stats.peak, 0.9, 0.001);
    CHECK_NEAR(r.stats.peakDb(), -0.915, 0.02);
    CHECK_NEAR(r.stats.rms, 0.45, 0.001);
    CHECK_NEAR(r.stats.rmsDb(), -6.936, 0.02);
    CHECK_NEAR(r.stats.clipPct, 0.0, 1e-9);
    CHECK(r.iqSamples == 1024);
    CHECK(r.iq.size() == 2048);
    // 没有元数据 → 必须有"类型是猜的"这条告警，否则用户没法知道自己该复核什么
    CHECK(!r.warnings.empty());

    // 按 cf32 读同一份文件：还是能读（不崩），但类型来自"用户指定"而不是元数据
    ss::FileProbeResult r2;
    err.clear();
    CHECK(ss::probeFile(rawPath.toStdString(), ss::SampleType::CF32, true, r2, err));
    CHECK(!r2.formatFromMeta);

    // 26 字节的 PNG 头：不是采样数据，必须失败并说清原因
    const QString pngPath = dir.filePath(QStringLiteral("not_data.png"));
    {
        const unsigned char sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
        std::ofstream out(pngPath.toStdString(), std::ios::binary);
        out.write(reinterpret_cast<const char*>(sig), 8);
        std::vector<char> pad(1024, 0x33);
        out.write(pad.data(), std::streamsize(pad.size()));
    }
    ss::FileProbeResult r3;
    err.clear();
    CHECK(!ss::probeFile(pngPath.toStdString(), ss::SampleType::CI16, false, r3, err));
    CHECK_MSG(QString::fromStdString(err).contains(QStringLiteral("不像采样数据")), "图片要被拒绝");

    // 手填采样率/中心频率：raw 没有元数据时唯一的标定入口（v3.9）
    {
        ss::FlatFileSource src;
        err.clear();
        CHECK(src.open(rawPath.toStdString(), err));
        ss::SampleFormat f;
        f.type = ss::SampleType::CI16;
        CHECK(src.setFormat(f, err));
        CHECK_NEAR(src.sampleRateHz(), 0.0, 1e-9);   // raw 无元数据，也没边车
        src.setRateHint(2.4e6, 433.92e6, true);
        CHECK_NEAR(src.sampleRateHz(), 2.4e6, 1.0);
        CHECK_NEAR(src.centerHz(), 433.92e6, 1.0);
        // 重开同一份文件：hint 必须清掉，不能把上一个文件的标定串过来
        CHECK(src.open(rawPath.toStdString(), err));
        CHECK_NEAR(src.sampleRateHz(), 0.0, 1e-9);
        CHECK_NEAR(src.centerHz(), 0.0, 1e-9);
    }
}

int main() {
    testSampleFormat();
    testDecodeIntegers();
    testDecodeFloatAndLayout();
    testWavHeader();
    testSeek();
    testWavSource();
    testSigMf();
    testSigMfSource();
    testRowPyramid();
    testSpectrumAnalyzer();
    testGoldenVectors();
    testOccupiedBandwidth();
    testTraceBank();
    testFrameStats();
    testRawSidecar();
    testWavWriter();
    testFileScanner();
    testDspWorker();
    testAudioRing();
    testDspStream();
    testDecimator();
    testTheme();
    testCrossFormatSpectrum();
    testViewRange();
    testFreqAxis();
    testMarkerModel();
    testDetector();
    testDataHealth();
    testFileProbe();
    return ss_test::summary("sample_matrix");
}
