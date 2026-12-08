#include "io/SigMfMeta.hpp"

#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace ss {
namespace {

using json = nlohmann::json;

// 取可选字段：类型不符时按缺省处理，并把问题记进 warnings。
struct Reader {
    std::string* err = nullptr;

    bool number(const json& j, const char* key, double& out) {
        auto it = j.find(key);
        if (it == j.end() || it->is_null()) return false;
        if (!it->is_number()) {
            warn(std::string("字段 ") + key + " 不是数字，已忽略");
            return false;
        }
        out = it->get<double>();
        return true;
    }

    bool text(const json& j, const char* key, std::string& out) {
        auto it = j.find(key);
        if (it == j.end() || it->is_null()) return false;
        if (!it->is_string()) {
            warn(std::string("字段 ") + key + " 不是字符串，已忽略");
            return false;
        }
        out = it->get<std::string>();
        return true;
    }

    void warn(const std::string& msg) {
        if (err && err->empty()) *err = msg;
    }
};

std::string suffixOf(const std::string& path) {
    const auto pos = path.find_last_of('.');
    return pos == std::string::npos ? std::string{} : path.substr(pos);
}

std::string stemOf(const std::string& path) {
    const auto pos = path.find_last_of('.');
    return pos == std::string::npos ? path : path.substr(0, pos);
}

}  // namespace

std::string supportedDatatypeList() {
    return "ci8/ci16/ci32 cu8/cu16/cu32 cf32/cf64 ri8/ru8/ri16/ru16/ri32/ru32/rf32/rf64（可带 _le/_be）";
}

std::string sigMfDataPathFor(const std::string& metaPath) {
    if (suffixOf(metaPath) == ".sigmf-meta") return stemOf(metaPath) + ".sigmf-data";
    return metaPath;
}

std::string sigMfMetaPathFor(const std::string& dataPath) {
    if (suffixOf(dataPath) == ".sigmf-data") return stemOf(dataPath) + ".sigmf-meta";
    return dataPath;
}

bool parseSigMfMeta(std::istream& in, SigMfMeta& out) {
    out = SigMfMeta{};
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.empty()) {
        out.error = "元数据文件为空";
        return false;
    }

    json doc;
    try {
        doc = json::parse(text);
    } catch (const json::parse_error& e) {
        out.error = std::string("JSON 解析失败：") + e.what();
        return false;
    } catch (const std::exception& e) {
        out.error = std::string("JSON 解析失败：") + e.what();
        return false;
    }
    if (!doc.is_object()) {
        out.error = "元数据根节点不是 JSON 对象";
        return false;
    }

    json global = json::object();
    auto git = doc.find("global");
    if (git != doc.end() && git->is_object()) {
        global = *git;
    } else {
        out.error = "缺少 global 段";
        return false;
    }

    std::string warnings;
    Reader rd{&warnings};

    // --- core:datatype（必填）---
    if (!rd.text(global, "core:datatype", out.datatypeRaw)) {
        out.error = "缺少 core:datatype";
        return false;
    }
    const auto type = SampleFormat::typeFromSigMf(out.datatypeRaw);
    if (!type) {
        out.error = "core:datatype 不支持：" + out.datatypeRaw + "；支持 " + supportedDatatypeList();
        return false;
    }
    out.format.type = *type;

    // 字节序后缀：_be 显式大端；_le 或无后缀按小端（SigMF 默认小端）
    if (out.datatypeRaw.size() > 3 &&
        out.datatypeRaw.compare(out.datatypeRaw.size() - 3, 3, "_be") == 0) {
        out.format.bigEndian = true;
    }

    // --- core:sample_rate（必填，且必须为正）---
    if (!rd.number(global, "core:sample_rate", out.sampleRateHz)) {
        out.error = "缺少 core:sample_rate";
        return false;
    }
    if (!(out.sampleRateHz > 0.0)) {
        out.error = "core:sample_rate 必须为正数，当前为 " + std::to_string(out.sampleRateHz);
        return false;
    }

    // --- 可选字段 ---
    if (rd.number(global, "core:center_freq", out.centerHz) && out.centerHz > 0.0) {
        out.hasCenterFreq = true;
    }
    rd.text(global, "core:version", out.version);
    rd.text(global, "core:datetime", out.datetime);
    rd.text(global, "core:description", out.description);
    rd.text(global, "core:author", out.author);
    rd.text(global, "core:hw", out.hw);
    rd.text(global, "core:sha512", out.sha512);
    if (rd.number(global, "spectrascope:gain_db", out.gainDb)) out.hasGain = true;
    rd.text(global, "spectrascope:antenna", out.antenna);

    // --- captures[0]：频率与起始样本（SigMF 规范把中心频率放在 captures 里）---
    auto cit = doc.find("captures");
    if (cit != doc.end() && cit->is_array() && !cit->empty()) {
        const json& cap0 = (*cit)[0];
        if (cap0.is_object()) {
            double v = 0.0;
            if (rd.number(cap0, "core:sample_start", v)) {
                if (v < 0) {
                    rd.warn("core:sample_start 为负数，已按 0 处理");
                } else {
                    out.sampleStart = static_cast<int64_t>(v);
                    out.hasSampleStart = true;
                }
            }
            // core:frequency 是 SigMF 规范字段；有些记录器同时写 global 的 core:center_freq。
            // 优先用 captures 里的，因为它能逐段变化（本工具首版只取第一段）。
            double f = 0.0;
            if (rd.number(cap0, "core:frequency", f) && f > 0.0) {
                out.centerHz = f;
                out.hasCenterFreq = true;
            }
        }
    }

    out.ok = true;
    // 非致命问题保留在 error 里供 UI 提示（调用方按 ok 判断成败）
    out.error = warnings;
    return true;
}

bool loadSigMfMetaFile(const std::string& path, SigMfMeta& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        out = SigMfMeta{};
        out.error = "打不开元数据文件：" + path;
        return false;
    }
    return parseSigMfMeta(in, out);
}

}  // namespace ss
