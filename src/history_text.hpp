#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace qc {
// 模式编号写入本地偏好，新增分隔方式时保留已有编号。
enum class JoinMode { Lines, Comma, ChineseComma, Space, None, SqlIn, Custom };
struct JoinOptions {
    JoinMode mode = JoinMode::Lines;
    std::wstring custom;
};
enum class TextAction { Trim, TrimLower, RemoveBlank, UniqueLines };
struct ProcessedText {
    std::wstring value;
    size_t removed{};
};

std::wstring joinTexts(const std::vector<std::wstring_view>& values, const JoinOptions& options);
ProcessedText processText(std::wstring_view value, TextAction action);
}
