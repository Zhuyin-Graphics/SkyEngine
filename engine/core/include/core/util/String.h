//
// Created by Zach Lee on 2023/4/2.
//

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace sky {
    std::vector<std::string> Split(const std::string& s, const char *separator);
    std::string              ToLowerAscii(std::string_view input);

    std::wstring Utf8ToUtf16(const std::string &str);
    std::u16string Utf8ToUtf16U(const std::string &str);
    std::string Utf16ToUtf8(const std::wstring &str);
    std::string Utf16ToUtf8(const std::u16string &str);
} // namespace sky