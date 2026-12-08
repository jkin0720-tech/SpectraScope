// WAV 片段写出：16 bit PCM（文档 2.3.4 / 9.3「导出」）。
//
// 口径（刻意定死，免得"导出的文件和我看到的不一样"）：
//   * 实信号 → 单声道。样本值按 ±1.0 = 0 dBFS 映射到 −32768…32767，超出就削平。
//   * 复信号 → 双声道，L = I、R = Q。这是 SDR# / HDSDR / USRP 存 IQ 录音的老约定，
//     比"只留 I 路"信息完整，也不需要我们解释什么是基带。
//   * 只做 16 bit 量化（本底约 −96 dBFS）。要比特级无损就用 SigMF / raw 切片。
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ss {

class WavWriter {
public:
    ~WavWriter();

    // channels 只允许 1（实信号）或 2（I/Q）；iq=true 时会写一条 LIST/INFO 标记，
    // 让自家读回路径知道"这是 I/Q，不是立体声音频"。sampleRate 取整到 Hz。
    bool open(const std::string& path, int channels, double sampleRate, bool iq, std::string* err);
    // 交错 float，frames 帧；内部做限幅与四舍五入。
    bool append(const float* interleaved, int64_t frames, std::string* err);
    // 回写 RIFF/data 长度并关文件；未 open 时直接 false。
    bool close(std::string* err);

    bool isOpen() const { return fp_ != nullptr; }
    int64_t frames() const { return frames_; }
    int channels() const { return channels_; }

private:
    std::FILE* fp_ = nullptr;
    int channels_ = 1;
    int sampleRate_ = 0;
    int64_t frames_ = 0;
    bool failed_ = false;
    long riffSizeOff_ = 4;
    long dataSizeOff_ = 0;
};

// float → int16 的单点换算（限幅 + 四舍五入），测试里直接钉边界值。
int16_t floatToPcm16(float v);

}  // namespace ss
