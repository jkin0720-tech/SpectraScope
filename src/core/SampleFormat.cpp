#include "core/SampleFormat.hpp"

namespace ss {
namespace {

struct Entry {
    std::string_view sigmf;
    SampleType type;
};

constexpr Entry kTable[] = {
    {"ci8", SampleType::CI8},   {"ci16", SampleType::CI16}, {"ci32", SampleType::CI32},
    {"cu8", SampleType::CU8},   {"cu16", SampleType::CU16}, {"cu32", SampleType::CU32},
    {"cf32", SampleType::CF32}, {"cf64", SampleType::CF64},
    {"ri8", SampleType::RI8},   {"ru8", SampleType::RU8},   {"ri16", SampleType::RI16},
    {"ru16", SampleType::RU16}, {"ri32", SampleType::RI32}, {"ru32", SampleType::RU32},
    {"rf32", SampleType::RF32}, {"rf64", SampleType::RF64},
};

constexpr bool isComplexType(SampleType t) {
    switch (t) {
        case SampleType::CI8:
        case SampleType::CI16:
        case SampleType::CI32:
        case SampleType::CU8:
        case SampleType::CU16:
        case SampleType::CU32:
        case SampleType::CF32:
        case SampleType::CF64:
            return true;
        default:
            return false;
    }
}

constexpr bool isFloatType(SampleType t) {
    return t == SampleType::CF32 || t == SampleType::CF64 || t == SampleType::RF32 ||
           t == SampleType::RF64;
}

constexpr bool isUnsignedType(SampleType t) {
    return t == SampleType::CU8 || t == SampleType::CU16 || t == SampleType::CU32 ||
           t == SampleType::RU8 || t == SampleType::RU16 || t == SampleType::RU32;
}

}  // namespace

int SampleFormat::componentBytes() const {
    switch (type) {
        case SampleType::CI8:
        case SampleType::CU8:
        case SampleType::RI8:
        case SampleType::RU8:
            return 1;
        case SampleType::CI16:
        case SampleType::CU16:
        case SampleType::RI16:
        case SampleType::RU16:
            return 2;
        case SampleType::RI24:
            return 3;
        case SampleType::CI32:
        case SampleType::CU32:
        case SampleType::CF32:
        case SampleType::RI32:
        case SampleType::RU32:
        case SampleType::RF32:
            return 4;
        case SampleType::CF64:
        case SampleType::RF64:
            return 8;
    }
    return 0;
}

bool SampleFormat::isComplex() const { return isComplexType(type); }
bool SampleFormat::isFloat() const { return isFloatType(type); }
bool SampleFormat::isSigned() const { return !isUnsignedType(type); }

double SampleFormat::fullScale() const {
    switch (type) {
        case SampleType::CI8:
        case SampleType::CU8:
        case SampleType::RI8:
        case SampleType::RU8:
            return 128.0;
        case SampleType::CI16:
        case SampleType::CU16:
        case SampleType::RI16:
        case SampleType::RU16:
            return 32768.0;
        case SampleType::RI24:
            return 8388608.0;
        case SampleType::CI32:
        case SampleType::CU32:
        case SampleType::RI32:
        case SampleType::RU32:
            return 2147483648.0;
        case SampleType::CF32:
        case SampleType::RF32:
        case SampleType::CF64:
        case SampleType::RF64:
            return 1.0;  // 浮点原样使用
    }
    return 1.0;
}

std::optional<SampleType> SampleFormat::typeFromSigMf(std::string_view name) {
    for (const auto& e : kTable) {
        if (e.sigmf == name) return e.type;
        // SigMF 允许 *_le / *_be 后缀
        if (name.size() == e.sigmf.size() + 3 && name.substr(0, e.sigmf.size()) == e.sigmf &&
            (name.substr(e.sigmf.size()) == "_le" || name.substr(e.sigmf.size()) == "_be")) {
            return e.type;
        }
    }
    return std::nullopt;
}

std::string_view SampleFormat::typeToSigMf(SampleType t) {
    for (const auto& e : kTable) {
        if (e.type == t) return e.sigmf;
    }
    return {};
}

}  // namespace ss
