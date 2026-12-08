#include "io/RawSidecar.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace ss {

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// 接受 "ci16" / "ci16_le" / "Ri16" 这类写法；RI24 不在这里（WAV 专用）
bool applySampleFormatName(const std::string& raw, SampleFormat& f, std::string& err) {
    std::string name = lower(raw);
    if (name.size() > 3 && name.compare(name.size() - 3, 3, "_le") == 0) name.resize(name.size() - 3);
    if (name.size() > 3 && name.compare(name.size() - 3, 3, "_be") == 0) {
        name.resize(name.size() - 3);
        f.bigEndian = true;
    }
    const auto t = SampleFormat::typeFromSigMf(name);
    if (!t) {
        err = "边车里的 sample_format 不认识: " + raw;
        return false;
    }
    f.type = *t;
    return true;
}

}  // namespace

bool parseRawSidecar(const std::string& text, RawSidecar& out, std::string& err) {
    out = RawSidecar{};
    try {
        const auto j = nlohmann::json::parse(text);
        if (!j.is_object()) {
            err = "边车不是 JSON 对象";
            return false;
        }
        SampleFormat f;
        if (j.contains("sample_format")) {
            if (!applySampleFormatName(j.value("sample_format", std::string()), f, err)) return false;
        } else if (j.contains("datatype")) {
            if (!applySampleFormatName(j.value("datatype", std::string()), f, err)) return false;
        } else {
            err = "边车缺少 sample_format";
            return false;
        }

        // is_complex 与样点类型可能打架（ri16 + is_complex=true）：以显式字段为准，
        // 但要能自洽——实信号类型配 is_complex=true 说明用户写错了
        if (j.contains("is_complex")) {
            const bool wantComplex = j.value("is_complex", f.isComplex());
            if (wantComplex != f.isComplex()) {
                err = "边车自相矛盾：sample_format=" + j.value("sample_format", std::string()) +
                      " 与 is_complex 不一致";
                return false;
            }
        }
        if (j.contains("endianness")) {
            const std::string e = lower(j.value("endianness", std::string("le")));
            if (e == "be" || e == "big") f.bigEndian = true;
            else if (e == "le" || e == "little") f.bigEndian = false;
            else {
                err = "endianness 只能是 le / be";
                return false;
            }
        }
        if (j.contains("planar")) f.planar = j.value("planar", false);
        if (j.contains("offset")) f.byteOffset = j.value("offset", 0LL);
        if (j.contains("stride")) f.stride = std::max(1, j.value("stride", 1));
        if (j.contains("channels")) f.channels = std::max(1, j.value("channels", 1));
        if (j.contains("channel")) f.channelIndex = std::max(0, j.value("channel", 0));
        if (f.channelIndex >= f.channels) {
            err = "边车 channel 超出 channels 范围";
            return false;
        }
        if (f.byteOffset < 0) {
            err = "边车 offset 不能为负";
            return false;
        }

        out.format = f;
        out.sampleRateHz = j.value("sample_rate", 0.0);
        out.centerHz = j.value("center_frequency", 0.0);
        out.description = j.value("description", std::string());
        out.ok = true;
        return true;
    } catch (const std::exception& e) {
        err = std::string("边车 JSON 解析失败: ") + e.what();
        return false;
    }
}

std::string findRawSidecar(const std::string& dataPath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string direct = dataPath + ".json";
    if (fs::exists(direct, ec)) return direct;

    fs::path p(dataPath);
    fs::path alt = p;
    alt.replace_extension(".json");
    if (alt != p && fs::exists(alt, ec)) return alt.string();
    return {};
}

bool loadRawSidecar(const std::string& dataPath, RawSidecar& out, std::string& err) {
    const std::string path = findRawSidecar(dataPath);
    if (path.empty()) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = "边车打不开: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (!parseRawSidecar(ss.str(), out, err)) {
        err = path + "：" + err;
        return false;
    }
    out.path = path;
    return true;
}

bool writeRawSidecar(const std::string& path, const SampleFormat& fmt, double sampleRateHz,
                     double centerHz, const std::string& description, std::string& err) {
    std::string name = std::string(SampleFormat::typeToSigMf(fmt.type));
    if (name.empty()) {
        err = "这个样点类型没有 SigMF 名字，无法写边车";
        return false;
    }
    nlohmann::json j;
    j["sample_format"] = name;
    j["sample_rate"] = sampleRateHz;
    j["center_frequency"] = centerHz;
    j["is_complex"] = fmt.isComplex();
    j["endianness"] = fmt.bigEndian ? "be" : "le";
    j["offset"] = fmt.byteOffset;
    j["stride"] = fmt.stride;
    j["channels"] = fmt.channels;
    j["channel"] = fmt.channelIndex;
    j["planar"] = fmt.planar;
    if (!description.empty()) j["description"] = description;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "边车写不了: " + path;
        return false;
    }
    out << j.dump(1);
    return true;
}

}  // namespace ss
