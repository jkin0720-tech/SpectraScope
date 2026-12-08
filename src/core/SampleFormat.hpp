// 样点格式：文档 2.3.1 的矩阵在这里落成类型。
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace ss {

// 命名沿用 SigMF core:datatype，唯一例外是 RI24（WAV PCM 24 bit 打包，SigMF 里没有）。
enum class SampleType : uint8_t {
    CI8, CI16, CI32,
    CU8, CU16, CU32,
    CF32, CF64,
    RI8, RU8, RI16, RU16, RI32, RU32, RF32, RF64,
    RI24,
};

struct SampleFormat {
    SampleType type = SampleType::CI16;
    bool bigEndian = false;
    // 复信号样本排列：false = I/Q 交错（I0 Q0 I1 Q1 …），true = 分离通道（先整段 I 再整段 Q）
    bool planar = false;
    int64_t byteOffset = 0;   // 数据区起点之后额外跳过的字节
    int64_t qPlaneBytes = 0;  // planar 时 Q 平面相对数据区起点的字节偏移
    int32_t stride = 1;       // 每样本间隔（单位：样本），1 = 紧密排列
    int32_t channels = 1;     // 交错通道数（>1 表示多通道交错，只取 channelIndex 这一路）
    int32_t channelIndex = 0;

    int componentBytes() const;
    bool isComplex() const;
    bool isFloat() const;
    bool isSigned() const;
    double fullScale() const;   // 归一化除数：整数类型满量程
    int64_t sampleBytes() const { return int64_t(componentBytes()) * (isComplex() ? 2 : 1); }
    // 单个「平面 / 通道流」中相邻样本的字节间隔
    int64_t planeStepBytes() const {
        return int64_t(componentBytes()) * channels * stride;
    }
    // 交错布局下相邻复样本的字节间隔（planar 时用 planeStepBytes）
    int64_t stepBytes() const { return sampleBytes() * channels * stride; }

    static std::optional<SampleType> typeFromSigMf(std::string_view name);
    static std::string_view typeToSigMf(SampleType t);  // RI24 返回空串
};

}  // namespace ss
