// raw 文件的「边车」（sidecar）：同目录下的同名 JSON，把 2.3.3 里那几个只能问用户的
// 参数写下来，下次打开就不用再猜。字段与 8.2 的配置示例一致：
//
//   { "sample_format": "ci16", "sample_rate": 2000000, "center_frequency": 1.622708e9,
//     "is_complex": true, "endianness": "le", "offset": 0, "stride": 1,
//     "channels": 1, "channel": 0, "planar": false, "description": "..." }
//
// 只用 json 的读，不写（写由导出片段那条路径负责）。不认识的字段一律忽略并保留在
// description 之外的沉默里——边车是"提示"，不是"契约"，读不懂就退回 ci16 猜测。
#pragma once

#include <string>

#include "core/SampleFormat.hpp"

namespace ss {

struct RawSidecar {
    bool ok = false;
    std::string error;
    SampleFormat format;
    double sampleRateHz = 0.0;
    double centerHz = 0.0;
    std::string description;
    std::string path;
};

// 解析边车文本；失败时 err 里是给用户看的中文原因
bool parseRawSidecar(const std::string& text, RawSidecar& out, std::string& err);

// 找边车：先试 <file>.json，再试把扩展名换成 .json（a.raw → a.json）。
// 返回空串表示没有。
std::string findRawSidecar(const std::string& dataPath);

// 读 + 解析一条龙（找不到文件返回 false，err 为空）
bool loadRawSidecar(const std::string& dataPath, RawSidecar& out, std::string& err);

// 写边车（导出 raw 切片时用）。字段顺序固定，方便人工看。
bool writeRawSidecar(const std::string& path, const SampleFormat& fmt, double sampleRateHz,
                     double centerHz, const std::string& description, std::string& err);

}  // namespace ss
