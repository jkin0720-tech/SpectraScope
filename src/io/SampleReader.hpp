// 样本源抽象：DSP 线程只认这五个方法，不关心数据是文件还是声卡（文档 4.4/4.8）。
//
// 文件源（FlatFileSource）是「随机可定位、总长已知」；声卡源（AudioSource）是
// 「只能读最近一段、总长一直在长」。两者的差别只体现在 streaming()/seekable()
// 两个谓词上，DspWorker 用它们决定要不要走实时分支（不循环、不 seek、落后即贴最新）。
#pragma once

#include <cstdint>
#include <cstddef>

namespace ss {

class SampleReader {
public:
    virtual ~SampleReader() = default;

    // 当前可见的总样本数：文件是定值，声卡是「已采集到第几个」（单调增长）
    virtual int64_t sampleCount() const = 0;

    // 从 firstSample 起读 n 个样本到 out（复信号 2 float/样本），返回实际样本数。
    // 实现必须自己加锁：调用方是 DSP 线程，可能与 UI 线程的导出/统计并发。
    virtual int64_t readSamples(int64_t firstSample, int64_t n, float* out, size_t capFloats) = 0;

    // 流式源：数据边来边读，不能回头、不会「到头」
    virtual bool streaming() const { return false; }
    // 能否随机定位（声卡不能，界面上要把入/出点、循环、拖动时间轴关掉）
    virtual bool seekable() const { return true; }
    // 采集端已经攒到第几个样本（流式源用它判断「这一帧够不够」）
    virtual int64_t availableSamples() const { return sampleCount(); }
};

}  // namespace ss
