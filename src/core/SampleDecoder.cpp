#include "core/SampleDecoder.hpp"

#include <algorithm>
#include <cstring>
#include <type_traits>
#include <vector>

namespace ss {
namespace {

template <class T>
inline float convert(const uint8_t* p, double scale) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    if constexpr (std::is_floating_point_v<T>) {
        return static_cast<float>(v);
    } else if constexpr (std::is_unsigned_v<T>) {
        // 无符号按中值居中：cu8 的 128 -> 0.0
        const double half = static_cast<double>(T(1) << (sizeof(T) * 8 - 1));
        return static_cast<float>((static_cast<double>(v) - half) * scale);
    } else {
        return static_cast<float>(static_cast<double>(v) * scale);
    }
}

// 24 bit 打包（小端 3 字节）符号扩展
inline float convert24(const uint8_t* p, double scale) {
    int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                (static_cast<int32_t>(p[2]) << 16);
    if (v & 0x00800000) v |= ~0x00FFFFFF;
    return static_cast<float>(static_cast<double>(v) * scale);
}

// 从 base 起、步进 step 的一路成分流解码出 n 个样本（小端、已对齐）。
template <class T>
void streamLoop(const uint8_t* d, int64_t base, int64_t step, int64_t n, double scale,
                float* out, int32_t outStride) {
    for (int64_t i = 0; i < n; ++i) {
        out[i * outStride] = convert<T>(d + base + i * step, scale);
    }
}

void streamLoop24(const uint8_t* d, int64_t base, int64_t step, int64_t n, double scale,
                  float* out, int32_t outStride) {
    for (int64_t i = 0; i < n; ++i) {
        out[i * outStride] = convert24(d + base + i * step, scale);
    }
}

// 大端（或需要重排）时，把一路成分流抓成紧凑的小端缓冲。
void gatherSwapped(const uint8_t* d, int64_t base, int64_t step, int64_t n, int comp,
                   bool swapBytes, std::vector<uint8_t>& out) {
    out.resize(size_t(n) * size_t(comp));
    for (int64_t i = 0; i < n; ++i) {
        const uint8_t* src = d + base + i * step;
        uint8_t* dst = out.data() + size_t(i) * size_t(comp);
        if (swapBytes) {
            for (int a = 0; a < comp; ++a) dst[a] = src[comp - 1 - a];
        } else {
            std::memcpy(dst, src, size_t(comp));
        }
    }
}

// 解码一路流；返回实际样本数。bigEndian 时内部先抓成小端紧凑缓冲。
int64_t decodeStream(const uint8_t* d, size_t bytes, SampleType type, bool bigEndian,
                     int64_t base, int64_t step, int64_t n, float* out, size_t capFloats,
                     int32_t outStride) {
    if (!d || !out || n <= 0 || capFloats == 0) return 0;
    const int comp = [&] {
        SampleFormat t;
        t.type = type;
        return t.componentBytes();
    }();
    if (comp <= 0) return 0;

    // 按可用字节裁剪
    const int64_t avail = int64_t(bytes) - base - comp;
    if (avail < 0) return 0;
    const int64_t maxSamples = avail / step + 1;
    if (n > maxSamples) n = maxSamples;
    const int32_t stride = outStride > 0 ? outStride : 1;
    // 容量上限：capFloats 个槽位、步进 stride 时最多能放几个样本
    const int64_t fit = int64_t((capFloats - 1) / size_t(stride)) + 1;
    if (n > fit) n = fit;
    if (n <= 0) return 0;

    SampleFormat t;
    t.type = type;
    const double scale = 1.0 / t.fullScale();

    std::vector<uint8_t> packed;
    const uint8_t* src = d;
    int64_t sBase = base, sStep = step;
    if (bigEndian) {
        gatherSwapped(d, base, step, n, comp, true, packed);
        src = packed.data();
        sBase = 0;
        sStep = comp;
    }

    switch (type) {
        case SampleType::CI8:
        case SampleType::RI8:
            streamLoop<int8_t>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CU8:
        case SampleType::RU8:
            streamLoop<uint8_t>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CI16:
        case SampleType::RI16:
            streamLoop<int16_t>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CU16:
        case SampleType::RU16:
            streamLoop<uint16_t>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CI32:
        case SampleType::RI32:
            streamLoop<int32_t>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CU32:
        case SampleType::RU32:
            streamLoop<uint32_t>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CF32:
        case SampleType::RF32:
            streamLoop<float>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::CF64:
        case SampleType::RF64:
            streamLoop<double>(src, sBase, sStep, n, scale, out, stride);
            break;
        case SampleType::RI24:
            streamLoop24(src, sBase, sStep, n, scale, out, stride);
            break;
    }
    return n;
}

}  // namespace

int64_t requiredBytes(const SampleFormat& fmt, int64_t nSamples) {
    if (nSamples <= 0 || fmt.componentBytes() <= 0) return 0;
    const bool planar = fmt.planar && fmt.isComplex();
    const int64_t adv = planar ? fmt.planeStepBytes() : fmt.stepBytes();
    const int64_t tail = planar ? int64_t(fmt.componentBytes()) : fmt.sampleBytes();
    int64_t need = fmt.byteOffset + (nSamples - 1) * adv + tail;
    if (planar) {
        const int64_t qEnd = fmt.qPlaneBytes + (nSamples - 1) * adv + fmt.componentBytes();
        if (qEnd > need) need = qEnd;
    }
    return need;
}

DecodeResult decodePlaneToFloat(const uint8_t* data, size_t bytes, const SampleFormat& fmt,
                                int64_t nSamples, float* out, size_t capFloats,
                                int32_t outStride) {
    DecodeResult r;
    if (!data || !out || nSamples <= 0 || capFloats == 0) return r;
    const int64_t base = fmt.byteOffset + int64_t(fmt.channelIndex) * fmt.componentBytes();
    const int64_t got =
        decodeStream(data, bytes, fmt.type, fmt.bigEndian, base, fmt.planeStepBytes(), nSamples,
                     out, capFloats, outStride > 0 ? outStride : 1);
    r.samples = got;
    r.floats = got;
    r.bytesUsed = got > 0 ? base + (got - 1) * fmt.planeStepBytes() + fmt.componentBytes() : 0;
    return r;
}

DecodeResult decodeToFloat(const uint8_t* data, size_t bytes, const SampleFormat& fmt,
                           int64_t nSamples, float* out, size_t outCapacity) {
    DecodeResult r;
    if (!data || !out || nSamples <= 0 || outCapacity == 0) return r;

    const bool complex = fmt.isComplex();
    const int64_t comp = fmt.componentBytes();
    if (comp <= 0) return r;

    // 容量与字节双重约束
    if (complex) {
        const int64_t fit = int64_t(outCapacity / 2);
        if (nSamples > fit) nSamples = fit;
    } else {
        if (nSamples > int64_t(outCapacity)) nSamples = int64_t(outCapacity);
    }
    const int64_t need = requiredBytes(fmt, nSamples);
    if (need > int64_t(bytes)) {
        const bool planar = fmt.planar && complex;
        const int64_t adv = planar ? fmt.planeStepBytes() : fmt.stepBytes();
        const int64_t avail = int64_t(bytes) - fmt.byteOffset;
        if (avail < comp) return r;
        nSamples = (avail - comp) / adv + 1;
        if (nSamples <= 0) return r;
    }

    if (!complex) {
        const int64_t got = decodeStream(data, bytes, fmt.type, fmt.bigEndian, fmt.byteOffset,
                                         fmt.planeStepBytes(), nSamples, out, outCapacity, 1);
        r.samples = got;
        r.floats = got;
        r.bytesUsed = got > 0 ? fmt.byteOffset + (got - 1) * fmt.planeStepBytes() + comp : 0;
        return r;
    }

    int64_t iBase = 0, iStep = 0, qBase = 0, qStep = 0;
    if (fmt.planar) {
        iBase = fmt.byteOffset + int64_t(fmt.channelIndex) * comp;
        iStep = fmt.planeStepBytes();
        qBase = fmt.qPlaneBytes + int64_t(fmt.channelIndex) * comp;
        qStep = fmt.planeStepBytes();
    } else {
        iBase = fmt.byteOffset + int64_t(fmt.channelIndex) * 2 * comp;
        iStep = fmt.stepBytes();
        qBase = iBase + comp;
        qStep = fmt.stepBytes();
    }

    const int64_t gotI = decodeStream(data, bytes, fmt.type, fmt.bigEndian, iBase, iStep, nSamples,
                                      out, outCapacity, 2);
    if (gotI <= 0) return r;
    const int64_t gotQ = decodeStream(data, bytes, fmt.type, fmt.bigEndian, qBase, qStep, gotI,
                                      out + 1, outCapacity - 1, 2);
    r.samples = std::min(gotI, gotQ);
    r.floats = r.samples * 2;
    r.bytesUsed = r.samples > 0 ? qBase + (r.samples - 1) * qStep + comp : 0;
    return r;
}

}  // namespace ss
