#include "io/WavReader.hpp"

#include <algorithm>
#include <cstring>
#include <string>

namespace ss {
namespace {

uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool readExact(std::istream& in, void* dst, size_t n) {
    in.read(static_cast<char*>(dst), std::streamsize(n));
    return in.gcount() == std::streamsize(n);
}

}  // namespace

const char* wavFormatName(uint16_t tag) {
    switch (tag) {
        case 1: return "PCM";
        case 3: return "IEEE float";
        case 6: return "A-law";
        case 7: return "mu-law";
        case 0xFFFE: return "extensible";
        default: return "unknown";
    }
}

bool parseWavHeader(std::istream& in, WavInfo& out) {
    out = WavInfo{};
    in.clear();
    in.seekg(0, std::ios::beg);
    if (!in) {
        out.error = "无法读取文件";
        return false;
    }
    in.seekg(0, std::ios::end);
    out.fileBytes = int64_t(in.tellg());
    in.seekg(0, std::ios::beg);

    uint8_t riff[12];
    if (!readExact(in, riff, 12)) {
        out.error = "文件过短，不是 WAV";
        return false;
    }
    if (std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) {
        out.error = "缺少 RIFF/WAVE 标识";
        return false;
    }

    bool haveFmt = false;
    bool haveData = false;
    for (;;) {
        uint8_t hdr[8];
        if (!readExact(in, hdr, 8)) break;
        char id[5] = {char(hdr[0]), char(hdr[1]), char(hdr[2]), char(hdr[3]), 0};
        const uint32_t size = rd32(hdr + 4);

        if (std::memcmp(id, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < 16 || !readExact(in, fmt, 16)) {
                out.error = "fmt 块不完整";
                return false;
            }
            out.formatTag = rd16(fmt + 0);
            out.channels = rd16(fmt + 2);
            out.sampleRate = rd32(fmt + 4);
            out.blockAlign = rd16(fmt + 12);
            out.bitsPerSample = rd16(fmt + 14);

            if (out.formatTag == 0xFFFE && size >= 40) {
                // extensible：跳过 cbSize + validBits + channelMask，取 SubFormat GUID 前 2 字节
                uint8_t extra[26];
                if (!readExact(in, extra, 26)) {
                    out.error = "extensible fmt 块不完整";
                    return false;
                }
                out.formatTag = rd16(extra + 24);
                // 已读 16 + 26 = 42 字节，其余补齐
                if (size > 42) in.seekg(std::streamoff(size - 42), std::ios::cur);
            } else if (size > 16) {
                in.seekg(std::streamoff(size - 16), std::ios::cur);
            }
            haveFmt = true;
        } else if (std::memcmp(id, "data", 4) == 0) {
            out.dataOffset = int64_t(in.tellg());
            const int64_t available = out.fileBytes - out.dataOffset;
            out.dataBytes = int64_t(size) <= available ? int64_t(size) : available;
            haveData = true;
            break;  // data 之后不再需要的块不解析
        } else {
            if (size == 0) break;
            if (std::memcmp(id, "LIST", 4) == 0) {
                // LIST/INFO 里可能带我们写的 IQ 标记（ICMT）。只读前 512 字节，够用。
                const uint32_t take = std::min<uint32_t>(size, 512);
                std::string blob(take, '\0');
                if (take && readExact(in, &blob[0], take) &&
                    blob.find("SpectraScope IQ") != std::string::npos) {
                    out.iqTagged = true;
                }
                if (size > take) in.seekg(std::streamoff(size - take + (size & 1)), std::ios::cur);
                else if (size & 1) in.seekg(1, std::ios::cur);
            } else {
                in.seekg(std::streamoff(size + (size & 1)), std::ios::cur);  // 块按 2 字节对齐
            }
            if (!in) break;
        }
    }

    if (!haveFmt) {
        out.error = "缺少 fmt 块";
        return false;
    }
    if (!haveData) {
        out.error = "缺少 data 块";
        return false;
    }
    if (out.channels < 1 || out.channels > 8) {
        out.error = "声道数不支持（仅 1–8）";
        return false;
    }

    SampleFormat f;
    f.channels = out.channels;
    f.channelIndex = 0;
    f.byteOffset = 0;
    if (out.formatTag == 1) {
        switch (out.bitsPerSample) {
            case 8: f.type = SampleType::RU8; break;   // PCM 8 bit 是无符号
            case 16: f.type = SampleType::RI16; break;
            case 24: f.type = SampleType::RI24; break;  // 3 字节打包
            case 32: f.type = SampleType::RI32; break;
            default:
                out.error = "PCM 位深不支持（仅 8/16/24/32）";
                return false;
        }
    } else if (out.formatTag == 3) {
        switch (out.bitsPerSample) {
            case 32: f.type = SampleType::RF32; break;
            case 64: f.type = SampleType::RF64; break;
            default:
                out.error = "浮点位深不支持（仅 32/64）";
                return false;
        }
    } else {
        out.error = std::string("WAV 编码不支持：") + wavFormatName(out.formatTag) +
                    "（仅 PCM / IEEE float）";
        return false;
    }

    out.format = f;
    // 带我们自己 IQ 标记的双声道 WAV：把两路解释成 I/Q 交错，采样率就是"复样本率"。
    // 这样导出→再打开，频谱位置与带宽完全不变；不带标记的双声道仍按实信号 channel 0 读。
    if (out.iqTagged && out.channels == 2) {
        if (out.formatTag == 1 && out.bitsPerSample == 16) {
            f.type = SampleType::CI16;
        } else if (out.formatTag == 3 && out.bitsPerSample == 32) {
            f.type = SampleType::CF32;
        } else {
            out.error = "IQ WAV 只支持 PCM16 / float32 双声道";
            return false;
        }
        f.channels = 1;
        f.channelIndex = 0;
        out.format = f;
    }
    out.ok = true;
    return true;
}

}  // namespace ss
