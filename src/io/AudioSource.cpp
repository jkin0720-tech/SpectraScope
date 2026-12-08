#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "io/AudioSource.hpp"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace ss {

namespace {
constexpr int kBufCount = 8;   // 8 块 × 40 ms = 320 ms 的驱动侧排队
constexpr int kBufMs = 40;
constexpr int kBitsPerSample = 16;

std::string utf8Of(const wchar_t* w) {
    if (!w || !*w) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string s(size_t(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), need, nullptr, nullptr);
    return s;
}

// winmm 的回调是本项目的静态函数：dwInstance 传 AudioSource*，驱动线程直接落环
void CALLBACK waveInProc(HWAVEIN, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR) {
    auto* self = reinterpret_cast<AudioSource*>(inst);
    if (!self || msg != WIM_DATA) return;
    auto* hdr = reinterpret_cast<WAVEHDR*>(p1);
    if (!hdr) return;
    const int frames = int(hdr->dwBytesRecorded) / int(sizeof(int16_t));
    self->pushBlock(reinterpret_cast<const int16_t*>(hdr->lpData), frames);
    // 还活着就把这块重新排进队列（暂停播放时仍然采集，缓冲满则丢最旧——"回到现在"）
    if (self->ok() && frames >= 0) {
        auto* h = reinterpret_cast<HWAVEIN>(self->handleForCallback());
        if (h) waveInAddBuffer(h, hdr, sizeof(WAVEHDR));
    }
}

bool tryOpen(HWAVEIN* out, int deviceIndex, int rateHz, int channels, void* inst,
             std::string& err) {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = WORD(channels);
    wf.nSamplesPerSec = DWORD(rateHz);
    wf.wBitsPerSample = WORD(kBitsPerSample);
    wf.nBlockAlign = WORD(channels * kBitsPerSample / 8);
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    wf.cbSize = 0;
    const MMRESULT r = waveInOpen(out, UINT(deviceIndex), &wf, DWORD_PTR(&waveInProc),
                                  DWORD_PTR(inst), CALLBACK_FUNCTION);
    if (r != MMSYSERR_NOERROR) {
        *out = nullptr;
        char buf[128] = {0};
        waveInGetErrorTextA(r, buf, sizeof(buf));
        err = buf;
        return false;
    }
    return true;
}
}  // namespace

AudioSource::~AudioSource() { close(); }

std::vector<AudioSource::Device> AudioSource::devices() {
    std::vector<Device> list;
    const UINT n = waveInGetNumDevs();
    for (UINT i = 0; i < n; ++i) {
        WAVEINCAPSW caps{};
        if (waveInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) continue;
        Device d;
        d.index = int(i);
        d.name = utf8Of(caps.szPname);
        if (d.name.empty()) d.name = "输入设备 " + std::to_string(i);
        d.channels = int(caps.wChannels);
        list.push_back(std::move(d));
    }
    return list;
}

bool AudioSource::open(int deviceIndex, int wantRateHz, std::string& err) {
    close();
    err.clear();
    const auto list = devices();
    if (list.empty()) {
        err = "系统里没有可用的录音设备（waveIn 枚举为 0）";
        return false;
    }
    if (deviceIndex < 0 || deviceIndex >= int(list.size())) deviceIndex = 0;
    name_ = list[size_t(deviceIndex)].name;

    // 采样率：先试用户要的，再退 48k / 44.1k；单声道打不开就试双声道（下混）
    std::vector<int> rates{wantRateHz > 0 ? wantRateHz : 48000, 48000, 44100};
    rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
    HWAVEIN h = nullptr;
    std::string lastErr;
    for (int ch : {1, 2}) {
        for (int r : rates) {
            if (r <= 0) continue;
            if (tryOpen(&h, deviceIndex, r, ch, this, lastErr)) {
                rateHz_ = r;
                channels_ = ch;
                break;
            }
        }
        if (h) break;
    }
    if (!h) {
        err = "打开声卡失败：" + lastErr;
        return false;
    }
    handle_ = h;
    ring_.reset(int64_t(rateHz_) * 2);   // 文档 4.8：至少 2 s 缓冲

    // 准备缓冲并开录
    const int framesPerBuf = std::max(64, rateHz_ * kBufMs / 1000);
    bufs_.assign(kBufCount, std::vector<int16_t>(size_t(framesPerBuf) * size_t(channels_)));
    hdrs_.assign(kBufCount, nullptr);
    for (int i = 0; i < kBufCount; ++i) {
        auto* hdr = new WAVEHDR{};
        hdr->lpData = reinterpret_cast<LPSTR>(bufs_[size_t(i)].data());
        hdr->dwBufferLength = DWORD(bufs_[size_t(i)].size() * sizeof(int16_t));
        hdrs_[size_t(i)] = hdr;
        if (waveInPrepareHeader(h, hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR ||
            waveInAddBuffer(h, hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            err = "声卡缓冲准备失败（waveInPrepareHeader/waveInAddBuffer）";
            close();
            return false;
        }
    }
    alive_.store(true);
    if (waveInStart(h) != MMSYSERR_NOERROR) {
        err = "waveInStart 失败";
        close();
        return false;
    }
    return true;
}

void AudioSource::close() {
    auto* h = reinterpret_cast<HWAVEIN>(handle_);
    if (!h) return;
    alive_.store(false);
    handle_ = nullptr;   // 回调看到 handle 为空就不再加 buffer
    waveInReset(h);      // 同步归还所有缓冲（会等回调返回，之后才动内存）
    waveInStop(h);
    waveInClose(h);
    for (void* p : hdrs_) delete reinterpret_cast<WAVEHDR*>(p);
    hdrs_.clear();
    bufs_.clear();
}

void AudioSource::pushBlock(const int16_t* pcm, int frames) {
    if (!alive_.load() || !pcm || frames <= 0) return;
    // 双声道设备下混成单声道：实时频谱只需要一路
    if (channels_ == 2) {
        static thread_local std::vector<float> mono;
        mono.resize(size_t(frames));
        for (int i = 0; i < frames; ++i)
            mono[size_t(i)] = 0.5f * (float(pcm[2 * i]) + float(pcm[2 * i + 1])) / 32768.f;
        ring_.write(mono.data(), frames);
        return;
    }
    static thread_local std::vector<float> mono;
    mono.resize(size_t(frames));
    for (int i = 0; i < frames; ++i) mono[size_t(i)] = float(pcm[i]) / 32768.f;
    ring_.write(mono.data(), frames);
}

int64_t AudioSource::readSamples(int64_t firstSample, int64_t n, float* out, size_t capFloats) {
    return ring_.read(firstSample, n, out, int64_t(capFloats));
}

}  // namespace ss
