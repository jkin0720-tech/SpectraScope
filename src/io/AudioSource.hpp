// 声卡源（文档 2.3.3「可选实时输入」、4.8「声卡/实时流」）。
//
// 用系统自带的 winmm（waveIn）而不是 QtMultimedia：mingw 版 Qt 6 的 multimedia
// 后端会拖进整套 ffmpeg DLL，免安装包要胖一圈；而这里只需要「16-bit PCM 单声道、
// 固定采样率」这一种输入，waveIn 二十行就够，winmm.dll 本来就在系统里。
//
// 采集回调在驱动线程上跑，只做两件事：int16 → float、写环形缓冲（满则丢最旧）。
// 所有解码/FFT 都在 DspWorker 里，绝不回到 UI 线程（文档 4.4）。
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "io/AudioRing.hpp"
#include "io/SampleReader.hpp"

namespace ss {

class AudioSource : public SampleReader {
public:
    struct Device {
        int index = 0;
        std::string name;
        int channels = 0;
    };

    AudioSource() = default;
    ~AudioSource() override;
    AudioSource(const AudioSource&) = delete;
    AudioSource& operator=(const AudioSource&) = delete;

    // 系统里能录的输入设备（winmm 口径）；没有设备时返回空表
    static std::vector<Device> devices();

    // 打开设备：单声道 16-bit PCM，采样率按 wantRateHz，不支持时退到 44100/48000
    bool open(int deviceIndex, int wantRateHz, std::string& err);
    void close();
    bool ok() const { return handle_ != nullptr; }
    int sampleRateHz() const { return rateHz_; }
    const std::string& deviceName() const { return name_; }
    int64_t framesDropped() const { return ring_.framesDropped(); }

    // ---- SampleReader ----
    int64_t sampleCount() const override { return ring_.framesWritten(); }
    int64_t availableSamples() const override { return ring_.framesWritten(); }
    int64_t readSamples(int64_t firstSample, int64_t n, float* out, size_t capFloats) override;
    bool streaming() const override { return true; }
    bool seekable() const override { return false; }

    // 只给 winmm 的采集回调（驱动线程）调用：把一块 PCM 追加进环形缓冲
    void pushBlock(const int16_t* pcm, int frames);
    // 回调里重新排队缓冲要用；close() 期间返回 nullptr
    void* handleForCallback() const { return handle_; }
    int channels() const { return channels_; }

private:
    void* handle_ = nullptr;                 // HWAVEIN
    std::atomic<bool> alive_{false};
    std::vector<std::vector<int16_t>> bufs_; // 每块 kBufMs 毫秒
    std::vector<void*> hdrs_;                // WAVEHDR（避免在头文件里 include windows.h）
    AudioRing ring_;
    int rateHz_ = 48000;
    int channels_ = 1;
    std::string name_;
};

}  // namespace ss
