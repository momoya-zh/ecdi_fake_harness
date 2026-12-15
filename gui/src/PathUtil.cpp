// ============================================================
// 路径 UTF-8 ⇄ 宽字符（2026-10-25 从 App.cpp 匿名命名空间搬出）
// ------------------------------------------------------------
// 为什么搬：这三个函数原本是 App.cpp 的内部链接 helper，只有那个 TU 能用。
//   拆分后探针（ProbeFlow/ProbeChrome/ProbeSidebar）也要转路径——
//   复制一份会让「失败返回空串」这条约定出现多个实现。
// ★ 函数体与搬家前**逐字节相同**（门 2 的函数体指纹可比）。
// ============================================================

#include "AppInternal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace harness {
namespace internal {

std::string Utf8FromWidePath(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0) return {};
    std::string out(static_cast<size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), out.data(), size,
                            nullptr, nullptr) != size) return {};
    return out;
}

std::wstring WideFromUtf8Path(const std::string& value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring out(static_cast<size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), out.data(), size) != size) return {};
    return out;
}

std::string PathToUtf8(const std::filesystem::path& value) {
    return Utf8FromWidePath(value.native());
}

bool NormalizeExistingDirectory(const std::string& input, std::string& out) {
    const auto isSpace = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    size_t begin = 0;
    size_t end = input.size();
    while (begin < end && isSpace(static_cast<unsigned char>(input[begin]))) ++begin;
    while (end > begin && isSpace(static_cast<unsigned char>(input[end - 1]))) --end;
    const std::string trimmed = input.substr(begin, end - begin);
    if (trimmed.empty()) return false;
    const std::wstring wide = WideFromUtf8Path(trimmed);
    if (wide.empty()) return false;
    std::error_code ec;
    std::filesystem::path p(wide);
    if (!std::filesystem::exists(p, ec) || ec ||
        !std::filesystem::is_directory(p, ec) || ec) {
        return false;
    }
    std::filesystem::path abs = std::filesystem::absolute(p, ec);
    if (ec) abs = p;
    abs = abs.lexically_normal();
    std::string text = PathToUtf8(abs);
    if (text.empty()) return false;
    for (char& c : text) {
        if (c == '\\') c = '/';
    }
    while (text.size() > 1 && text.back() == '/' &&
           !(text.size() == 3 && text[1] == ':')) {
        text.pop_back();
    }
    out = std::move(text);
    return true;
}

bool PathsEquivalent(const std::string& a, const std::string& b) {
    if (a == b) return true;
    if (a.empty() || b.empty()) return false;
    std::error_code ec;
    const std::filesystem::path pa(WideFromUtf8Path(a));
    const std::filesystem::path pb(WideFromUtf8Path(b));
    if (!pa.empty() && !pb.empty()) {
        const bool same = std::filesystem::equivalent(pa, pb, ec);
        if (!ec) return same;
    }
    auto norm = [](std::string s) {
        for (char& c : s) {
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        while (s.size() > 1 && s.back() == '/' &&
               !(s.size() == 3 && s[1] == ':')) {
            s.pop_back();
        }
        return s;
    };
    return norm(a) == norm(b);
}

}  // namespace internal
}  // namespace harness
