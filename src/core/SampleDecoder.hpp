// 字节流 -> 归一化 float。复信号输出 I/Q 交错（2 float/样本），实信号 1 float/样本。
// 整数类型按满量程归一化到 ±1.0（文档 2.3.1），满量程 = 0 dBFS。
//
// 设计：所有布局都归约成「单平面解码」——一次只跑一路连续的成分流（I 或 Q 或唯一的实样本流），
// 由调用方决定输出步进。交错 I/Q 就是两次单平面解码（Q 起点偏移一个成分宽度）。
#pragma once

#include <cstddef>
#include <cstdint>

#include "core/SampleFormat.hpp"

namespace ss {

struct DecodeResult {
    int64_t samples = 0;    // 成功解码的样本数
    int64_t floats = 0;     // 写入 out 的 float 个数
    int64_t bytesUsed = 0;  // 实际消耗的源字节数
};

// 解码一路成分流。outStride = 输出数组中相邻样本的 float 间隔（交错 I/Q 时为 2）。
DecodeResult decodePlaneToFloat(const uint8_t* data, size_t bytes, const SampleFormat& fmt,
                                int64_t nSamples, float* out, size_t capFloats,
                                int32_t outStride = 1);

// 便捷入口：按 fmt 的布局（交错 / planar）解码出完整复样本或实样本。
DecodeResult decodeToFloat(const uint8_t* data, size_t bytes, const SampleFormat& fmt,
                           int64_t nSamples, float* out, size_t outCapacity);

// 一段缓冲区覆盖 nSamples 个样本所需的字节数（含 stride 与 planar 跨度）；失败返回 -1。
int64_t requiredBytes(const SampleFormat& fmt, int64_t nSamples);

}  // namespace ss
