#include "io/WavWriter.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ss {

namespace {

void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v & 0xFF));
    b.push_back(uint8_t((v >> 8) & 0xFF));
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t((v >> (8 * i)) & 0xFF));
}

}  // namespace

int16_t floatToPcm16(float v) {
    if (!(v == v)) return 0;   // NaN 落 0，别让它变成"最大的噪声"
    const double x = std::round(double(v) * 32767.0);
    if (x > 32767.0) return 32767;
    if (x < -32768.0) return -32768;
    return int16_t(x);
}

WavWriter::~WavWriter() {
    if (fp_) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
}

bool WavWriter::open(const std::string& path, int channels, double sampleRate, bool iq,
                     std::string* err) {
    if (fp_) {
        if (err) *err = "writer 已经 open 过";
        return false;
    }
    if (channels != 1 && channels != 2) {
        if (err) *err = "WAV 只支持 1（实信号）或 2（I/Q）声道";
        return false;
    }
    const long long rate = std::llround(sampleRate);
    if (!(sampleRate > 0) || rate <= 0 || rate > 0x7FFFFFFFLL) {
        if (err) *err = "采样率无效，写不了 WAV 头";
        return false;
    }
    fp_ = std::fopen(path.c_str(), "wb");
    if (!fp_) {
        if (err) *err = "无法创建文件：" + path;
        return false;
    }
    channels_ = channels;
    sampleRate_ = int(rate);
    frames_ = 0;
    failed_ = false;

    // 44 字节规范头（可选的 LIST/INFO 夹在 fmt 与 data 之间），data 长度先写 0，close() 里回填
    std::vector<uint8_t> h;
    h.reserve(44 + 64);
    h.insert(h.end(), {'R', 'I', 'F', 'F'});
    riffSizeOff_ = 4;
    put32(h, 0);   // RIFF size，close 回填
    h.insert(h.end(), {'W', 'A', 'V', 'E'});
    h.insert(h.end(), {'f', 'm', 't', ' '});
    put32(h, 16);
    put16(h, 1);   // PCM
    put16(h, uint16_t(channels_));
    put32(h, uint32_t(sampleRate_));
    const uint32_t blockAlign = uint32_t(2 * channels_);
    put32(h, uint32_t(sampleRate_) * blockAlign);
    put16(h, uint16_t(blockAlign));
    put16(h, 16);  // bits per sample
    if (iq) {
        // LIST{ INFO{ ICMT "<标记>" } }：标记写成固定串，读回时按"双声道 = I/Q"解释
        std::string msg = "SpectraScope IQ: L=I R=Q, complex sample rate = header rate";
        if (msg.size() & 1) msg.push_back('\0');   // ICMT 也要 2 字节对齐
        h.insert(h.end(), {'L', 'I', 'S', 'T'});
        put32(h, uint32_t(4 + 8 + msg.size()));
        h.insert(h.end(), {'I', 'N', 'F', 'O'});
        h.insert(h.end(), {'I', 'C', 'M', 'T'});
        put32(h, uint32_t(msg.size()));
        h.insert(h.end(), msg.begin(), msg.end());
    }
    h.insert(h.end(), {'d', 'a', 't', 'a'});
    dataSizeOff_ = long(h.size());
    put32(h, 0);   // data size，close 回填
    if (std::fwrite(h.data(), 1, h.size(), fp_) != h.size()) {
        if (err) *err = "写 WAV 头失败（磁盘满？）";
        failed_ = true;
        return false;
    }
    return true;
}

bool WavWriter::append(const float* interleaved, int64_t frames, std::string* err) {
    if (!fp_ || failed_) {
        if (err) *err = "writer 未就绪";
        return false;
    }
    if (!interleaved || frames <= 0) return true;
    std::vector<int16_t> pcm(size_t(frames) * size_t(channels_));
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = floatToPcm16(interleaved[i]);
    const size_t bytes = pcm.size() * sizeof(int16_t);
    if (std::fwrite(pcm.data(), 1, bytes, fp_) != bytes) {
        if (err) *err = "写 WAV 数据失败（磁盘满？）";
        failed_ = true;
        return false;
    }
    frames_ += frames;
    return true;
}

bool WavWriter::close(std::string* err) {
    if (!fp_) {
        if (err) *err = "writer 未打开";
        return false;
    }
    bool ok = !failed_;
    const uint64_t dataBytes = uint64_t(frames_) * 2u * uint64_t(channels_);
    if (dataBytes > 0xFFFFFFFFull - 36ull) {
        // >4 GB 是 RF64 的领域，这里明确拒绝而不是写一个坏头
        if (err) *err = "片段超过 4 GB，WAV（RIFF）装不下，请改用 SigMF 或 raw";
        ok = false;
    } else {
        const uint32_t riffSize = uint32_t(36ull + dataBytes);
        const uint32_t dataSize = uint32_t(dataBytes);
        uint8_t b[4];
        auto patch = [&](long off, uint32_t v) {
            for (int i = 0; i < 4; ++i) b[i] = uint8_t((v >> (8 * i)) & 0xFF);
            if (std::fseek(fp_, off, SEEK_SET) != 0 || std::fwrite(b, 1, 4, fp_) != 4) ok = false;
        };
        patch(long(riffSizeOff_), riffSize);
        patch(dataSizeOff_, dataSize);
        if (std::fseek(fp_, 0, SEEK_END) != 0) ok = false;
    }
    if (std::fclose(fp_) != 0) ok = false;
    fp_ = nullptr;
    if (!ok && err && err->empty()) *err = "WAV 收尾失败";
    return ok;
}

}  // namespace ss
