#include "io/FlatFileSource.hpp"

#include <algorithm>

#include "core/SampleDecoder.hpp"

namespace ss {
namespace {

std::string toLower(std::string s) {
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string extOf(const std::string& path) {
    const auto slash = path.find_last_of("/\\");
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    if (slash != std::string::npos && dot < slash) return {};
    return toLower(path.substr(dot));
}

}  // namespace

double FlatFileSource::sampleRateHz() const {
    if (rateHint_ > 0) return rateHint_;   // 用户手填的优先：raw 只能靠这个
    if (sigmf_.ok) return sigmf_.sampleRateHz;
    if (wav_.ok) return double(wav_.sampleRate);
    if (sidecar_.ok) return sidecar_.sampleRateHz;
    return 0.0;
}

double FlatFileSource::centerHz() const {
    if (hasCenterHint_) return centerHint_;
    if (sigmf_.ok) return sigmf_.hasCenterFreq ? sigmf_.centerHz : 0.0;
    return sidecar_.ok ? sidecar_.centerHz : 0.0;
}

void FlatFileSource::setRateHint(double rateHz, double centerHz, bool hasCenter) {
    rateHint_ = rateHz > 0 ? rateHz : 0.0;
    centerHint_ = centerHz;
    hasCenterHint_ = hasCenter;
}

bool FlatFileSource::open(const std::string& path, std::string& err) {
    path_ = path;
    in_.close();
    wav_ = WavInfo{};
    sigmf_ = SigMfMeta{};
    sidecar_ = RawSidecar{};
    rateHint_ = 0.0;
    centerHint_ = 0.0;
    hasCenterHint_ = false;

    const std::string ext = extOf(path);
    std::string dataPath = path;

    // --- SigMF：先解析元数据，再去开数据文件 ---
    if (ext == ".sigmf-meta") {
        SigMfMeta meta;
        if (!loadSigMfMetaFile(path, meta)) {
            err = "SigMF 元数据解析失败：" + meta.error;
            return false;
        }
        sigmf_ = meta;
        dataPath = sigMfDataPathFor(path);
    } else if (ext == ".sigmf-data") {
        SigMfMeta meta;
        if (loadSigMfMetaFile(sigMfMetaPathFor(path), meta)) {
            sigmf_ = meta;
        }
        // 没有同名元数据：按 raw 处理，由调用方给格式
    }

    in_.open(dataPath, std::ios::binary);
    if (!in_) {
        err = "打不开数据文件：" + dataPath;
        return false;
    }
    dataPath_ = dataPath;
    in_.seekg(0, std::ios::end);
    const int64_t fileBytes = int64_t(in_.tellg());
    dataStart_ = 0;
    dataBytes_ = fileBytes;

    if (sigmf_.ok) {
        if (!setFormat(sigmf_.format, err)) return false;
        // 元数据里的非致命提示（如 core:sample_start 为负）也要传给调用方
        if (err.empty()) err = sigmf_.error;
        return true;
    }

    if (ext == ".wav") {
        WavInfo info;
        if (!parseWavHeader(in_, info)) {
            err = "WAV 解析失败：" + info.error;
            return false;
        }
        wav_ = info;
        dataStart_ = info.dataOffset;
        dataBytes_ = info.dataBytes;
        return setFormat(info.format, err);
    }

    // raw：数据从 0 开始。先看有没有同名边车（<file>.json / <file>.raw → <file>.json），
    // 有就按它设格式，省掉"猜样点类型"这一步；没有再由调用方给。
    fmt_ = SampleFormat{};
    sampleCount_ = 0;
    RawSidecar sc;
    std::string scErr;
    if (loadRawSidecar(dataPath, sc, scErr)) {
        std::string fmtErr;
        if (!setFormat(sc.format, fmtErr)) {
            err = "边车里的样点参数不成立：" + fmtErr;
            return false;
        }
        sidecar_ = sc;
        if (!scErr.empty()) err = scErr;
        return true;
    }
    if (!scErr.empty()) err = scErr;   // 有边车但读坏了：明确告知，别静默回退
    return true;
}

bool FlatFileSource::setFormat(const SampleFormat& fmt, std::string& err) {
    if (fmt.componentBytes() <= 0) {
        err = "样点类型非法";
        return false;
    }
    if (fmt.channels < 1 || fmt.channelIndex < 0 || fmt.channelIndex >= fmt.channels) {
        err = "通道参数非法";
        return false;
    }
    if (fmt.byteOffset < 0 || fmt.byteOffset >= dataBytes_) {
        err = "起始偏移超出数据区";
        return false;
    }
    // planar 时两平面各占一半；其余情况每「样本组」占 sampleBytes*channels*stride
    const bool planar = fmt.planar && fmt.isComplex();
    const int64_t unit = planar ? fmt.planeStepBytes() : fmt.stepBytes();
    const int64_t planes = planar ? 2 : 1;
    const int64_t usable = dataBytes_ - fmt.byteOffset;
    if (usable < unit * planes) {
        err = "数据区小于一个样本";
        return false;
    }
    const int64_t perPlane = usable / planes;
    if (perPlane % unit != 0) {
        // 文档 2.3.5：样点宽度与文件长度不整除要明确提示，按可读样本播放
        err = "数据区长度 " + std::to_string(usable) + " 字节不是样本宽度 " +
              std::to_string(unit * planes) + " 的整数倍（按可读样本处理）";
    } else {
        err.clear();
    }
    sampleCount_ = perPlane / unit;
    fmt_ = fmt;
    if (planar) fmt_.qPlaneBytes = fmt.byteOffset + sampleCount_ * fmt.planeStepBytes();
    return true;
}

int64_t FlatFileSource::byteOffsetOfSample(int64_t index) const {
    if (index < 0 || index >= sampleCount_) return -1;
    return dataStart_ + fmt_.byteOffset + index * fmt_.stepBytes();
}

bool FlatFileSource::needBytesOf(int64_t n, int64_t& bytes) const {
    if (n <= 0) return false;
    const int64_t step = fmt_.stepBytes();
    bytes = fmt_.byteOffset + (n - 1) * step + fmt_.sampleBytes();
    if (fmt_.planar && fmt_.isComplex()) {
        const int64_t q = fmt_.qPlaneBytes + (n - 1) * step + fmt_.sampleBytes() / 2;
        if (q > bytes) bytes = q;
    }
    return bytes <= dataBytes_;
}

int64_t FlatFileSource::readSamples(int64_t firstSample, int64_t n, float* out,
                                    size_t capFloats) {
    std::lock_guard<std::mutex> lock(ioMu_);
    return readSamplesLocked(firstSample, n, out, capFloats);
}

int64_t FlatFileSource::readSamplesLocked(int64_t firstSample, int64_t n, float* out,
                                          size_t capFloats) {
    if (!in_ || firstSample < 0 || n <= 0 || !out || capFloats == 0) return 0;
    if (firstSample >= sampleCount_) return 0;
    if (firstSample + n > sampleCount_) n = sampleCount_ - firstSample;

    const bool planar = fmt_.planar && fmt_.isComplex();
    const size_t perSample = fmt_.isComplex() ? 2 : 1;
    const int64_t fit = int64_t(capFloats) / int64_t(perSample);
    if (n > fit) n = fit;
    if (n <= 0) return 0;

    const int64_t comp = fmt_.componentBytes();
    const int64_t adv = planar ? fmt_.planeStepBytes() : fmt_.stepBytes();
    const int64_t firstByte = firstSample * adv;

    // 单路读取：从 fileOffset 读 n*adv 字节覆盖的一段（多读最后那一个成分宽度）
    auto readBlock = [&](int64_t fileOffset, int64_t readBytes) -> int64_t {
        if (readBytes <= 0) return 0;
        if (fileOffset + readBytes > dataStart_ + dataBytes_) return 0;
        scratch_.resize(size_t(readBytes));
        in_.clear();
        in_.seekg(std::streamoff(fileOffset), std::ios::beg);
        if (!in_) return 0;
        in_.read(reinterpret_cast<char*>(scratch_.data()), std::streamsize(readBytes));
        return int64_t(in_.gcount());
    };

    // 块长度：交错时最后一个复样本要读完整个样本宽度；planar 时每平面只读到成分宽度
    const int64_t readBytes = (n - 1) * adv + (planar ? comp : fmt_.sampleBytes());

    if (!planar) {
        const int64_t got =
            readBlock(dataStart_ + fmt_.byteOffset + firstByte, readBytes);
        if (got < comp) return 0;
        SampleFormat local = fmt_;
        local.byteOffset = 0;
        const DecodeResult r = decodeToFloat(scratch_.data(), size_t(got), local, n, out, capFloats);
        return r.samples;
    }

    // planar：I、Q 两块分开读，各解一路（输出步进 2）
    const int64_t gotI = readBlock(dataStart_ + fmt_.byteOffset + firstByte, readBytes);
    if (gotI < comp) return 0;
    SampleFormat iFmt = fmt_;
    iFmt.planar = false;
    iFmt.byteOffset = 0;
    iFmt.qPlaneBytes = 0;
    const DecodeResult ri = decodePlaneToFloat(scratch_.data(), size_t(gotI), iFmt, n, out,
                                               capFloats, 2);
    if (ri.samples <= 0) return 0;

    const int64_t qFirst = fmt_.qPlaneBytes + firstByte;
    const int64_t qRead = (ri.samples - 1) * adv + comp;
    std::vector<uint8_t> qbuf;
    {
        std::vector<uint8_t> saved;
        if (qFirst + qRead > dataStart_ + dataBytes_) return ri.samples;
        saved.resize(size_t(qRead));
        in_.clear();
        in_.seekg(std::streamoff(dataStart_ + qFirst), std::ios::beg);
        if (!in_) return ri.samples;
        in_.read(reinterpret_cast<char*>(saved.data()), std::streamsize(qRead));
        if (int64_t(in_.gcount()) < comp) return ri.samples;
        qbuf.swap(saved);
    }
    const DecodeResult rq =
        decodePlaneToFloat(qbuf.data(), qbuf.size(), iFmt, ri.samples, out + 1, capFloats - 1, 2);
    return std::min(ri.samples, rq.samples);
}

}  // namespace ss
