// 一帧 FFT 的完整输出，供「DSP 线程算、UI 线程画」之间传递（文档 4.4 的帧总线）。
//
// 只放数据，不放算法：UI 侧拿到之后填进自己的 SpectrumAnalyzer 镜像，
// 带宽/CNR/OBW/信道功率这些测量仍然调用同一份实现，口径不会因为换了线程而分叉。
#pragma once

#include <cstdint>
#include <vector>

namespace ss {

struct FrameSnapshot {
    uint64_t seq = 0;         // 全局递增帧号（丢帧检测用）
    int64_t rowIndex = 0;     // 这帧对应的瀑布行号（从 1 开始，与检测表的 lastRow 同源）
    int64_t posSample = 0;    // 这行吃完之后的播放头
    int fftN = 0;
    int columns = 0;
    int binsPerCol = 1;
    std::vector<float> colDb;    // 每列 dBFS（columns 个）
    std::vector<double> colPow;  // 每列积分功率（线性，按 ENBW 归一）
    float dbMin = -120.f;
    float dbMax = -20.f;
    float noiseDb = -100.f;
    float peakDb = -20.f;
    int peakCol = 0;
    bool valid = false;
};

// 一行瀑布强度（uint8，量程已在写行时归一化）
struct RowSlice {
    int64_t rowIndex = 0;
    std::vector<uint8_t> data;
};

}  // namespace ss
