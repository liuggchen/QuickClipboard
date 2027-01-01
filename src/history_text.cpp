#include "history_text.hpp"
#include <windows.h>
#include <algorithm>
#include <stdexcept>
#include <unordered_set>

namespace qc {
namespace {
// 采用 Unicode 空白字符范围，包含制表符、不换行空格和全角空格。
bool whitespace(wchar_t c) {
    return (c >= 0x09 && c <= 0x0d) || c == 0x20 || c == 0x85 || c == 0xa0 || c == 0x1680 ||
        (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

// 使用固定区域规则，避免相同的内容因系统语言不同而得到不同结果。
std::wstring lowercase(std::wstring_view text) {
    if (text.empty()) return {};
    int length = static_cast<int>(text.size());
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.data(), length, nullptr, 0, nullptr, nullptr, 0);
    std::wstring result(n, L'\0');
    if (!n || !LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.data(), length, result.data(), n, nullptr, nullptr, 0))
        throw std::runtime_error("无法转换为小写。");
    return result;
}
}

// 每条历史作为一个完整值，SQL IN 中的单引号按 SQL 字符串规则写成两个单引号。
std::wstring joinTexts(const std::vector<std::wstring_view>& values, const JoinOptions& options) {
    if (values.empty()) return {};
    std::wstring_view separator;
    switch (options.mode) {
    case JoinMode::Lines: separator = L"\r\n"; break;
    case JoinMode::Comma: case JoinMode::SqlIn: separator = L","; break;
    case JoinMode::ChineseComma: separator = L"，"; break;
    case JoinMode::Space: separator = L" "; break;
    case JoinMode::None: break;
    case JoinMode::Custom: separator = options.custom; break;
    }
    bool sql = options.mode == JoinMode::SqlIn;
    std::wstring result;
    size_t length = separator.size() * (values.size() - 1);
    for (auto value : values) length += value.size();
    result.reserve(length + (sql ? values.size() * 2 + 2 : 0));
    if (sql) result += L'(';
    for (size_t i = 0; i < values.size(); ++i) {
        if (i) result += separator;
        auto value = values[i];
        if (!sql) { result += value; continue; }
        result += L'\'';
        for (auto c : value) {
            if (c == L'\'') result += L'\'';
            result += c;
        }
        result += L'\'';
    }
    if (sql) result += L')';
    return result;
}

// Trim 仅处理整段首尾；行操作保留有效行的缩进、原有换行风格和首次出现顺序。
ProcessedText processText(std::wstring_view value, TextAction action) {
    if (action == TextAction::Trim || action == TextAction::TrimLower) {
        while (!value.empty() && whitespace(value.front())) value.remove_prefix(1);
        while (!value.empty() && whitespace(value.back())) value.remove_suffix(1);
        return {action == TextAction::Trim ? std::wstring(value) : lowercase(value)};
    }
    ProcessedText result;
    std::unordered_set<std::wstring_view> seen;
    std::wstring_view previousBreak;
    bool endsWithBreak = value.ends_with(L'\r') || value.ends_with(L'\n');
    while (!value.empty()) {
        auto end = value.find_first_of(L"\r\n");
        auto line = value.substr(0, end);
        auto length = line.size();
        if (end != std::wstring_view::npos) length += value.substr(end, 2) == L"\r\n" ? 2 : 1;
        bool keep = action == TextAction::UniqueLines ? seen.insert(line).second :
            !std::all_of(line.begin(), line.end(), whitespace);
        if (keep) {
            result.value += previousBreak;
            result.value += line;
            previousBreak = value.substr(line.size(), length - line.size());
        } else ++result.removed;
        value.remove_prefix(length);
    }
    if (endsWithBreak) result.value += previousBreak;
    return result;
}
}
