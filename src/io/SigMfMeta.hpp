// SigMF 元数据（.sigmf-meta）解析：文档 2.3.1 / 4.8.1。
// 只取本工具需要的字段，未知字段与命名空间原样忽略，不因扩展字段报错。
#pragma once

#include <cstdint>
#include <istream>
#include <string>

#include "core/SampleFormat.hpp"

namespace ss {

struct SigMfMeta {
    bool ok = false;
    std::string error;

    std::string datatypeRaw;       // 原始 core:datatype，保留 _le/_be 后缀
    SampleFormat format;           // 映射后的解码格式（含字节序）
    double sampleRateHz = 0.0;
    double centerHz = 0.0;
    bool hasCenterFreq = false;   // captures[0].core:frequency 或 global core:center_freq
    std::string version;
    std::string datetime;
    std::string description;
    std::string author;
    std::string hw;
    std::string sha512;

    // 采集段（captures[0]）
    int64_t sampleStart = 0;
    bool hasSampleStart = false;

    // 本工具自定义命名空间
    double gainDb = 0.0;
    bool hasGain = false;
    std::string antenna;
};

// 解析 meta 流内容。失败时 ok=false 且 error 给出人类可读原因。
bool parseSigMfMeta(std::istream& in, SigMfMeta& out);
bool loadSigMfMetaFile(const std::string& path, SigMfMeta& out);

// "x.sigmf-meta" -> "x.sigmf-data"；其他扩展名原样返回。
std::string sigMfDataPathFor(const std::string& metaPath);
std::string sigMfMetaPathFor(const std::string& dataPath);

// 支持的 datatype 列表，用于错误提示。
std::string supportedDatatypeList();

}  // namespace ss
