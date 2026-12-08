// WAV（RIFF）头解析：只读头部，不载入 data。
// 支持 PCM 8/16/24/32 bit、IEEE float 32/64、WAVE_FORMAT_EXTENSIBLE，单/双声道。
#pragma once

#include <cstdint>
#include <istream>
#include <string>

#include "core/SampleFormat.hpp"

namespace ss {

struct WavInfo {
    bool ok = false;
    std::string error;

    uint16_t formatTag = 0;      // 解析 extensible 之后的真实格式：1=PCM, 3=IEEE float
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    uint16_t blockAlign = 0;
    int64_t dataOffset = 0;      // data 块负载起点（文件内绝对偏移）
    int64_t dataBytes = 0;       // 按文件实际长度截断后的可用字节
    int64_t fileBytes = 0;

    // 我们自己的 IQ WAV：双声道 + LIST/INFO/ICMT 里写着 "SpectraScope IQ"，读回时按复信号解释。
    // 普通双声道音频没有这个标记，仍按"两路实信号，取 channel 0"处理。
    bool iqTagged = false;

    SampleFormat format;         // 映射出的解码格式（8 bit PCM -> RU8，24 bit -> RI24）
};

// 从流的开头解析；会移动流位置。
bool parseWavHeader(std::istream& in, WavInfo& out);

const char* wavFormatName(uint16_t tag);

}  // namespace ss
